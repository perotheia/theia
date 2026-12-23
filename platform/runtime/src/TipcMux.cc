#include "TipcMux.hh"

#include "TipcTopology.hh"   // publications()
#include "Logger.hh"   // process_logger() — gate the bind/accept chatter at DEBUG

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <linux/tipc.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>   // getenv — THEIA_TIPC_SCOPE
#include <cstring>
#include <utility>
#include <vector>

namespace theia {
namespace runtime {

static constexpr int kBacklog   = 16;
static constexpr int kMaxEvents = 32;
// Must match the reply ENCODE ceiling (TipcMux.hh kReplyCap = 48*1024): the
// server can emit a reply up to 48KB (e.g. the supervisor's GetTree
// TreeSnapshot — ~30 nodes × ~360B), and a SEQPACKET datagram larger than this
// recv buffer arrives TRUNCATED → pb_decode fails → the caller sees no reply
// (an empty tree). 4096 silently dropped any full-cluster GetTree.
static constexpr int kRecvBuf   = 48 * 1024;

TipcMux::TipcMux() {
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) std::perror("[TipcMux] epoll_create1");
    wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ >= 0) add_to_epoll_(wake_fd_, EPOLLIN);
}

TipcMux::~TipcMux() {
    // UNPUBLISH first: a FC's main() calls set_process_mux(&config_mux) with a
    // stack-local mux, so on process exit this dtor runs while the slot still
    // points HERE. Any ~RemoteRef that destructs AFTER us (a static/global ref, or
    // one torn down later in the exit sequence) calls the free unwatch_reply_fd(),
    // which would then deref this now-dead object → reply_sinks_.find() on freed
    // memory → SIGSEGV on shutdown (com crashed with code=-11 on every TERM/
    // restart). Clearing the slot makes those late hooks see nullptr and no-op.
    if (process_mux() == this) set_process_mux(nullptr);
    stop();
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
    if (wake_fd_ >= 0) ::close(wake_fd_);
    for (auto& b : bindings_) {
        if (b->listen_fd >= 0) ::close(b->listen_fd);
    }
}

// TIPC publication scope for node service binds. Default NODE_SCOPE — a single
// machine's nodes are visible only locally (the common case; keeps rigs on a
// shared clusterid from seeing each other's services). Set THEIA_TIPC_SCOPE=
// cluster to publish CLUSTER_SCOPE so the service is reachable across a TIPC
// link from another machine — needed when a remote client (tdb/rtdb on the
// host, a cross-machine fusion node) must reach this node's services over a
// UDP/eth TIPC bearer. Read once.
static unsigned tipc_bind_scope() {
    static unsigned s = [] {
        const char* v = ::getenv("THEIA_TIPC_SCOPE");
        return (v && (v[0] == 'c' || v[0] == 'C')) ? TIPC_CLUSTER_SCOPE
                                                    : TIPC_NODE_SCOPE;
    }();
    return s;
}

// The other publications of an address on THIS machine. One on another machine of the
// cluster is only named in a warning: such a system works today, each side reaches its own.
static std::vector<TipcPort> publications_here(uint32_t type, uint32_t instance, uint32_t own_ref) {
    static const uint32_t here = [] {
        struct sockaddr_tipc a{};
        socklen_t len = sizeof(a);
        const int fd = ::socket(AF_TIPC, SOCK_RDM | SOCK_CLOEXEC, 0);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        if (fd >= 0) ::close(fd);
        return a.addr.id.node;
    }();
    std::vector<TipcPort> out;
    for (const TipcPort& p : publications(type, instance)) {
        if (p.node == here || p.node == 0) {
            if (p.ref != own_ref) out.push_back(p);
        } else if (own_ref) {
            char buf[120];
            std::snprintf(buf, sizeof(buf), "[TipcMux] address {0x%08X, %u} is also published by "
                          "machine %08x of the cluster", type, instance, p.node);
            process_logger().warn(buf);
        }
    }
    return out;
}

