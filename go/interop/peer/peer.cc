// The C++ side of the interoperability test: one node on the C++ runtime, wired by
// hand as gen-fc's main.cc does. interop_test.go starts it under the real supervisor.
//
//   cast or broadcast All   → cast back to the Go node as decoded and encoded here
//   call Big                → the same Big as the reply
//   cast Seq, Seq2          → counted; `late` = arrived after a later number
//   call Ask{what}          1 the counts · 2 cast 2,000 Seq/Seq2 in turn to the Go node
//                           3 broadcast 200 Seq · 4 call the Go node, pass its answer on
//                           5 sleep 2 s · 6 exit(3)
#include "GenServer.hh"
#include "HeartbeatPublisher.hh"
#include "Logger.hh"
#include "MachineInstance.hh"
#include "NodeRef.hh"
#include "PgClient.hh"
#include "TipcMux.hh"
#include "interop.pb.h"

#include <signal.h>
#include <unistd.h>

namespace rt = ::theia::runtime;

THEIA_DECLARE_REMOTE_CODEC(theia_interop_All)
THEIA_DECLARE_REMOTE_CODEC(theia_interop_Big)
THEIA_DECLARE_REMOTE_CODEC(theia_interop_Seq)
THEIA_DECLARE_REMOTE_CODEC(theia_interop_Seq2)
THEIA_DECLARE_REMOTE_CODEC(theia_interop_Ask)
THEIA_DECLARE_REMOTE_CODEC(theia_interop_Told)

struct GoNode { static constexpr const char* kNodeName = "go_node"; };
struct PeerState {
    uint32_t count = 0, late = 0, next = 0;
    rt::RemoteRef<GoNode, 0xD0020002u, 0u> go;
    bool connected = false;
    rt::PgClient pg;
};

class Peer : public rt::GenServer<Peer, PeerState> {
public:
    static constexpr const char* kNodeName = "cxx_peer";
    using rt::GenServer<Peer, PeerState>::handle_cast;

    void handle_cast(const theia_interop_All& m, PeerState& s) { to_go(m, s); }
    void handle_cast(const theia_interop_Seq& m, PeerState& s) { seq(m.n, s); }
    void handle_cast(const theia_interop_Seq2& m, PeerState& s) { seq(m.n, s); }
    theia_interop_Big handle_call(const theia_interop_Big& m, PeerState&) { return m; }

    theia_interop_Told handle_call(const theia_interop_Ask& a, PeerState& s) {
        theia_interop_Told t{};
        switch (a.what) {
        case 1:
            t.count = s.count; t.late = s.late;
            s.count = s.late = s.next = 0;
            break;
        case 2:
            for (uint32_t i = 0; i < 2000; ++i) {
                if (i % 2) { theia_interop_Seq2 m{}; m.n = i; t.count += to_go(m, s); }
                else       { theia_interop_Seq  m{}; m.n = i; t.count += to_go(m, s); }
            }
            break;
        case 3:
            s.pg.watch<theia_interop_Seq>(0, 0);
            for (uint32_t i = 0; i < 200; ++i) {
                theia_interop_Seq m{}; m.n = i;
                t.count += s.pg.encode_broadcast_members(m);
                ::usleep(200);
            }
            t.late = static_cast<uint32_t>(s.pg.members<theia_interop_Seq>().size());
            break;
        case 4: {
            connect(s);
            theia_interop_Ask q{}; q.what = 40;
            auto r = rt::call<theia_interop_Told>(s.go, q, 0, 1000);
            if (r.tag == rt::CallTag::Reply) t = r.reply;
            break;
        }
        case 5: ::sleep(2); break;
        case 6: ::_exit(3);
        }
        return t;
    }

private:
    void seq(uint32_t n, PeerState& s) {
        ++s.count;
        if (n < s.next) ++s.late; else s.next = n + 1;
    }
    void connect(PeerState& s) { if (!s.connected) s.connected = s.go.connect(); }
    template <typename M> bool to_go(const M& m, PeerState& s) {
        connect(s);
        return s.go.template cast_<M>(m);
    }
};

int main(int argc, char** argv) {
    sigset_t stop; sigemptyset(&stop); sigaddset(&stop, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stop, nullptr);
    rt::set_node_tipc_arg(argc, argv);
    uint32_t type, inst;
    rt::resolve_node_tipc("cxx_peer", 0xD0020001u, 0, type, inst);

    rt::TipcMux mux;
    rt::set_process_mux(&mux);
    Peer peer;
    peer.start();
    auto* b = mux.bind_node(peer, type, inst);
    if (!b) return 1;
    mux.register_cast<theia_interop_All>(b, peer);
    mux.register_cast<theia_interop_Seq>(b, peer);
    mux.register_cast<theia_interop_Seq2>(b, peer);
    mux.register_call<theia_interop_Big, theia_interop_Big>(b, peer);
    mux.register_call<theia_interop_Ask, theia_interop_Told>(b, peer);
    mux.start();
    peer.state().pg.attach("cxx_peer", b);
    peer.state().pg.join<theia_interop_All>();
    rt::HeartbeatPublisher beat("cxx_peer");
    if (beat.open()) beat.start(1000);

    int sig = 0;
    sigwait(&stop, &sig);
    beat.stop();
    peer.stop();
    mux.stop();
    return 0;
}
