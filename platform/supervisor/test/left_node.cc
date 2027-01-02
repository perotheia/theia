// A child of test_left_behind: `left_node FILE MODE` writes its pid to FILE and waits.
//   main     begins as a generated main does
//   foreign  a program that knows nothing of the runtime
//   gentle   as `main`, and on SIGTERM it takes half a second and writes FILE.bye
//   gentle_foreign  the same, and it knows nothing of the runtime
//   starter  as `main`, and it starts `left_node FILE.own main` in a session of its own
#include "MachineInstance.hh"

#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string file = argv[1], mode = argv[2];
    const bool gentle = mode == "gentle" || mode == "gentle_foreign";
    if (mode != "foreign" && mode != "gentle_foreign") theia::runtime::set_node_tipc_arg(argc, argv);
    sigset_t term;
    ::sigemptyset(&term);
    ::sigaddset(&term, SIGTERM);
    if (gentle) ::sigprocmask(SIG_BLOCK, &term, nullptr);
    if (mode == "starter" && ::fork() == 0) {
        ::setsid();
        ::execl("/proc/self/exe", argv[0], (file + ".own").c_str(), "main", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    FILE* f = std::fopen((file + ".new").c_str(), "w");
    if (!f) return 3;
    std::fprintf(f, "%d\n", static_cast<int>(::getpid()));
    std::fclose(f);
    std::rename((file + ".new").c_str(), file.c_str());
    if (gentle) {
        int got = 0;
        ::sigwait(&term, &got);
        ::usleep(500 * 1000);
        if (FILE* bye = std::fopen((file + ".bye").c_str(), "w")) std::fclose(bye);
        return 0;
    }
    for (;;) ::pause();
}