// One owner for an address. TIPC lets any number of sockets publish the same name and spreads
// the connections over them. So: look, bind, look again, and only then listen. Whoever sees
// another one AFTER its own bind withdraws; of two processes that both do this, at most one can
// have seen nobody. A process that does not look (another language, an older Theia) can
// still bind on top of us.
int TipcMux::bind_listen_(uint32_t type, uint32_t instance) {
    char where[48];
    std::snprintf(where, sizeof(where), "{0x%08X, %u}", type, instance);
    for (int attempt = 0; attempt < 6; ++attempt) {
        // Another may be here only for the moment of its own look, or be just dying.
        // Unsigned: a pid can have 22 bits.
        if (attempt) ::usleep(5000u + (static_cast<uint32_t>(::getpid()) * 7919u + attempt * 104729u) % 20000u);
        if (!publications_here(type, instance, 0).empty()) continue;
        // CLOEXEC: a helper this process starts (ptp4l, RouDi, mender) must not inherit the
        // socket, or the address stays published for as long as the helper outlives us.
        int fd = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0) { std::perror("[TipcMux] socket"); return -1; }
        struct sockaddr_tipc addr{};
        addr.family   = AF_TIPC;
        addr.addrtype = TIPC_ADDR_NAME;
        addr.scope    = tipc_bind_scope();
        addr.addr.name.name.type     = type;
        addr.addr.name.name.instance = instance;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            std::perror("[TipcMux] bind");
            ::close(fd); return -1;
        }
        struct sockaddr_tipc me{};
        socklen_t len = sizeof(me);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&me), &len);
        if (!publications_here(type, instance, me.addr.id.ref).empty()) { ::close(fd); continue; }
        if (::listen(fd, kBacklog) < 0) {
            std::perror("[TipcMux] listen");
            ::close(fd); return -1;
        }
        process_logger().debug(std::string("[TipcMux] bound ") + where + " on fd=" + std::to_string(fd));
        return fd;
    }
    address_taken_.store(true);
    process_logger().error(std::string("[TipcMux] address ") + where + " is taken: another process of "
                           "this machine serves it. Not bound.");
    return -1;
}

void TipcMux::add_to_epoll_(int fd, uint32_t event_mask) {
    struct epoll_event ev{};
    ev.events  = event_mask;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        std::perror("[TipcMux] epoll_ctl ADD");
    }
}

NodeBinding* TipcMux::add_node(GenServerBase& node,
                               uint32_t tipc_type, uint32_t tipc_instance) {
    std::lock_guard<std::mutex> lk(mu_);
    bindings_.emplace_back(new NodeBinding{&node, -1, tipc_type, tipc_instance, {}});
    return bindings_.back().get();
}

bool TipcMux::open(NodeBinding* b) {
    const int fd = bind_listen_(b->tipc_type, b->tipc_instance);
    if (fd < 0) return false;
    std::lock_guard<std::mutex> lk(mu_);
    b->listen_fd = fd;
    listen_fd_to_binding_[fd] = b;
    add_to_epoll_(fd, EPOLLIN);
    return true;
}

NodeBinding* TipcMux::bind_(GenServerBase* node, uint32_t type, uint32_t instance) {
    int fd = bind_listen_(type, instance);
    if (fd < 0) return nullptr;
    std::lock_guard<std::mutex> lk(mu_);
    bindings_.emplace_back(new NodeBinding{node, fd, type, instance, {}});
    listen_fd_to_binding_[fd] = bindings_.back().get();
    add_to_epoll_(fd, EPOLLIN);
    return bindings_.back().get();
}

NodeBinding* TipcMux::bind_node(GenServerBase& node,
                                  uint32_t tipc_type, uint32_t tipc_instance) {
    return bind_(&node, tipc_type, tipc_instance);
}

NodeBinding* TipcMux::bind_listener(uint32_t tipc_type, uint32_t tipc_instance) {
    // node == nullptr: the epoll loop routes by fd and dispatches via entries[service_id],
    // which the inline path fills; only register_cast_inline is valid here.
    return bind_(nullptr, tipc_type, tipc_instance);
}

NodeBinding* TipcMux::binding_for(uint32_t tipc_type, uint32_t tipc_instance) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& b : bindings_) {
        if (b->tipc_type == tipc_type && b->tipc_instance == tipc_instance)
            return b.get();
    }
    return nullptr;
}

