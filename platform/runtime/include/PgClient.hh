// theia::runtime — process-group (pg) client. The node side of the TIPC
// name-sequence MULTICAST broadcast model.
//
// A group is the set of nodes interested in ONE wire message type T. Its IDENTITY
// is T's wire NAME (msg_type_name<T>() — a generated FC-header constant from the
// .art; NO free-form strings, no collision, no slippage). The SUPERVISOR is the
// namespace authority: pg_join<T>() is a CALL → the supervisor allocates the
// group's TIPC TYPE (0x8003 space, once per name) + a UNIQUE INSTANCE, and returns
// {group_type, instance}. The member BINDS {group_type, instance} on a recv
// socket; a broadcaster sends ONE datagram to the name-sequence {group_type,
// 0..~0, CLUSTER_SCOPE} → the kernel delivers a copy to EVERY member (NOT anycast
// — distinct instances of a shared type). pg_leave frees the instance.
//
// No PID identity (the instance is the group-domain id; the supervisor's watchdog
// frees a dead member's instance via the heartbeat). No per-member cast loop, no
// membership cache for delivery — the kernel fans out.
//
// RECEIVE path: the PG recv socket is a SOCK_RDM datagram (matching the
// broadcaster's nameseq multicast — SEQPACKET cannot receive multicast), so it
// canNOT live on the SEQPACKET TipcMux. Instead PgClient owns its own recv thread
// (the established runtime precedent — TraceStreamPump does the same) and
// dispatches each frame THROUGH THE NODE'S EXISTING demux: it looks up
// binding->entries[service_id] (populated by register_cast<T>) and calls the same
// decode→enqueue closure the mux would. One demux table, two ingress sockets.
//
// The CALL to the supervisor is HAND-FRAMED (request + reply parsed by a minimal
// proto3 reader) so the runtime does NOT depend on the supervisor proto (a cycle)
// — the same trick HeartbeatPublisher uses for its cast.
#pragma once

#include "RemoteCodec.hh"        // hash_msg_type_, msg_type_name<T>, RemoteCodec
#include "TheiaMsgHeader.hh"     // TheiaMsgHeader, kBusType*, kMsgGen*
#include "TipcMux.hh"            // NodeBinding, InboundEntry (the node's demux)
#include "PgDrops.hh"            // never-silent drops

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <pb_encode.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <linux/tipc.h>
#include <unistd.h>
#include <poll.h>

namespace theia { namespace runtime {

// The largest pg payload a node encodes: below the frame's uint16_t length and, with
// the 24-byte TheiaMsgHeader, inside TIPC's 66000-byte maximum user message. It was a
// fixed 8 KB stack buffer in every generated broadcast_*(): a larger message (a full
// SprLaneSet is 35.9 KB, TrafficControlSet 8.7 KB) FAILED to encode and was dropped
// without a word. One buffer per thread (the casts of one node run on its thread).
constexpr size_t kMaxPgPayload = 65000;
inline std::vector<uint8_t>& pg_encode_buffer() {
    static thread_local std::vector<uint8_t> b(kMaxPgPayload);
    return b;
}

class PgClient {
public:
    // The supervisor's control node (SupervisorControlIf — the CALL target).
    static constexpr uint32_t kSupTipcType     = 0x80020001u;
    static constexpr uint32_t kSupTipcInstance = 0u;
    // The largest group frame received: TIPC's maximum user message (TIPC_MAX_USER_MSG_SIZE).
    static constexpr size_t kMaxGroupFrame = 66000;

    // The supervisor this process's PG joins / heartbeats target. Instance 0 by
    // default: on a multi-machine rig the PG registry is the MASTER's (machine 0).
    // An ISOLATED stack started with `theia start --instance N` (a second dev
    // stack on one host, not machine N of a rig) gets THEIA_PG_SUPERVISOR_INSTANCE=N
    // from theia start (inherited by every child), so it talks to its OWN supervisor.
    static uint32_t sup_instance() noexcept {
        const char* v = std::getenv("THEIA_PG_SUPERVISOR_INSTANCE");
        return (v && *v) ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10))
                         : kSupTipcInstance;
    }

    // The CALL request service_ids (djb2 of the nanopb request type name, matching
    // the supervisor's register_call<PgJoinReq,...> / <PgLeaveReq,...> / PgWatch).
    static constexpr uint16_t kJoinSid  = hash_msg_type_("system_supervisor_PgJoinReq");
    static constexpr uint16_t kLeaveSid = hash_msg_type_("system_supervisor_PgLeaveReq");
    static constexpr uint16_t kWatchSid = hash_msg_type_("system_supervisor_PgWatchReq");
    // The one type of every group watcher's address (go/tipc.go WatcherType): no node is bound under it.
    static constexpr uint32_t kWatcherType = 0x80060000u;
    // The supervisor casts PgMembership pushes to a watcher with this service_id.
    static constexpr uint16_t kMembershipSid =
        hash_msg_type_("system_supervisor_PgMembership");

    // Result of a join/resolve: the group's allocated TIPC type + (for join) this
    // member's instance. ok=false if the supervisor was unreachable. A join or a watch
    // is kept all the same: the recv thread makes it when a supervisor comes, and anew
    // when another one does (its registry begins empty, and it gives other addresses).
    // Who starts first does not matter. To ask again by oneself is harmless.
    struct Group { bool ok{false}; uint32_t type{0}; uint32_t instance{0}; };

