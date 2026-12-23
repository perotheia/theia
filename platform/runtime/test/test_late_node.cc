// A node bound on a running mux and withdrawn from it, again and again, while others call it
// and while it waits for others itself.
#include "GenServer.hh"
#include "NodeRef.hh"
#include "TimerService.hh"
#include "TipcMux.hh"
#include "test_codecs.hh"
#include "own_net.hh"
#include <dirent.h>
#include <atomic>
#include <ctime>
#include <fstream>
namespace rt = theia::runtime;
using Get = platform_runtime_test_Get;
using GetReply = platform_runtime_test_GetReply;
using Inc = platform_runtime_test_Inc;
constexpr uint32_t T = 0xE0020002u, kHung = 0xE0020003u;
using Clock = std::chrono::steady_clock;
static int ms(Clock::time_point t) { return int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count()); }

struct St { int n = 0; };
static std::atomic<int> handled{0}, terminated{0}, peer_tag{-1};
struct Late : rt::GenServer<Late, St> {
    static constexpr const char* kNodeName = "late";
    rt::RemoteRef<Late, kHung, 0> peer;       // accepts and never answers
    GetReply handle_call(const Get&, St& s) { ++handled; GetReply r{}; r.value = ++s.n; return r; }
    void handle_cast(const Inc& m, St& s) { ++handled; s.n += m.n; }
    void handle_info(const char* what, St&) {
        if (std::string(what) == "wait_for_peer") {
            if (peer.client().is_open() || peer.connect(1000)) peer_tag = int(rt::call<GetReply>(peer, Get{}, 0, 30000).tag);
        } else if (std::string(what) == "dial_hung") {
            rt::RemoteRef<Late, kHung, 1> p; p.connect(30000);
        } else if (std::string(what) == "dial_absent") {
            rt::RemoteRef<Late, 0xE0020099u, 0> nobody; nobody.connect(30000);
        }
    }
    void terminate(const char*, St&) noexcept { ++terminated; }
};
using Ref = rt::RemoteRef<Late, T, 0>;

struct Watcher : rt::GenServer<Watcher, St> {      // monitors the late node, or is one that monitors
    static constexpr const char* kNodeName = "watcher";
    Ref ref; std::atomic<int> downs{0};
    void handle_info(const char* what, St&) {
        if (std::string(what) == "watch") { ref.connect(1000); ref.monitor(*this); }
        else if (std::string(what) == "down:late") ++downs;
    }
};

struct Inline {
    static constexpr const char* kNodeName = "inline";
    rt::TipcMux* m = nullptr; rt::NodeBinding* b = nullptr; std::atomic<int> r{-1};
    void on(const Inc&) noexcept { r = bool(m->unbind(b)); }
};

struct Bound {                       // what a loaded library does
    rt::TipcMux& mux; Late* node = new Late; rt::NodeBinding* b;
    explicit Bound(rt::TipcMux& m, uint32_t inst = 0) : mux(m), b(m.add_node(*node, T, inst)) {
        mux.register_call<Get, GetReply>(b, *node);
        mux.register_cast<Inc>(b, *node);
        node->start();
        opened = mux.open(b);
    }
    bool opened = false;
    int unload(int grace = 500) {
        const auto t = Clock::now();
        auto u = mux.unbind(b);
        CHECK(bool(u), "unbind found nothing");
        node->stop_within(grace, "unload");
        if (auto* ts = rt::process_timers_if_set()) ts->cancel_all(*node);
        delete node;
        return ms(t);
    }
};
static int entries(const char* dir) {
    int n = 0; DIR* d = ::opendir(dir);
    while (::readdir(d)) ++n;
    ::closedir(d); return n;
}
static int watched_fds() {           // all epoll registrations of the process
    int n = 0; DIR* d = ::opendir("/proc/self/fdinfo");
    while (dirent* e = ::readdir(d)) {
        std::ifstream f(std::string("/proc/self/fdinfo/") + e->d_name);
        for (std::string l; std::getline(f, l);) n += l.rfind("tfd:", 0) == 0;
    }
    ::closedir(d); return n;
}

