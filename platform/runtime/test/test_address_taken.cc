// One owner for an address: a second process is refused, the first does not notice; of several
// that start at once exactly one stays; a watcher of the name table sees a second publication.
#include "GenServer.hh"
#include "TipcMux.hh"
#include "TipcTopology.hh"
#include "test_codecs.hh"
#include "own_net.hh"
#include <signal.h>
#include <sys/wait.h>
namespace rt = theia::runtime;
using Get = platform_runtime_test_Get;
using GetReply = platform_runtime_test_GetReply;
constexpr uint32_t T = 0xE0020010u;
struct St {};
struct N : rt::GenServer<N, St> {
    static constexpr const char* kNodeName = "n";
    GetReply handle_call(const Get&, St&) { GetReply r{}; r.value = ::getpid(); return r; }
};
static int raw(uint32_t inst) {                        // one that does not look (Go, Python, an old Theia)
    const int fd = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_tipc a{}; a.family = AF_TIPC; a.addrtype = TIPC_ADDR_NAME; a.scope = TIPC_NODE_SCOPE;
    a.addr.name.name = {T, inst};
    ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a); ::listen(fd, 4);
    return fd;
}

int main() {
    own_net();
    {   // a second process, while the first serves
        N n; rt::TipcMux mux;
        auto* b = mux.bind_node(n, T, 1);
        CHECK(b, "the first is bound");
        mux.register_call<Get, GetReply>(b, n); n.start(); mux.start(); rt::set_process_mux(&mux);
        const pid_t second = ::fork();
        if (second == 0) {
            N m; rt::TipcMux mm; int r = 0;
            for (int i = 0; i < 5; ++i) r += mm.bind_node(m, T, 1) != nullptr;
            ::_exit(r ? 1 : mm.address_taken() ? rt::kExitAddressTaken : 2);
        }
        int ok = 0;
        for (int i = 0; i < 1000; ++i) {
            rt::RemoteRef<N, T, 1> r;
            if (!r.connect(500)) continue;
            auto a = rt::call<GetReply>(r, Get{}, 0, 500);
            ok += a.tag == rt::CallTag::Reply && a.reply.value == ::getpid();
        }
        int st = 0; ::waitpid(second, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == rt::kExitAddressTaken, "the second ended with %x", st);
        CHECK(ok == 1000, "the first answered %d of 1000", ok);
        CHECK(!mux.address_taken(), "the first thinks it was refused");
        mux.stop(); n.stop();
    }
    int two = 0, none = 0;
    for (int round = 0; round < 60; ++round) {          // eight at once
        int go[2], res[2]; if (::pipe(go) || ::pipe(res)) return 1;
        pid_t p[8];
        for (pid_t& x : p) if ((x = ::fork()) == 0) {
            char c; ::close(go[1]); ::read(go[0], &c, 1);
            N n; rt::TipcMux mux;
            const char got = mux.bind_node(n, T, 2) ? 1 : 0;
            ::write(res[1], &got, 1);
            ::usleep(400000); ::_exit(0);               // hold it until all have tried
        }
        ::close(go[0]); ::close(go[1]);                 // the start signal
        int owners = 0; char got;
        for (int i = 0; i < 8; ++i) { ::read(res[0], &got, 1); owners += got; }
        two += owners > 1; none += owners == 0;
        CHECK(published(T, 2) == owners, "published %d, owners %d", published(T, 2), owners);
        for (pid_t x : p) { ::kill(x, SIGKILL); ::waitpid(x, nullptr, 0); }
        ::close(res[0]); ::close(res[1]);
    }
    CHECK(two == 0, "%d of 60 rounds with more than one owner", two);
    CHECK(none == 0, "%d of 60 rounds without an owner", none);
    {   // the watcher
        rt::TipcTopology t; std::mutex mu; std::string seen;
        t.subscribe(T, 3, 3);
        t.start([&](const rt::TopologyEvent& e) {
            std::lock_guard<std::mutex> lk(mu); seen += (e.present ? "+" : "-") + std::to_string(e.publications) + " ";
        });
        const int a = raw(3); ::usleep(50000);
        const int b = raw(3); ::usleep(50000);
        CHECK(rt::publications(T, 3).size() == 2, "publications() counts both");
        ::close(a); ::usleep(50000);
        CHECK(t.instances_of(T).size() == 1, "one of two went, the address is still there");
        ::close(b); ::usleep(50000);
        CHECK(t.instances_of(T).empty(), "both went");
        std::lock_guard<std::mutex> lk(mu);
        CHECK(seen == "+1 +2 +1 -0 ", "the watcher saw '%s'", seen.c_str());
    }
    return done();
}
