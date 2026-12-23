// The supervisor process must END, non-zero, when its engine escalates (restart
// intensity exceeded), so the init system restarts it; and end with 0 on SIGTERM.
//
// Runs the real supervisor binary (argv[1]) on two small manifests. In its own
// user + network namespace when the host allows it, so its TIPC addresses cannot
// meet those of a stack running on this machine.
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::string worker(const std::string& name, const std::string& argv) {
    return R"({"name":")" + name + R"(","type":"worker","restart":"permanent",)"
           R"("shutdown":1000,"start_cmd":)" + argv + "}";
}

pid_t start(const std::string& bin, const std::string& dir, const std::string& child) {
    // Two branches: the crash is in app_sup, the bystander in services_sup.
    std::ofstream(dir + "/executor.json")
        << R"({"name":"root","machine":"m","strategy":"one_for_all","max_restarts":3,"max_seconds":5,"children":[)"
        << R"({"name":"services_sup","strategy":"one_for_one","max_restarts":3,"max_seconds":5,"children":[)"
        << worker("steady", R"(["/bin/sleep","1000"])") << "]},"
        << R"({"name":"app_sup","strategy":"one_for_one","max_restarts":3,"max_seconds":5,"children":[)"
        << child << "]}]}";
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setenv("THEIA_SUPERVISOR_MANIFEST", (dir + "/executor.json").c_str(), 1);
        ::setenv("THEIA_INSTALL_DIR", dir.c_str(), 1);
        ::setenv("THEIA_ROOT_DIR", dir.c_str(), 1);
        ::execl(bin.c_str(), bin.c_str(), static_cast<char*>(nullptr));
        ::_exit(126);
    }
    return pid;
}

// The exit status within `seconds`, or -1 if still running (then killed).
int wait_exit(pid_t pid, int seconds) {
    int st = 0;
    for (int i = 0; i < seconds * 10; ++i) {
        if (::waitpid(pid, &st, WNOHANG) == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        ::usleep(100 * 1000);
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &st, 0);
    return -1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s <supervisor> <address_node>\n", argv[0]); return 2; }
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) std::perror("note: no private namespace");
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/escalation.XXXXXX";
    if (!::mkdtemp(&dir[0])) { std::perror("mkdtemp"); return 2; }

    // 4 exits inside 5 s exceed 3-in-5s.
    int rc = wait_exit(start(argv[1], dir, worker("crasher", R"(["/bin/sh","-c","sleep 0.2; exit 1"])")), 15);
    check(rc == 1, "escalation: the supervisor process exits 1 (got " + std::to_string(rc) + ", -1 = still running)");

    // The same with exits so fast that the restarted child is dead before the
    // supervisor has finished reaping the one before it.
    rc = wait_exit(start(argv[1], dir, worker("missing", R"(["/nonexistent"])")), 15);
    check(rc == 1, "escalation: also when the program cannot be executed (got " + std::to_string(rc) + ")");

    // One crash stays inside the budget: the supervisor restarts the child and
    // keeps running; SIGTERM is an ordinary stop and exits 0.
    const std::string once = "[ -e " + dir + "/crashed ] && exec sleep 1000; touch " + dir + "/crashed; exit 1";
    pid_t pid = start(argv[1], dir, worker("once", R"(["/bin/sh","-c",")" + once + "\"]"));
    int st = 0;
    ::sleep(3);
    struct stat sb{};
    check(::stat((dir + "/crashed").c_str(), &sb) == 0, "within budget: the child did crash once");
    check(::waitpid(pid, &st, WNOHANG) == 0, "within budget: the supervisor keeps running");
    ::kill(pid, SIGTERM);
    rc = wait_exit(pid, 15);
    check(rc == 0, "SIGTERM: the supervisor exits 0 (got " + std::to_string(rc) + ")");

    // Two children with one address: the second is left alone, not restarted until the whole
    // stack stops; the first and the others keep running.
    const std::string node = ::realpath(argv[2], nullptr);            // it starts in another directory
    const std::string log = dir + "/started", codes = dir + "/codes";
    auto twin = [&](const char* name) {
        return worker(name, std::string(R"(["/bin/sh","-c","echo x >> )") + log + "; " + node +
                            "; r=$?; echo $r >> " + codes + "; exit $r\"]");
    };
    pid = start(argv[1], dir, twin("one") + "," + twin("two"));
    ::sleep(6);
    std::ifstream in(log);
    int starts = 0;
    for (std::string l; std::getline(in, l);) ++starts;
    check(::waitpid(pid, &st, WNOHANG) == 0, "address taken: the supervisor keeps running");
    std::ifstream ended(codes);
    std::string seen;
    for (std::string l; std::getline(ended, l);) seen += l + " ";
    check(seen == "78 ", "address taken: one of them ended, with 78 (exit codes: " + seen + ")");
    check(starts == 2, "address taken: each child was started once (started " + std::to_string(starts) + " times)");
    ::kill(pid, SIGTERM);
    rc = wait_exit(pid, 15);
    check(rc == 0, "address taken: SIGTERM still ends it with 0 (got " + std::to_string(rc) + ")");
    return failures ? 1 : 0;
}
