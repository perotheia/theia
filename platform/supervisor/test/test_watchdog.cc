// The watchdog on the real supervisor (argv[1]) with real nodes (argv[2], hang_node):
//   - a handler over its handler_limit_ms: the process is replaced, though it does
//     not follow SIGTERM;
//   - a long handler without a limit: one warning, the process stays;
//   - a process that stands still (SIGSTOP), which no SIGTERM ends: replaced.
// In a user + network namespace of its own. Without TIPC there is nothing to test.
#include <sched.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}
int count(const std::string& s, const std::string& what) {
    int n = 0;
    for (size_t i = s.find(what); i != std::string::npos; i = s.find(what, i + 1)) ++n;
    return n;
}
std::string slurp(const std::string& path) {
    std::stringstream b;
    b << std::ifstream(path).rdbuf();
    return b.str();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) std::perror("note: no private namespace");
    const int s = ::socket(AF_TIPC, SOCK_SEQPACKET, 0);
    if (s < 0) { std::puts("skipped: no TIPC"); return 0; }
    ::close(s);
    char node[4096];
    if (!::realpath(argv[2], node)) return 2;
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/watchdog.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;

    std::string children;
    for (std::string mode : {"hang 1000", "slow 0", "stop 0"}) {
        const std::string name = mode.substr(0, 4), limit = mode.substr(5);
        children += (children.empty() ? "" : ",") + std::string(R"({"name":")") + name +
            R"(","type":"worker","restart":"permanent","shutdown":1000,"start_cmd":[")" +
            node + R"(",")" + name + R"(",")" + limit + R"("]})";
    }
    std::ofstream(dir + "/executor.json")
        << R"({"name":"root","machine":"m","strategy":"one_for_one","max_restarts":9,"max_seconds":5,"children":[)"
        << children << "]}";

    const std::string log = dir + "/log";
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int fd = ::open(log.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0600);
        ::dup2(fd, 1);
        ::dup2(fd, 2);
        ::setenv("THEIA_SUPERVISOR_MANIFEST", (dir + "/executor.json").c_str(), 1);
        ::setenv("THEIA_INSTALL_DIR", dir.c_str(), 1);
        ::setenv("THEIA_ROOT_DIR", dir.c_str(), 1);
        ::setenv("THEIA_LOGGER", "stderr", 1);
        ::execl(argv[1], argv[1], static_cast<char*>(nullptr));
        ::_exit(126);
    }
    // slow: 1 s + a handler of 5 s; stop: 1 s + 3 s without a beat + 1 s to SIGKILL.
    std::string out;
    for (int i = 0; i < 120; ++i) {
        ::usleep(100 * 1000);
        out = slurp(log);
        if (count(out, "slow returned") >= 1 && count(out, "stop started") >= 2 &&
            count(out, "hang started") >= 2) break;
    }
    ::kill(pid, SIGTERM);   // it ends its children, with SIGKILL where needed
    ::waitpid(pid, nullptr, 0);

    check(count(out, "hang started") >= 2, "a handler over its limit: the process is replaced");
    check(count(out, "node hang (pid ") >= 1 && count(out, "its limit is 1000") >= 1,
          "the log names the node and its limit");
    check(count(out, "watchdog: hang (pid=") >= 1 && count(out, "did not end on SIGTERM; SIGKILLing") >= 1,
          "a process that does not follow SIGTERM is killed");
    check(count(out, "slow started") == 1 && count(out, "slow returned") == 1,
          "a long handler without a limit is left alone");
    check(count(out, "node slow (pid ") == 1, "and named once (got " +
          std::to_string(count(out, "node slow (pid ")) + ")");
    check(count(out, "stop started") >= 2, "a stopped process is replaced");
    if (failures) std::printf("---- log\n%s\n", out.c_str());
    return failures ? 1 : 0;
}