int main() {
    own_net();
    rt::TimerService timers; rt::set_process_timers(&timers);
    rt::TipcMux mux; rt::set_process_mux(&mux); mux.start();
    ::usleep(20000);
    const int fds0 = entries("/proc/self/fd"), threads0 = entries("/proc/self/task"), ep0 = watched_fds();

    {   // exchange, unbind, send again
        Bound l(mux); Ref r;
        CHECK(l.opened && published(T, 0) == 1, "bound on a running mux");
        CHECK(r.connect(1000), "connect");
        CHECK(rt::call<GetReply>(r, Get{}, 0, 1000).tag == rt::CallTag::Reply, "a call");
        auto u = mux.unbind(l.b);
        CHECK(bool(u) && published(T, 0) == 0, "the address left the name table");
        const int before = handled;
        rt::cast(r, Inc{}); ::usleep(100000);
        CHECK(handled == before, "a message was dispatched after unbind");
        CHECK(!mux.unbind(l.b), "a second unbind finds nothing");
        l.node->stop_within(500); delete l.node;
        Ref again; CHECK(!again.connect(50), "nobody answers at the address");
    }
    CHECK(published(T, 0) == 0, "gone");

    {   // unbind while two callers call as fast as they can
        std::atomic<bool> run{true}; std::atomic<int> ok{0}, no{0};
        auto caller = [&] {
            while (run) {
                Ref r;
                if (!r.connect(20)) continue;
                for (int i = 0; i < 50 && run; ++i) {
                    auto a = rt::call<GetReply>(r, Get{}, 0, 40);
                    if (a.tag != rt::CallTag::Reply) { ++no; break; }
                    ++ok;
                }
            }
        };
        std::thread a(caller), b(caller);
        int worst = 0;
        for (int i = 0; i < 60; ++i) { Bound l(mux); ::usleep(10000); worst = std::max(worst, l.unload()); }
        run = false; a.join(); b.join();
        CHECK(ok > 100 && no > 0, "calls were in flight: %d answered, %d cut off", ok.load(), no.load());
        CHECK(worst < 400, "an unload under load took %d ms", worst);
        std::printf("under load: %d answered, %d cut off, slowest unload %d ms\n", ok.load(), no.load(), worst);
    }

    {   // the node itself waits for a peer that hangs, or for one that is not there
        int hung[2];                         // instance 0 accepts and is silent, 1 does not even accept
        for (uint32_t i : {0u, 1u}) {
            hung[i] = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            sockaddr_tipc a{}; a.family = AF_TIPC; a.addrtype = TIPC_ADDR_NAME; a.scope = TIPC_NODE_SCOPE;
            a.addr.name.name = {kHung, i};
            CHECK(::bind(hung[i], reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::listen(hung[i], 4) == 0, "hung peer");
        }
        int silent = -1;
        std::thread accept_one([&] { silent = ::accept(hung[0], nullptr, nullptr); });
        const int ep = watched_fds();
        for (const char* what : {"wait_for_peer", "dial_hung", "dial_absent"}) {
            Bound l(mux); terminated = 0;
            rt::post_info(*l.node, what);
            for (int i = 0; i < 3; ++i) rt::post_info(*l.node, what);      // more of it is queued
            ::usleep(200000);
            const int took = l.unload(300);
            CHECK(took >= 250 && took < 700, "%s: unload took %d ms, the grace was 300", what, took);
            CHECK(terminated == 1, "%s: terminate() ran %d times", what, terminated.load());
            std::printf("%s: unloaded in %d ms\n", what, took);
        }
        CHECK(peer_tag == int(rt::CallTag::Timeout), "the waiting call ended as %d", peer_tag.load());
        CHECK(watched_fds() == ep, "watchers left: %d, before %d", watched_fds(), ep);
        accept_one.join(); ::close(silent); ::close(hung[0]); ::close(hung[1]);
    }

    {   // a caller learns of the unload at once: its call ends, its monitor fires, it can connect again
        Watcher w; w.start();
        auto* l = new Bound(mux);
        rt::post_info(w, "watch"); ::usleep(50000);
        Ref r; CHECK(r.connect(1000), "connect");
        auto u = mux.unbind(l->b);
        const auto t = Clock::now(); int took = -1, tag = -1;
        std::thread caller([&] { tag = int(rt::call<GetReply>(r, Get{}, 0, 5000).tag); took = ms(t); });
        ::usleep(100000);
        CHECK(w.downs == 0 && took == -1, "told before the node has stopped");
        l->node->stop_within(500); delete l->node; delete l;
        { auto closes = std::move(u); }
        caller.join(); ::usleep(50000);
        CHECK(tag == int(rt::CallTag::Error) && took < 1000, "a call sent after unbind ended as %d after %d ms of 5000", tag, took);
        CHECK(w.downs == 1, "the monitor fired %d times", w.downs.load());
        Bound next(mux);
        CHECK(r.connect(1000) && rt::call<GetReply>(r, Get{}, 0, 1000).tag == rt::CallTag::Reply, "the same ref reaches the next one");
        next.unload(); w.stop();
    }
    {   // a node that monitors a peer goes first, then the peer: nobody is told, nothing is left
        const int ep = watched_fds();
        Bound peer(mux);
        auto* w = new Watcher; w->start(); rt::post_info(*w, "watch"); ::usleep(50000);
        w->stop_within(500); delete w;
        peer.unload(); ::usleep(50000);
        CHECK(watched_fds() == ep, "watchers left: %d, before %d", watched_fds(), ep);
    }

    {   // timers of a node that goes
        auto* n = new Late; n->start();
        auto held = std::make_shared<int>(1); std::atomic<int> fired{0};
        timers.send_after_lambda(60, [held, &fired] { ++fired; }, n);
        timers.send_after(60, *n, "x");
        timers.send_after_lambda(60, [&fired] { fired += 100; });         // somebody else's
        timers.cancel_all(*n);
        CHECK(held.use_count() == 1, "cancel_all returned and the action still exists");
        std::atomic<bool> in{false}, out{false};
        timers.send_after_lambda(0, [held, &in, &out] { in = true; ::usleep(150000); out = true; }, n);
        while (!in) ::usleep(1000);
        timers.cancel_all(*n);
        CHECK(out && held.use_count() == 1, "cancel_all did not wait for a timer that was firing");
        n->stop(); delete n; ::usleep(150000);
        CHECK(fired == 100, "timers fired: %d", fired.load());
    }

    {   // a mux that was woken sleeps again
        { Bound l(mux); l.unload(); }
        const auto c = std::clock(); ::usleep(300000);
        const double busy = double(std::clock() - c) / CLOCKS_PER_SEC;
        CHECK(busy < 0.1, "the idle process used %.2f s of 0.3 s", busy);
    }

    {   // on the mux's own thread: refused, not a dead lock
        Inline n;
        n.m = &mux; n.b = mux.bind_listener(T, 7);
        mux.register_cast_inline<Inc>(n.b, n, &Inline::on);
        rt::cast(n, Inc{}, rt::TipcAddr{T, 7}); ::usleep(100000);
        CHECK(n.r == 0, "unbind on the mux thread: %d", n.r.load());
        mux.unbind(n.b);
    }

    int bad_calls = 0;
    for (int i = 0; i < 200; ++i) {
        Bound l(mux);
        CHECK(l.opened, "round %d: the address just withdrawn is 'taken'", i);
        Ref r; r.connect(500);
        bad_calls += rt::call<GetReply>(r, Get{}, 0, 500).tag != rt::CallTag::Reply;
        l.unload();
    }
    ::usleep(50000);
    CHECK(bad_calls == 0, "%d of 200 rounds without an answer", bad_calls);
    CHECK(entries("/proc/self/fd") == fds0, "files %d, before %d", entries("/proc/self/fd"), fds0);
    CHECK(entries("/proc/self/task") == threads0, "threads %d, before %d", entries("/proc/self/task"), threads0);
    CHECK(watched_fds() == ep0, "watched %d, before %d", watched_fds(), ep0);

    Bound l(mux); mux.stop();                                             // a mux that has stopped
    l.unload();
    rt::set_process_timers(nullptr);
    return done();
}
