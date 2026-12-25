// theia-state — what State Management says the machine or the vehicle does, for a script on the board.
//
//   theia-state [-i N]              prints it: PARKED, READY, DRIVING, RUNNING ...
//   theia-state [-i N] --is STATE   prints nothing; 0: it is that, 1: it is another
//   -i N                            the State Management of machine N; default: this one
//
// PARKED is said only while its source goes on saying so (State Management forgets it after 3 s): not known is not parked.
// Exit: 2 wrong use; 3 State Management does not answer.
#include "link.h"

#include "lib/sm_codecs.hh"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>

namespace {

struct SmDaemonTag { static constexpr const char* kNodeName = "sm_daemon"; };
constexpr uint32_t kSmDaemon = 0x8001000Du;  // system/services/sm/package.art

const char* const kNames[] = {"OFF", "STARTING", "RUNNING", "DEGRADED", "UPDATE", "SHUTDOWN", "PARKED", "READY", "DRIVING"};
static_assert(std::size(kNames) == _system_services_sm_SmState_ARRAYSIZE, "a state without its name");

int usage() {
    std::fprintf(stderr, "theia-state [-i N] [--is STATE]\n  STATE:");
    for (const char* n : kNames) std::fprintf(stderr, " %s", n);
    std::fprintf(stderr, "\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    int at = 1;
    uint32_t machine = supervisor::this_machine();
    if (at + 1 < argc && std::strcmp(argv[at], "-i") == 0) {
        char* end = nullptr;
        machine = static_cast<uint32_t>(std::strtoul(argv[at + 1], &end, 10));
        if (!*argv[at + 1] || *end) return usage();
        at += 2;
    }
    std::string want;
    if (argc - at == 2 && std::strcmp(argv[at], "--is") == 0) {
        for (const char* n : kNames)
            if (std::strcmp(n, argv[at + 1]) == 0) want = n;
        if (want.empty()) return usage();
    } else if (argc != at) {
        return usage();
    }

    theia::runtime::TipcMux mux;
    theia::runtime::RemoteRef<SmDaemonTag, kSmDaemon, 0u> sm;
    if (sm.connect_instance(machine, 1000)) {
        mux.watch_remote_ref(sm);
        mux.start();
        const auto r = theia::runtime::call<system_services_sm_SmStateMsg>(sm, system_services_sm_SmEmpty{}, 0, 2000);
        mux.stop();
        if (r.tag == theia::runtime::CallTag::Reply) {
            const auto s = static_cast<unsigned>(r.reply.state);
            const char* is = s < std::size(kNames) ? kNames[s] : "?";
            if (!want.empty()) return want == is ? 0 : 1;
            std::puts(is);
            return 0;
        }
    }
    std::fprintf(stderr, "theia-state: State Management does not answer\n");
    return 3;
}