void TipcMux::watch_fd_for_replies_(
    int fd,
    std::function<void(uint32_t, const uint8_t*, uint16_t)> sink,
    std::function<void()> on_closed) {
    std::lock_guard<std::mutex> lk(mu_);
    add_to_epoll_(fd, EPOLLIN);
    reply_sinks_[fd] = ReplySink{std::move(sink), std::move(on_closed)};
}

void TipcMux::unwatch_reply_fd(int fd) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = reply_sinks_.find(fd);
    if (it == reply_sinks_.end()) return;
    reply_sinks_.erase(it);
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
}

Unbound::~Unbound() {
    for (int fd : callers) ::close(fd);
}

Unbound TipcMux::unbind(NodeBinding* b) {
    if (std::this_thread::get_id() == thread_.get_id()) {
        process_logger().error("[TipcMux] unbind() on the mux's own thread refused: it would "
                               "wait for itself");
        return {};
    }
    UnbindReq req{b, {}};
    auto done = req.done.get_future();
    {
        std::lock_guard<std::mutex> lk(mu_);
        unbinds_.push_back(&req);
    }
    if (running_.load()) ::eventfd_write(wake_fd_, 1);
    else serve_unbinds_();      // stop() serves what was queued before it, so none is lost
    return done.get();
}

void TipcMux::serve_unbinds_() {
    std::lock_guard<std::mutex> lk(mu_);
    for (UnbindReq* u : unbinds_) {
        Unbound out;
        auto it = bindings_.begin();
        while (it != bindings_.end() && it->get() != u->b) ++it;
        if (it != bindings_.end()) {
            out.binding = std::move(*it);
            bindings_.erase(it);
            if (u->b->listen_fd >= 0) {          // -1: added, never opened
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, u->b->listen_fd, nullptr);
                listen_fd_to_binding_.erase(u->b->listen_fd);
                ::close(u->b->listen_fd);
                u->b->listen_fd = -1;
            }
            for (auto c = client_fd_to_binding_.begin(); c != client_fd_to_binding_.end();) {
                if (c->second != u->b) { ++c; continue; }
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, c->first, nullptr);
                out.callers.push_back(c->first);
                c = client_fd_to_binding_.erase(c);
            }
        }
        u->done.set_value(std::move(out));
    }
    unbinds_.clear();
}

void TipcMux::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread([this]{ this->loop_(); });
}

void TipcMux::stop() {
    if (!running_.exchange(false)) return;
    // Wake the loop now; without the eventfd it ends at its 100 ms epoll cap.
    if (wake_fd_ >= 0) ::eventfd_write(wake_fd_, 1);
    if (thread_.joinable()) thread_.join();
    eventfd_t n;
    if (wake_fd_ >= 0) ::eventfd_read(wake_fd_, &n);   // so a later start() runs normally
    serve_unbinds_();
}

