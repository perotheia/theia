// A process with one address, as a generated main has it: serves, or ends because it is taken.
#include "GenServer.hh"
#include "TipcMux.hh"
#include <signal.h>
#include <sys/prctl.h>
struct St {};
struct N : theia::runtime::GenServer<N, St> { static constexpr const char* kNodeName = "n"; };
int main() {
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);     // the shell that started it is what the supervisor stops
    N n;
    theia::runtime::TipcMux mux;
    mux.bind_node(n, 0xE0020030u, 0);
    if (mux.address_taken()) return theia::runtime::kExitAddressTaken;
    n.start();
    mux.start();
    ::pause();
}
