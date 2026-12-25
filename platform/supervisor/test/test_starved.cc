// A machine that has no time for its programs, on the real supervisor (argv[1]) with four
// real nodes (argv[2], hang_node calm) that are stopped and go on (SIGSTOP, SIGCONT):
//   starved   all four are silent for 7 s: nobody is ended; then one alone is: it is replaced
//   dead      all four are silent for good: replaced, after 20 s
//   stalls    the supervisor itself stands still for 5 s and the programs 4.5 s longer, two times:
//             nobody is ended; then one is killed: it is replaced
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
#include <vector>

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
    if (argc < 4) return 2;
    const bool dead = std::string(argv[3]) == "dead";
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) std::perror("note: no private namespace");
    const int s = ::socket(AF_TIPC, SOCK_SEQPACKET, 0);
    if (s < 0) { std::puts("skipped: no TIPC"); return 0; }
    ::close(s);
    char node[4096];
    if (!::realpath(argv[2], node)) return 2;
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/starved.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;

    std::string children;
    for (std::string name : {"calm1", "calm2", "calm3", "calm4"})
        children += (children.empty() ? "" : ",") + std::string(R"({"name":")") + name +
            R"(","type":"worker","restart":"permanent","shutdown":1000,"start_cmd":[")" +
            node + R"(",")" + name + R"(","0"]})";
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
    std::string out;
    const auto until = [&](const std::string& what, int n, int seconds) {
        for (int i = 0; i < seconds * 10; ++i) {
            out = slurp(log);
            if (count(out, what) >= n) return true;
            ::usleep(100 * 1000);
        }
        return false;
    };
    check(until(" started pid=", 4, 10), "four programs run");
    ::sleep(3);     // each has been heard
    std::vector<pid_t> pids;
    for (size_t i = out.find(" started pid="); i != std::string::npos; i = out.find(" started pid=", i + 1))
        pids.push_back(std::atoi(out.c_str() + i + 13));
    if (std::string(argv[3]) == "stalls") {
        for (int round = 0; round < 2; ++round) {
            for (const pid_t p : pids) ::kill(p, SIGSTOP);
            ::kill(pid, SIGSTOP);
            ::sleep(5);
            ::kill(pid, SIGCONT);
            ::usleep(4500 * 1000);
            for (const pid_t p : pids) ::kill(p, SIGCONT);
            ::usleep(1500 * 1000);
        }
        ::sleep(4);
        out = slurp(log);
        check(count(out, "engine loop stalled") >= 2, "the supervisor stood still, two times");
        check(count(out, " started pid=") == 4 && count(out, "missed heartbeats") == 0, "nobody is ended for it");
        ::kill(pids[1], SIGKILL);
        check(until(" started pid=", 5, 3), "one that is dead is replaced at once");
        ::kill(pid, SIGTERM);
        ::waitpid(pid, nullptr, 0);
        if (failures) std::printf("---- log\n%s\n", slurp(log).c_str());
        return failures ? 1 : 0;
    }
    for (const pid_t p : pids) ::kill(p, SIGSTOP);
    ::sleep(7);
    out = slurp(log);
    check(count(out, "missed heartbeats") == 0, "all silent for 7 s: none is ended");
    check(count(out, "the machine is short of time") == 1, "and that is said once");
    if (dead) {
        check(until(" started pid=", 8, 30), "all silent for good: replaced");
    } else {
        for (const pid_t p : pids) ::kill(p, SIGCONT);
        ::sleep(5);
        out = slurp(log);
        check(count(out, " started pid=") == 4 && count(out, "missed heartbeats") == 0, "they go on, the same ones");
        ::kill(pids[2], SIGSTOP);
        check(until(" started pid=", 5, 8), "one alone is silent: replaced within 8 s");
        check(count(out, "missed heartbeats") == 1, "and nobody else");
    }
    ::kill(pid, SIGTERM);
    ::waitpid(pid, nullptr, 0);
    if (failures) std::printf("---- log\n%s\n", slurp(log).c_str());
    return failures ? 1 : 0;
}
