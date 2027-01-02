// A service that runs a foreign daemon (`node prebuilt`: ptp4l, phc2sys, iox-roudi) is killed. The
// daemon must go with it: it holds the clock, the port or the lock that the next copy needs.
//   test_daemon_ends <service> <node>...      each node's daemon is a `sleep` here
#include <dirent.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

// The processes of this program file: only our own copies of it.
static std::vector<pid_t> running(const std::string& file) {
    std::vector<pid_t> out;
    DIR* d = ::opendir("/proc");
    while (dirent* e = d ? ::readdir(d) : nullptr) {
        const pid_t pid = std::atoi(e->d_name);
        char exe[PATH_MAX] = {};
        if (pid > 0 && ::readlink(("/proc/" + std::to_string(pid) + "/exe").c_str(), exe, sizeof exe - 1) > 0 && file == exe)
            out.push_back(pid);
    }
    if (d) ::closedir(d);
    return out;
}

static bool until(const std::string& file, size_t n) {
    for (int i = 0; i < 50; ++i, ::usleep(100 * 1000)) {
        while (::waitpid(-1, nullptr, WNOHANG) > 0) {}
        if (running(file).size() == n) return true;
    }
    return false;
}

int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s <service> <node>...\n", argv[0]); return 2; }
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) std::puts("note: no network namespace of my own");
    ::prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/daemon.XXXXXX";
    if (!::mkdtemp(&dir[0])) { std::perror("mkdtemp"); return 2; }
    char real[PATH_MAX];
    dir = ::realpath(dir.c_str(), real) ? real : dir;

    const std::string daemon = dir + "/daemon", service = ::realpath(argv[1], nullptr);
    std::ofstream(daemon, std::ios::binary) << std::ifstream("/bin/sleep", std::ios::binary).rdbuf();
    ::chmod(daemon.c_str(), 0755);
    std::ofstream cfg(dir + "/config.json");
    cfg << "{\"nodes\":{";
    for (int i = 2; i < argc; ++i)
        cfg << (i > 2 ? "," : "") << '"' << argv[i] << R"(":{"path":")" << daemon << R"(","args":"1000"})";
    cfg << "}}";
    cfg.close();

    const size_t n = static_cast<size_t>(argc - 2);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::setenv("THEIA_CONFIG", (dir + "/config.json").c_str(), 1);
        ::execl(service.c_str(), service.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    const bool up = until(daemon, n);
    std::printf("%s - %zu daemons run (%zu)\n", up ? "ok  " : "FAIL", n, running(daemon).size());
    ::kill(pid, SIGKILL);
    const bool gone = until(daemon, 0);
    std::printf("%s - none outlives the service\n", gone ? "ok  " : "FAIL");
    for (const pid_t p : running(daemon)) ::kill(p, SIGKILL);
    ::kill(pid, SIGKILL);
    return up && gone ? 0 : 1;
}