    // One group member's delivery address (where a producer casts records).
    struct Member { uint32_t type{0}; uint32_t instance{0}; };

    PgClient() : self_pid_(::getpid()), node_name_("pg") {}
    ~PgClient() { shutdown(); if (call_fd_ >= 0) ::close(call_fd_); }
    PgClient(const PgClient&) = delete;
    PgClient& operator=(const PgClient&) = delete;

    // Bind this client to its owning node's identity + demux table. `binding` is
    // the NodeBinding returned by TipcMux::bind_node — its entries[service_id]
    // map (filled by register_cast<T>) is how a received group frame reaches
    // handle_cast. `node_name` is the node's kNodeName (CALL field + watchdog key).
    void attach(const std::string& node_name, NodeBinding* binding) {
        node_name_ = node_name;
        binding_   = binding;
    }

    // RECEIVER: join the group for message T. CALL the supervisor → it allocates
    // {group_type, instance}; bind a SOCK_RDM recv socket at that address and
    // start (or extend) the recv thread that dispatches group frames through the
    // node's demux. group name = msg_type_name<T>() (the .art-derived wire name).
    template <typename T> Group join() {
        return join_kept_(msg_type_name<T>());
    }
    // BROADCASTER: resolve the group's TIPC type (allocate it if new) WITHOUT
    // taking an instance — so a pure sender learns where to multicast.
    template <typename T> Group resolve() {
        std::lock_guard<std::mutex> op(ops_);
        return call_join_(msg_type_name<T>(), /*join=*/false);
    }
    template <typename T> void leave() {
        std::lock_guard<std::mutex> op(ops_);
        joins_.erase(msg_type_name<T>());
        unbind_recv_(msg_type_name<T>());
    }

    // ---- OTP pg:monitor — the PRODUCER side -------------------------------
    // watch<T>(on_change): PgWatch the group (the supervisor returns the current
    // member list AND starts pushing PgMembership on every join/leave/reap).
    // Caches the member list; registers a handler on the node's binding so future
    // pushes refresh the cache + fire on_change (the {pg_join}/{pg_leave} hook —
    // OTP `pg:monitor`). The producer then broadcast<T>()s by looping the cache.
    // The watcher address = the node's OWN binding ({watcher_type, instance}); the
    // supervisor casts PgMembership there. Pass the node's bound addr.
    template <typename T>
    Group watch(uint32_t watcher_type, uint32_t watcher_instance,
                std::function<void()> on_change = {}) {
        const char* gname = msg_type_name<T>();
        uint16_t sid = RemoteCodec<T>::service_id;
        {
            std::lock_guard<std::mutex> lk(wmu_);
            watched_[sid].on_change = std::move(on_change);
            watched_[sid].group_name = gname;
        }
        // The supervisor pushes PgMembership as an RDM datagram (PG recv sockets
        // are RDM), so we MUST receive it on an RDM socket — NOT a GenServer's
        // SEQPACKET mux binding (an RDM sendto to a SEQPACKET-bound name is
        // dropped). So ALWAYS self-bind a dedicated RDM watcher socket, at
        // {kWatcherType, the socket's own port number}: a type no node is bound under,
        // so a watcher is in no node's name table, and a number the kernel gives once
        // per node (a pid is not: in pid namespaces two processes are 1). Reuse one
        // watcher socket across all watched groups (set once). watcher_type and
        // watcher_instance (the node's own address) are no longer used for it.
        (void)watcher_type; (void)watcher_instance;
        if (!pg_watch_bound_) {
            uint32_t winst = 0;
            if (bind_recv_(kWatcherType, 0, "__pg_watch__", &winst)) {
                pg_watch_addr_type_ = kWatcherType;
                pg_watch_addr_inst_ = winst;
            }
            pg_watch_bound_ = true;
        }
        return watch_now_(sid);
    }
    // The producer's current view of group T's members (the watch cache).
    template <typename T> std::vector<Member> members() {
        std::lock_guard<std::mutex> lk(wmu_);
        auto it = watched_.find(RemoteCodec<T>::service_id);
        return it == watched_.end() ? std::vector<Member>{} : it->second.members;
    }
    template <typename T> void unwatch(uint32_t wt, uint32_t wi) {
        std::lock_guard<std::mutex> op(ops_);
        {
            std::lock_guard<std::mutex> lk(wmu_);
            watched_.erase(RemoteCodec<T>::service_id);
        }
        std::string reply;
        call_watch_(msg_type_name<T>(), wt, wi, /*watch=*/false, reply);
    }

    // PRODUCER broadcast — OTP `[Pid ! Msg || Pid <- pg:get_members(group)]`.
    // Loop the WATCHED member cache and cast `payload` to each member's delivery
    // address. The impl drives this (via the generated broadcast_*), so it can
    // inspect members<T>() first (empty → stop work, e.g. logcat) or branch on
    // its own state. service_id = T's id (the members' register_cast demux key).
    template <typename T>
    void broadcast_members(const uint8_t* payload, uint16_t len) {
        std::vector<Member> snap;
        {
            std::lock_guard<std::mutex> lk(wmu_);
            auto it = watched_.find(RemoteCodec<T>::service_id);
            if (it != watched_.end()) snap = it->second.members;
        }
        for (const auto& m : snap)
            send_unicast_(m.type, m.instance, RemoteCodec<T>::service_id, payload, len);
    }