void TipcMux::loop_() {
    struct epoll_event events[kMaxEvents];
    uint8_t buf[kRecvBuf];
    while (running_.load()) {
        serve_unbinds_();       // between two batches: no event of a gone binding is left over
        int nev = ::epoll_wait(epoll_fd_, events, kMaxEvents, 100);
        if (nev < 0) {
            if (errno == EINTR) continue;
            std::perror("[TipcMux] epoll_wait");
            break;
        }
        for (int i = 0; i < nev; ++i) {
            int fd = events[i].data.fd;
            if (fd == wake_fd_) {
                eventfd_t n;
                ::eventfd_read(wake_fd_, &n);
                continue;
            }

            // Inbound: new connection on a listen fd.
            NodeBinding* listener = nullptr;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = listen_fd_to_binding_.find(fd);
                if (it != listen_fd_to_binding_.end()) listener = it->second;
            }
            if (listener) {
                int cfd = ::accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (cfd >= 0) {
                    std::lock_guard<std::mutex> lk(mu_);
                    add_to_epoll_(cfd, EPOLLIN);
                    client_fd_to_binding_[cfd] = listener;
                    if (process_logger().level() <= LogLevel::Debug) {
                        char buf[96];
                        std::snprintf(buf, sizeof(buf),
                            "[TipcMux] accept on listen=%d -> client=%d "
                            "(node tipc=0x%08X)", fd, cfd, listener->tipc_type);
                        process_logger().debug(buf);
                    }
                }
                continue;
            }

            // Reply path: outbound RemoteRef expecting CALL_REPLY frames.
            //
            // The sink lambda captures the RemoteRef (`this`). ~RemoteRef runs
            // unwatch_reply_fd() (which takes mu_, erases the sink, EPOLL_DELs
            // the fd) and THEN frees the RemoteRef + closes the fd — on a
            // DIFFERENT thread (the caller's). If we copied the sink out, then
            // released mu_, then invoked it, ~RemoteRef could free `this`
            // between the copy and the call → use-after-free (the per-restart
            // probe-churn crash: SIGSEGV in this loop thread). So we hold mu_
            // ACROSS the whole find→recv→dispatch: unwatch_reply_fd() then
            // can't race the dispatch — it blocks until we're done, and only
            // frees the RemoteRef after. on_reply_ takes only the RemoteRef's
            // OWN pending_mu_ and fulfils a promise (no re-entry into this mux),
            // so holding mu_ here is deadlock-free.
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto sit = reply_sinks_.find(fd);
                if (sit != reply_sinks_.end()) {
                    // MSG_DONTWAIT — NEVER block the mux on a recv. Epoll is
                    // level-triggered and reply fds are closed by ~RemoteRef on
                    // OTHER threads, so an event harvested in this batch can be
                    // STALE: the fd closed + the NUMBER reused by a fresh socket
                    // before we get here. A blocking recv on that fresh, quiet
                    // fd wedges this loop FOREVER — the whole process's inbound
                    // dispatch goes dark (found live: diag's UdsRouter died
                    // after rapid DoIP calls + probe churn). Non-blocking turns
                    // the stale event into EAGAIN → the transient path below.
                    ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n <= 0) {
                        // Peer closed (EOF n==0) or hard error (ECONNRESET n<0).
                        // Drop the sink + EPOLL_DEL so the dead fd stops firing
                        // (else this loop hot-spins). Do NOT ::close(fd): the
                        // reply fd is the RemoteRef's OWN TipcClient socket —
                        // ~RemoteRef/~TipcClient closes it. Closing it here would
                        // race that close and the fd-number could be reused by a
                        // fresh RemoteRef before ~TipcClient closes it → a
                        // double-close on a live fd. Transient EAGAIN/EINTR retry.
                        bool transient = (n < 0) &&
                            (errno == EAGAIN || errno == EWOULDBLOCK ||
                             errno == EINTR);
                        if (!transient) {
                            auto closed = std::move(sit->second.on_closed);
                            reply_sinks_.erase(sit);
                            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                            if (closed) closed();   // under mu_, as the sink is
                        }
                        continue;
                    }
                    if (n >= (ssize_t)sizeof(TheiaMsgHeader)) {
                        TheiaMsgHeader hdr{};
                        std::memcpy(&hdr, buf, sizeof(TheiaMsgHeader));
                        if (hdr.msg_type ==
                                ::theia::runtime::kMsgGenCallReply) {
                            // Clamp proto_len to what we actually recv'd so a
                            // truncated/oversized frame can't read past buf.
                            uint16_t avail = (uint16_t)(n - sizeof(TheiaMsgHeader));
                            uint16_t plen = hdr.proto_len < avail ? hdr.proto_len
                                                                  : avail;
                            sit->second.reply(hdr.rpc.correlation_id,
                                        buf + sizeof(TheiaMsgHeader), plen);
                        }
                    }
                    continue;
                }
            }

            // Inbound: data on an accepted client fd.
            NodeBinding* binding = nullptr;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = client_fd_to_binding_.find(fd);
                if (it != client_fd_to_binding_.end()) binding = it->second;
            }
            if (!binding) continue;

            // MSG_DONTWAIT for the same stale-event/fd-reuse reason as the
            // reply path above — a blocking recv here wedges every node this
            // mux serves. EAGAIN falls into the transient branch below.
            ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n <= 0) {
                // Close on EOF (n==0) AND on a hard error (n<0 that isn't a
                // spurious EAGAIN/EWOULDBLOCK/EINTR) — a TIPC peer that
                // disconnects often surfaces as ECONNRESET (n<0), not a clean
                // EOF. Leaving such an fd registered leaks it + epoll re-fires
                // it forever (busy-spin). Only a transient EAGAIN may retry.
                bool transient = (n < 0) &&
                    (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
                if (!transient) {
                    std::lock_guard<std::mutex> lk(mu_);
                    client_fd_to_binding_.erase(fd);
                    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                    ::close(fd);
                }
                continue;
            }
            if (n < (ssize_t)sizeof(TheiaMsgHeader)) continue;

            TheiaMsgHeader hdr{};
            std::memcpy(&hdr, buf, sizeof(TheiaMsgHeader));
            if (hdr.bus_type != ::theia::runtime::kBusTypeRpc) continue;
            if (hdr.msg_type != ::theia::runtime::kMsgGenCast &&
                hdr.msg_type != ::theia::runtime::kMsgGenCall) continue;

            const uint8_t* payload = buf + sizeof(TheiaMsgHeader);
            (void)payload;
            auto eit = binding->entries.find(hdr.rpc.service_id);
            if (eit == binding->entries.end()) {
                // No registered codec claimed this service_id. The
                // wire-info fall-through (synthesize an InfoMsg, deliver
                // the raw bytes to handle_info(const InfoMsg&, State&)) was
                // removed: cross-node traffic is exclusively typed cast /
                // call with a registered RemoteCodec, and an unrouted frame
                // means the running wiring received a message the netgraph
                // says it should never get — a HARD invariant violation.
                // Log CRITICAL and drop; the missing handler is a codegen /
                // netgraph reconciliation bug, not runtime data to deliver.
                std::fprintf(stderr,
                    "[TipcMux] CRITICAL: unrouted inbound frame "
                    "service_id=0x%04X msg_type=0x%02X len=%u on node "
                    "tipc=0x%08X — no register_cast/register_call claimed "
                    "it. Netgraph consistency compromised; dropping.\n",
                    hdr.rpc.service_id, hdr.msg_type, hdr.proto_len,
                    binding->tipc_type);
                continue;
            }
            // Clamp the wire proto_len to what we actually recv'd into buf so a
            // truncated or lying frame can't make dispatch read past the buffer
            // (kRecvBuf is 48 KB; a SEQPACKET datagram larger than that arrives
            // truncated, but hdr.proto_len still claims the original length).
            uint16_t avail = (uint16_t)(n - sizeof(TheiaMsgHeader));
            uint16_t plen = hdr.proto_len < avail ? hdr.proto_len : avail;
            eit->second.dispatch(payload, plen, fd, hdr.rpc.correlation_id);
        }
    }
}

// ---- process-wide TipcMux accessor (mirrors process_logger/_timers) ------

namespace {
TipcMux*& process_mux_slot() noexcept {
    static TipcMux* slot = nullptr;
    return slot;
}
}  // namespace

void set_process_mux(TipcMux* mux) noexcept { process_mux_slot() = mux; }
TipcMux* process_mux() noexcept { return process_mux_slot(); }

// Free hook (declared in NodeRef.hh) — registers a RemoteRef's reply fd
// with the process mux. No-op when no mux is published (a cast-only
// caller never needs reply demux; a unit test may run without a mux).
bool watch_reply_fd(
    int fd,
    std::function<void(uint32_t, const uint8_t*, uint16_t)> sink,
    std::function<void()> on_closed) {
    TipcMux* mux = process_mux();
    if (!mux) return false;
    mux->watch_reply_fd(fd, std::move(sink), std::move(on_closed));
    return true;
}

// Free hook (declared in NodeRef.hh) — unregister a RemoteRef's reply fd from
// the process mux. Called from ~RemoteRef before the socket closes.
void unwatch_reply_fd(int fd) {
    if (TipcMux* mux = process_mux()) {
        mux->unwatch_reply_fd(fd);
    }
}

}  // namespace runtime
}  // namespace theia
