// A service starts a helper (ptp4l, RouDi, mender) and dies; the helper lives on. The
// service's address and its connections must be gone all the same.
#include "GenServer.hh"
#include "TipcMux.hh"
#include "own_net.hh"
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
namespace rt = theia::runtime;
struct St {};
struct N : rt::GenServer<N, St> { static constexpr const char* kNodeName = "n"; };

int main() {
    own_net();
    int up[2], helper_pid[2];
    if (::pipe(up) || ::pipe(helper_pid)) return 1;
    const pid_t service = ::fork();
    if (service == 0) {
        N n; rt::TipcMux mux;
        mux.bind_node(n, 0xE0020001u, 0); mux.start();
        ::write(up[1], "x", 1);
        ::usleep(300000);                                  // the client below connects meanwhile
        const pid_t h = ::fork();
        if (h == 0) { ::execlp("sleep", "sleep", "20", nullptr); ::_exit(127); }
        ::usleep(200000);
        ::write(helper_pid[1], &h, sizeof h);
        ::_exit(0);
    }
    char c; pid_t helper = 0;
    ::read(up[0], &c, 1);
    rt::TipcClient client;
    CHECK(client.connect(0xE0020001u, 0, 1000), "connect");
    ::read(helper_pid[0], &helper, sizeof helper);
    ::waitpid(service, nullptr, 0);
    CHECK(::kill(helper, 0) == 0, "the helper must be alive for this test");
    CHECK(published(0xE0020001u, 0) == 0, "the dead service's address is still published");
    pollfd p{client.fd(), POLLIN, 0};
    CHECK(::poll(&p, 1, 500) == 1, "the client does not see that the service is gone");
    ::kill(helper, SIGKILL);
    return done();
}