    // RECEIVER (non-node consumer, e.g. com's trace_link): join group T and route
    // each received record's RAW proto bytes to `sink` — no NodeBinding/demux
    // needed. The sink runs on the recv thread; keep it cheap (copy + enqueue).
    // Used where the consumer is not a GenServer node (a gRPC bridge, a tool).
    template <typename T>
    Group join_raw(std::function<void(const uint8_t*, uint16_t)> sink) {
        return join_raw_named(msg_type_name<T>(), std::move(sink));
    }

    // Same, but the group is named by STRING — for a non-node consumer that
    // deliberately keeps the message's proto/RemoteCodec header off its TU (e.g.
    // com's edge links, which forward raw bytes to the gRPC side). `group_name`
    // MUST be the wire type name (== msg_type_name<T>() on the producer side).
    Group join_raw_named(const char* group_name,
                         std::function<void(const uint8_t*, uint16_t)> sink) {
        raw_sink_ = std::move(sink);
        return join_kept_(group_name);
    }

    // Broadcast `payload` (already proto-encoded T) to the WHOLE group: one
    // datagram to the name-sequence {group_type, 0..~0} → kernel multicast to all
    // members. service_id = T's service_id (the members' register_cast demux key).
    // Best-effort (lossy, like UDP). `group_type` is the value resolve<T>() or
    // join<T>() returned.
    template <typename T>
    void broadcast(uint32_t group_type, const uint8_t* payload, uint16_t len) {
        send_multicast_(group_type, RemoteCodec<T>::service_id, payload, len);
    }

    // Encode `msg` into this thread's pg buffer, then cast it to each watched member
    // (broadcast_members) / multicast it to the group (broadcast). What the generated
    // broadcast_*() / pg_broadcast() call. A type whose nanopb max size cannot fit
    // does not build (the generated broadcast_*() static_asserts <Type>_size against
    // kMaxPgPayload); an encode failure anyway is counted and logged once (PgDrops).
    template <typename T>
    bool encode_broadcast_members(const T& msg) {
        auto& b = pg_encode_buffer();
        pb_ostream_t os = pb_ostream_from_buffer(b.data(), b.size());
        if (!pb_encode(&os, RemoteCodec<T>::fields(), &msg)) {
            note_pg_drop(msg_type_name<T>(), "encode", os.bytes_written);
            return false;
        }
        broadcast_members<T>(b.data(), static_cast<uint16_t>(os.bytes_written));
        return true;
    }
    template <typename T>
    bool encode_broadcast(uint32_t group_type, const T& msg) {
        auto& b = pg_encode_buffer();
        pb_ostream_t os = pb_ostream_from_buffer(b.data(), b.size());
        if (!pb_encode(&os, RemoteCodec<T>::fields(), &msg)) {
            note_pg_drop(msg_type_name<T>(), "encode", os.bytes_written);
            return false;
        }
        broadcast<T>(group_type, b.data(), static_cast<uint16_t>(os.bytes_written));
        return true;
    }

    // Leave every group and stop watching: for a node that goes while its process lives on. A
    // process that ends needs none of it, the supervisor sees that. Stops asking at the first
    // call that gets no answer (2 s at most).
    void leave_all() {
        std::vector<Bound> b;
        std::vector<std::string> w;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& x : bound_) if (x.group_name != "__pg_watch__") b.push_back(x);
        }
        {
            std::lock_guard<std::mutex> lk(wmu_);
            for (auto& [sid, x] : watched_) { (void)sid; w.push_back(x.group_name); }
        }
        shutdown();
        std::lock_guard<std::mutex> op(ops_);
        joins_.clear();
        std::string reply;
        for (auto& x : b) if (!call_leave_(x.group_name.c_str(), x.type, x.instance)) return;
        for (auto& g : w)
            if (!call_watch_(g.c_str(), pg_watch_addr_type_, pg_watch_addr_inst_, false, reply).ok) return;
    }

    void shutdown() {
        running_ = false;
        if (wake_fd_ >= 0) ::eventfd_write(wake_fd_, 1);   // end the poll now
        if (recv_thread_.joinable()) recv_thread_.join();
        if (top_fd_ >= 0) { ::close(top_fd_); top_fd_ = -1; }
        if (wake_fd_ >= 0) { ::close(wake_fd_); wake_fd_ = -1; }
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& b : bound_) if (b.fd >= 0) ::close(b.fd);
        bound_.clear();
    }

private:
    struct Bound {
        std::string group_name;
        uint32_t    type{0};
        uint32_t    instance{0};
        int         fd{-1};
    };

    // ---- the supervisor CALL (hand-framed; no supervisor-proto dep) --------
    //
    // FAILURE IS LOUD: pg membership is allocated by the SUPERVISOR — there is
    // no supervisor-less pg. A tester binary run outside a rig gets ok=false
    // here and the caller's feed silently never arrives, which reads as a
    // wiring bug (it isn't). The one-shot stderr line below names the real
    // cause + the working pattern: `theia start` ONE local rig — its
    // supervisor serves every tester process on the host — and run the other
    // testers alongside. (One warning per group, not per retry: join is often
    // polled until the supervisor comes up, and that path must not spam.)
    void warn_no_supervisor_(const char* what, const char* group_name) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!warned_groups_.insert(group_name).second) return;
        // One buffer, one write(2): two nodes warning concurrently must not
        // interleave their multi-line messages on the shared stderr.
        char buf[512];
        int n = std::snprintf(buf, sizeof(buf),
            "[PgClient] %s(%s) FAILED for node '%s': no supervisor answered at "
            "TIPC 0x%X:%u.\n"
            "  pg groups are allocated by the supervisor: a join or a watch is made "
            "as soon as one is there, nothing arrives before.\n"
            "  None at all? `theia start` one rig on this host (its supervisor "
            "serves all local testers).\n",
            what, group_name, node_name_.c_str(), kSupTipcType,
            sup_instance());
        if (n > 0)
            (void)!::write(2, buf, static_cast<size_t>(
                n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
    }
    Group call_join_(const char* group_name, bool join) {
        std::string req;
        pb_string(req, 1, node_name_.c_str(), node_name_.size());  // node_name
        pb_varint_field(req, 2, zigzag32(self_pid_));              // pid (sint32)
        pb_string(req, 3, group_name, std::strlen(group_name));    // group_name
        if (join) pb_varint_field(req, 4, 1);                      // join=true
        std::string reply;
        Group g;
        if (!call_(kJoinSid, req, reply)) {
            warn_no_supervisor_(join ? "pg_join" : "pg_resolve", group_name);
            return g;
        }
        // PgJoinReply { uint32 status=1; uint32 group_type=2; uint32 instance=3 }
        uint64_t status = 0, type = 0, inst = 0;
        pb_read_uint(reply, 1, status);
        pb_read_uint(reply, 2, type);
        pb_read_uint(reply, 3, inst);
        g.ok       = (status == 0);
        g.type     = static_cast<uint32_t>(type);
        g.instance = static_cast<uint32_t>(inst);
        return g;
    }
    bool call_leave_(const char* group_name, uint32_t group_type, uint32_t inst) {
        std::string req;
        pb_string(req, 1, node_name_.c_str(), node_name_.size());  // node_name
        pb_string(req, 2, group_name, std::strlen(group_name));    // group_name
        pb_varint_field(req, 3, group_type);                       // group_type
        pb_varint_field(req, 4, inst);                             // instance
        std::string reply;
        return call_(kLeaveSid, req, reply);
    }

    // Which supervisor is there: the socket that publishes its address. 0: none, or two at this moment.
    static uint64_t supervisor_now_() {
        const int fd = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (fd < 0) return 0;
        uint64_t who = 0;
        int n = 0;
        struct tipc_event e{};
        if (ask_topology_(fd, /*timeout=*/0))
            while (::recv(fd, &e, sizeof(e), 0) == static_cast<ssize_t>(sizeof(e)) && e.event == TIPC_PUBLISHED) {
                who = (static_cast<uint64_t>(e.port.node) << 32) | e.port.ref;
                ++n;
            }
        ::close(fd);
        return n == 1 ? who : 0;
    }
    static bool ask_topology_(int fd, uint32_t timeout) {
        struct sockaddr_tipc top{};
        top.family                  = AF_TIPC;
        top.addrtype                = TIPC_ADDR_NAME;
        top.addr.name.name.type     = TIPC_TOP_SRV;
        top.addr.name.name.instance = TIPC_TOP_SRV;
        struct tipc_subscr q{};
        q.seq     = {kSupTipcType, sup_instance(), sup_instance()};
        q.timeout = timeout;
        q.filter  = TIPC_SUB_PORTS;
        return ::connect(fd, reinterpret_cast<struct sockaddr*>(&top), sizeof(top)) == 0 &&
               ::send(fd, &q, sizeof(q), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(q));
    }

    Group join_kept_(const std::string& group) {
        Group g;
        {
            std::lock_guard<std::mutex> op(ops_);
            joins_.emplace(group, 0);
            g = join_now_(group, supervisor_now_());
        }
        if (!g.ok) look_again_ = true;
        start_recv_();
        return g;
    }
    // With ops_ held. One that this supervisor has given already is not asked for twice: it would count as two members.
    Group join_now_(const std::string& group, uint64_t sup) {
        uint64_t& by = joins_[group];
        if (sup && by == sup) {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& b : bound_) if (b.group_name == group) return {true, b.type, b.instance};
        }
        by = 0;
        Group g = call_join_(group.c_str(), /*join=*/true);
        // Its address is of the one before: the new one gives it to others.
        if (!g.ok) { close_bound_(group); return g; }
        // The answer is the address it holds (a supervisor gives a member its place back): it stays bound, and nothing
        // cast to it meanwhile is lost. Otherwise the old one goes and the new one is bound.
        bool kept = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto& b : bound_) kept |= b.group_name == group && b.fd >= 0 && b.type == g.type && b.instance == g.instance;
        }
        if (!kept) {
            close_bound_(group);
            if (!bind_recv_(g.type, g.instance, group.c_str())) { call_leave_(group.c_str(), g.type, g.instance); return {}; }
        }
        by = supervisor_now_() == sup ? sup : 0;                  // another one came meanwhile: once more
        return g;
    }
    // on_change runs without ops_: it may join, or wait for one who does.
    Group watch_now_(uint16_t sid) {
        Group g;
        std::string reply, group;
        {
            std::lock_guard<std::mutex> op(ops_);
            const uint64_t sup = supervisor_now_();
            {
                std::lock_guard<std::mutex> lk(wmu_);
                auto it = watched_.find(sid);
                if (it == watched_.end()) return g;
                group = it->second.group_name;
            }
            g = call_watch_(group.c_str(), pg_watch_addr_type_, pg_watch_addr_inst_, /*watch=*/true, reply);
            std::lock_guard<std::mutex> lk(wmu_);
            auto it = watched_.find(sid);
            if (it != watched_.end()) it->second.by = g.ok && supervisor_now_() == sup ? sup : 0;
        }
        if (g.ok) apply_membership_(reply);
        else look_again_ = true;
        return g;
    }
    // On the recv thread: every join and watch that the present supervisor does not know. False: something is open still.
    bool catch_up_() {
        const uint64_t sup = supervisor_now_();
        if (!sup) return true;                                    // its coming wakes this thread
        std::vector<std::string> late;
        std::vector<uint16_t> late_watches;
        {
            std::lock_guard<std::mutex> op(ops_);
            for (auto& [group, by] : joins_) if (by != sup) late.push_back(group);
            // Their addresses are let go by join_now_ when the answer is another one, or none.
            if (!late.empty() && call_fd_ >= 0) { ::close(call_fd_); call_fd_ = -1; }
        }
        {
            std::lock_guard<std::mutex> lk(wmu_);
            for (auto& [sid, w] : watched_) if (w.by != sup) late_watches.push_back(sid);
        }
        bool all = true;
        for (auto& group : late) {
            std::lock_guard<std::mutex> op(ops_);
            if (!running_) return true;
            if (joins_.count(group)) all = join_now_(group, sup).ok && joins_[group] && all;
        }
        for (const uint16_t sid : late_watches) {
            if (!running_) return true;
            all = watch_now_(sid).ok && all;
        }
        return all;
    }
    void close_bound_(const std::string& group) {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = bound_.begin(); it != bound_.end();)
            if (it->group_name == group) { ::close(it->fd); it = bound_.erase(it); }
            else ++it;
    }

    // PgWatch CALL → PgMembership reply, the member list, in `reply`.
    Group call_watch_(const char* group_name, uint32_t watcher_type,
                      uint32_t watcher_instance, bool watch, std::string& reply) {
        std::string req;
        pb_string(req, 1, node_name_.c_str(), node_name_.size());  // node_name
        pb_string(req, 2, group_name, std::strlen(group_name));    // group_name
        pb_varint_field(req, 3, watcher_type);                     // watcher_type
        pb_varint_field(req, 4, watcher_instance);                 // watcher_instance
        if (watch) pb_varint_field(req, 5, 1);                     // watch=true
        Group g;
        if (!call_(kWatchSid, req, reply)) {
            warn_no_supervisor_("pg_watch", group_name);
            return g;
        }
        g.ok = true;
        uint64_t gtype = 0;
        pb_read_uint(reply, 3, gtype);                            // group_type=3
        g.type = static_cast<uint32_t>(gtype);
        return g;
    }

    // One SEQPACKET connect to the supervisor + send a GEN_CALL + read the reply.
    bool call_(uint16_t service_id, const std::string& req, std::string& reply) {
        if (call_fd_ < 0 && !connect_()) return false;
        if (!send_call_(service_id, req)) {                       // peer gone?
            ::close(call_fd_); call_fd_ = -1;
            if (!connect_() || !send_call_(service_id, req)) return false;
        }
        if (recv_reply_(reply)) return true;
        ::close(call_fd_); call_fd_ = -1;                         // a late answer is not the next call's
        return false;
    }
    bool connect_() {
        call_fd_ = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (call_fd_ < 0) return false;
        struct sockaddr_tipc a{};
        a.family                  = AF_TIPC;
        a.addrtype                = TIPC_ADDR_NAME;
        a.addr.name.name.type     = kSupTipcType;
        a.addr.name.name.instance = sup_instance();
        a.scope                   = TIPC_CLUSTER_SCOPE;
        for (int i = 0; i < 6; ++i) {   // retry stale bindings (probe-connect memory)
            if (::connect(call_fd_, reinterpret_cast<struct sockaddr*>(&a),
                          sizeof(a)) == 0) return true;
            ::close(call_fd_);
            call_fd_ = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            if (call_fd_ < 0) return false;
        }
        ::close(call_fd_); call_fd_ = -1;
        return false;
    }
    bool send_call_(uint16_t service_id, const std::string& req) {
        TheiaMsgHeader hdr{};
        hdr.bus_type           = kBusTypeRpc;
        hdr.msg_type           = kMsgGenCall;
        hdr.proto_len          = static_cast<uint16_t>(req.size());
        hdr.rpc.service_id     = service_id;
        hdr.rpc.method_id      = 0;
        hdr.rpc.correlation_id = ++corr_;
        std::string frame(sizeof(hdr) + req.size(), '\0');
        std::memcpy(&frame[0], &hdr, sizeof(hdr));
        std::memcpy(&frame[sizeof(hdr)], req.data(), req.size());
        return ::send(call_fd_, frame.data(), frame.size(), MSG_NOSIGNAL) ==
               static_cast<ssize_t>(frame.size());
    }
    bool recv_reply_(std::string& out) {
        struct pollfd p{call_fd_, POLLIN, 0};
        if (::poll(&p, 1, 2000) <= 0) return false;             // 2s budget
        uint8_t buf[512];
        ssize_t n = ::recv(call_fd_, buf, sizeof(buf), 0);
        if (n < static_cast<ssize_t>(sizeof(TheiaMsgHeader))) return false;
        TheiaMsgHeader hdr{};
        std::memcpy(&hdr, buf, sizeof(hdr));
        out.assign(reinterpret_cast<char*>(buf + sizeof(hdr)),
                   static_cast<size_t>(n) - sizeof(hdr));
        return true;
    }

    // ---- the receive side: bind {group_type, instance}, dispatch via demux --
    // own: bind at the socket's own port number in place of `instance`, and say which.
    bool bind_recv_(uint32_t type, uint32_t instance, const char* group_name, uint32_t* own = nullptr) {
        int fd = ::socket(AF_TIPC, SOCK_RDM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        if (own) {
            struct sockaddr_tipc id{};
            socklen_t len = sizeof(id);
            if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&id), &len) < 0 || id.addrtype != TIPC_ADDR_ID) {
                ::close(fd);
                return false;
            }
            instance = *own = id.addr.id.ref;
        }
        struct sockaddr_tipc a{};
        a.family                  = AF_TIPC;
        a.addrtype                = TIPC_ADDR_NAME;
        a.addr.name.name.type     = type;
        a.addr.name.name.instance = instance;
        a.scope                   = TIPC_CLUSTER_SCOPE;
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&a), sizeof(a)) < 0) {
            ::close(fd);
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            bound_.push_back({group_name, type, instance, fd});
        }
        start_recv_();
        return true;
    }
    void unbind_recv_(const char* group_name) {
        Bound dead;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = bound_.begin(); it != bound_.end(); ++it) {
                if (it->group_name == group_name) {
                    dead = *it;
                    bound_.erase(it);
                    break;
                }
            }
        }
        if (dead.fd >= 0) {
            ::close(dead.fd);   // recv loop drops the fd on its next poll rebuild
            call_leave_(group_name, dead.type, dead.instance);
        }
    }
    void start_recv_() {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true)) return;  // already up
        wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        top_fd_ = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        if (top_fd_ >= 0 && !ask_topology_(top_fd_, TIPC_WAIT_FOREVER)) { ::close(top_fd_); top_fd_ = -1; }
        look_again_ = true;                                       // one may have come before this subscription
        recv_thread_ = std::thread([this] { recv_loop_(); });
    }
    void recv_loop_() {
        auto next = std::chrono::steady_clock::now();
        while (running_) {
            if (look_again_ && std::chrono::steady_clock::now() >= next) {
                look_again_ = false;
                if (!catch_up_()) look_again_ = true;
                next = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
            std::vector<int> fds;
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (auto& b : bound_) if (b.fd >= 0) fds.push_back(b.fd);
            }
            std::vector<struct pollfd> pfds;
            pfds.reserve(fds.size() + 1);
            for (int fd : fds) pfds.push_back({fd, POLLIN, 0});
            pfds.push_back({top_fd_, POLLIN, 0});    // the supervisor comes or goes; poll ignores a -1
            pfds.push_back({wake_fd_, POLLIN, 0});   // shutdown()
            int r = ::poll(pfds.data(), pfds.size(), 200);
            pfds.pop_back();
            if (r > 0 && pfds.back().revents) {
                struct tipc_event e{};
                if (::recv(top_fd_, &e, sizeof(e), MSG_DONTWAIT) == static_cast<ssize_t>(sizeof(e))) {
                    look_again_ = true;
                    next = std::chrono::steady_clock::now();
                } else if (errno != EAGAIN && errno != EINTR) {
                    ::close(top_fd_); top_fd_ = -1;
                }
            }
            pfds.pop_back();
            if (r <= 0) continue;
            // A group datagram can be as large as TIPC allows (66000 B: SprLaneSet's
            // limit is 35.9 KB, TrafficControlSet's 8.7 KB). The buffer was 8 KB on the
            // stack: a larger frame was TRUNCATED by recv and dropped by the decoder,
            // silently. One heap buffer for this thread, of TIPC's maximum.
            static thread_local std::vector<uint8_t> buf(kMaxGroupFrame);
            for (auto& pf : pfds) {
                if (!(pf.revents & POLLIN)) continue;
                // MSG_TRUNC: the datagram's REAL length, so a truncated one is seen.
                ssize_t n = ::recv(pf.fd, buf.data(), buf.size(), MSG_TRUNC);
                if (n < static_cast<ssize_t>(sizeof(TheiaMsgHeader))) continue;
                if (static_cast<size_t>(n) > buf.size()) {
                    note_pg_drop("pg frame", "truncated on receive", static_cast<size_t>(n));
                    continue;
                }
                dispatch_frame_(buf.data(), static_cast<size_t>(n));
            }
        }
    }
    // Route a received group frame: to a raw sink (non-node consumer) if set,
    // else through the node's OWN demux table — the same entries[service_id]
    // .dispatch the mux would invoke for a SEQPACKET cast.
    void dispatch_frame_(const uint8_t* frame, size_t n) {
        TheiaMsgHeader hdr{};
        std::memcpy(&hdr, frame, sizeof(hdr));
        uint16_t len = hdr.proto_len;
        if (sizeof(hdr) + len > n) {      // shorter than its header says: never half-decode it
            char what[32];
            std::snprintf(what, sizeof(what), "pg sid 0x%04x", unsigned(hdr.rpc.service_id));
            note_pg_drop(what, "short frame", n);
            return;
        }
        // A PgMembership push (OTP pg:monitor) ALWAYS refreshes the watch cache,
        // whether this client has a node binding (a GenServer watcher) or a bare
        // recv socket (a runnable watcher, e.g. the LOG pump).
        if (hdr.rpc.service_id == kMembershipSid) {
            apply_membership_(std::string(
                reinterpret_cast<const char*>(frame + sizeof(hdr)), len));
            return;
        }
        if (raw_sink_) { raw_sink_(frame + sizeof(hdr), len); return; }
        if (!binding_) return;
        auto it = binding_->entries.find(hdr.rpc.service_id);
        if (it == binding_->entries.end()) return;   // not a type this node takes
        it->second.dispatch(frame + sizeof(hdr), len, /*reply_fd=*/-1,
                            hdr.rpc.correlation_id);
    }

    // ---- the name-sequence multicast send ---------------------------------
    void send_multicast_(uint32_t group_type, uint16_t service_id,
                         const uint8_t* payload, uint16_t len) {
        int fd = ::socket(AF_TIPC, SOCK_RDM | SOCK_CLOEXEC, 0);   // datagram (RDM) for multicast
        if (fd < 0) return;
        struct sockaddr_tipc a{};
        a.family               = AF_TIPC;
        a.addrtype             = TIPC_ADDR_NAMESEQ;     // a RANGE → multicast
        a.scope                = TIPC_CLUSTER_SCOPE;
        a.addr.nameseq.type    = group_type;
        a.addr.nameseq.lower   = 0;
        a.addr.nameseq.upper   = ~0u;                   // all instances in the group
        TheiaMsgHeader hdr{};
        hdr.bus_type           = kBusTypeRpc;
        hdr.msg_type           = kMsgGenCast;
        hdr.proto_len          = len;
        hdr.rpc.service_id     = service_id;
        hdr.rpc.method_id      = 0;
        hdr.rpc.correlation_id = 0;
        std::string frame(sizeof(hdr) + len, '\0');
        std::memcpy(&frame[0], &hdr, sizeof(hdr));
        if (len) std::memcpy(&frame[sizeof(hdr)], payload, len);
        (void)::sendto(fd, frame.data(), frame.size(), MSG_NOSIGNAL | MSG_DONTWAIT,
                       reinterpret_cast<struct sockaddr*>(&a), sizeof(a));
        ::close(fd);
    }

    // OTP per-member cast — RDM datagram to ONE member's {type,instance} (matches
    // the member's bound recv socket). Best-effort, like `Pid ! Msg`.
    void send_unicast_(uint32_t type, uint32_t instance, uint16_t service_id,
                       const uint8_t* payload, uint16_t len) {
        int fd = ::socket(AF_TIPC, SOCK_RDM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        struct sockaddr_tipc a{};
        a.family                  = AF_TIPC;
        a.addrtype                = TIPC_ADDR_NAME;
        a.scope                   = TIPC_CLUSTER_SCOPE;
        a.addr.name.name.type     = type;
        a.addr.name.name.instance = instance;
        TheiaMsgHeader hdr{};
        hdr.bus_type           = kBusTypeRpc;
        hdr.msg_type           = kMsgGenCast;
        hdr.proto_len          = len;
        hdr.rpc.service_id     = service_id;
        hdr.rpc.method_id      = 0;
        hdr.rpc.correlation_id = 0;
        std::string frame(sizeof(hdr) + len, '\0');
        std::memcpy(&frame[0], &hdr, sizeof(hdr));
        if (len) std::memcpy(&frame[sizeof(hdr)], payload, len);
        (void)::sendto(fd, frame.data(), frame.size(), MSG_NOSIGNAL | MSG_DONTWAIT,
                       reinterpret_cast<struct sockaddr*>(&a), sizeof(a));
        ::close(fd);
    }

    // ---- OTP pg:monitor — watch cache + PgMembership push handling ---------
    // Register a handler on the node's binding for the supervisor's PgMembership
    // push (service_id = kMembershipSid). Idempotent. Routes a push into
    // apply_membership_ (refresh the cache + fire on_change). Needs a binding —
    // a node with a config_mux binding (the normal reporting FC case).
    void install_membership_handler_() {
        if (!binding_ || membership_handler_installed_) return;
        membership_handler_installed_ = true;
        InboundEntry e;
        e.kind = InboundEntry::Kind::Cast;
        e.dispatch = [this](const uint8_t* p, uint16_t len, int, uint32_t) {
            apply_membership_(std::string(reinterpret_cast<const char*>(p), len));
        };
        binding_->entries[kMembershipSid] = std::move(e);
    }
    // Parse a PgMembership { status=1, group_name=2, group_type=3,
    // repeated PgMember members=4 (each {tipc_type=1, tipc_instance=2}) } and
    // replace the cached member list for that group; fire its on_change.
    void apply_membership_(const std::string& b) {
        std::string gname;
        pb_read_string(b, 2, gname);
        std::vector<Member> mem;
        size_t i = 0;
        while (i < b.size()) {                     // scan top-level fields for #4
            uint64_t key = 0; if (!rd_varint(b, i, key)) break;
            uint32_t f = key >> 3, w = key & 7;
            if (w == 2) {                          // length-delimited
                uint64_t l = 0; if (!rd_varint(b, i, l)) break;
                if (f == 4) {                      // a PgMember sub-message
                    std::string sub = b.substr(i, l);
                    uint64_t t = 0, inst = 0;
                    pb_read_uint(sub, 1, t);
                    pb_read_uint(sub, 2, inst);
                    mem.push_back({static_cast<uint32_t>(t),
                                   static_cast<uint32_t>(inst)});
                }
                i += l;
            } else if (w == 0) { uint64_t t; if (!rd_varint(b, i, t)) break; }
            else break;
        }
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lk(wmu_);
            for (auto& [sid, w] : watched_) {
                if (w.group_name == gname) {
                    w.members = mem;
                    cb = w.on_change;
                    break;
                }
            }
        }
        if (cb) cb();
    }

    // ---- minimal proto3 helpers (encode + a uint-field reader) -------------
    static uint64_t zigzag32(int32_t v) {
        return static_cast<uint32_t>((v << 1) ^ (v >> 31));
    }
    static void pb_varint(std::string& o, uint64_t v) {
        while (v >= 0x80) { o.push_back(char((v & 0x7f) | 0x80)); v >>= 7; }
        o.push_back(static_cast<char>(v));
    }
    static void pb_tag(std::string& o, uint32_t f, uint32_t w) {
        pb_varint(o, (static_cast<uint64_t>(f) << 3) | w);
    }
    static void pb_varint_field(std::string& o, uint32_t f, uint64_t v) {
        pb_tag(o, f, 0); pb_varint(o, v);
    }
    static void pb_string(std::string& o, uint32_t f, const char* s, size_t n) {
        if (!s || !n) return;
        pb_tag(o, f, 2); pb_varint(o, n); o.append(s, n);
    }
    // Read a varint field `field` from proto3 bytes (the reply); leaves out=0 if absent.
    static void pb_read_uint(const std::string& b, uint32_t field, uint64_t& out) {
        size_t i = 0;
        while (i < b.size()) {
            uint64_t key = 0; if (!rd_varint(b, i, key)) return;
            uint32_t f = key >> 3, w = key & 7;
            if (f == field && w == 0) { rd_varint(b, i, out); return; }
            if (w == 0) { uint64_t t; if (!rd_varint(b, i, t)) return; }
            else if (w == 2) { uint64_t l; if (!rd_varint(b, i, l)) return; i += l; }
            else return;
        }
    }
    static bool rd_varint(const std::string& b, size_t& i, uint64_t& out) {
        out = 0; int sh = 0;
        while (i < b.size()) {
            uint8_t c = static_cast<uint8_t>(b[i++]);
            out |= static_cast<uint64_t>(c & 0x7f) << sh;
            if (!(c & 0x80)) return true;
            sh += 7; if (sh > 63) return false;
        }
        return false;
    }
    // Read a length-delimited string field `field` from proto3 bytes.
    static void pb_read_string(const std::string& b, uint32_t field,
                               std::string& out) {
        size_t i = 0;
        while (i < b.size()) {
            uint64_t key = 0; if (!rd_varint(b, i, key)) return;
            uint32_t f = key >> 3, w = key & 7;
            if (w == 2) {
                uint64_t l = 0; if (!rd_varint(b, i, l)) return;
                if (f == field) { out.assign(b, i, l); return; }
                i += l;
            } else if (w == 0) { uint64_t t; if (!rd_varint(b, i, t)) return; }
            else return;
        }
    }

    // One watched group's cache (OTP pg:monitor state).
    struct Watched {
        std::string           group_name;
        std::vector<Member>   members;
        std::function<void()> on_change;
        uint64_t              by{0};         // the supervisor that knows of it; 0: none yet
    };

    pid_t              self_pid_;
    std::string        node_name_;
    NodeBinding*       binding_ = nullptr;   // the node's demux (not owned)
    std::function<void(const uint8_t*, uint16_t)> raw_sink_;  // non-node consumer
    int                call_fd_ = -1;
    uint32_t           corr_ = 0;

    std::mutex         ops_;                 // one talk with the supervisor at a time; before mu_ and wmu_
    std::map<std::string, uint64_t> joins_;  // the groups this node wants → the supervisor that gave each; 0: none yet
    std::atomic<bool>  look_again_{false};
    int                top_fd_{-1};          // the kernel tells of a supervisor that comes or goes

    std::mutex         mu_;
    std::vector<Bound> bound_;               // joined groups (recv sockets)
    std::set<std::string> warned_groups_;    // one no-supervisor warning per group
    std::atomic<bool>  running_{false};
    std::thread        recv_thread_;
    int                wake_fd_{-1};             // shutdown() ends the recv poll with it

    std::mutex                       wmu_;   // guards watched_
    std::map<uint16_t, Watched>      watched_;   // service_id(T) → watch cache
    bool                             membership_handler_installed_{false};
    bool                             pg_watch_bound_{false};  // RDM watcher socket up
    uint32_t                         pg_watch_addr_type_{0};  // its addr (→ supervisor)
    uint32_t                         pg_watch_addr_inst_{0};
};

}}  // namespace theia::runtime
