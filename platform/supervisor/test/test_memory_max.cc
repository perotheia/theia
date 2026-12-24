// memory_max_bytes: a child over its limit of real memory is ended and its group's policy applies; memory
// that is only reserved does not count; nobody else is touched.
//
// It needs a control group that it may divide. Without one it checks what is then promised (the child runs,
// the log says that it has no limit), says so, and passes: Bazel's sandbox is such a place. The whole:
//   systemd-run --user --scope -p Delegate=yes bazel-bin/platform/supervisor/test/test_memory_max --whole
#include "runtime.h"

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>

using supervisor::ExecCommand;
using Op = supervisor::ExecCommand::Op;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::string self;

// A child that reserves `reserve` MiB and uses `use` of them.
std::string child(const std::string& name, int limit, int reserve, int use) {
    return R"({"name":")" + name + R"(","type":"worker","restart":"permanent","shutdown":1000,)" +
           (limit ? R"("memory_max_bytes":)" + std::to_string(limit * 1024L * 1024L) + "," : "") +
           R"("start_cmd":[")" + self + R"(","child",")" + std::to_string(reserve) + R"(",")" + std::to_string(use) + "\"]}";
}

int be_child(size_t reserve, size_t use) {
    void* p = ::mmap(nullptr, reserve << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return 3;
    ::usleep(200'000);
    std::memset(p, 1, use << 20);
    for (;;) ::pause();
}

struct Stack {
    supervisor::Supervisor sup;
    std::thread loop;
    explicit Stack(const std::string& path)
        : sup(supervisor::load_manifest(path), "/", "m"), loop([this] { sup.run(); }) {}
    ~Stack() {
        sup.request_shutdown();
        loop.join();
    }
    supervisor::TreeRow row(const std::string& name) {
        ExecCommand c;
        c.op = Op::GetTree;
        for (auto& r : sup.call(c).tree) if (r.name == name) return r;
        return {};
    }
    bool until(const std::function<bool()>& f) {
        for (int i = 0; i < 150; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(100)))
            if (f()) return true;
        return false;
    }
};

std::string text(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), {}};
}
int count(const std::string& all, const std::string& what) {
    int n = 0;
    for (size_t p = all.find(what); p != std::string::npos; p = all.find(what, p + 1)) ++n;
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 4 && !std::strcmp(argv[1], "child")) return be_child(std::stoul(argv[2]), std::stoul(argv[3]));
    const bool whole = argc == 2 && !std::strcmp(argv[1], "--whole");
    char exe[4096] = {};
    if (::readlink("/proc/self/exe", exe, sizeof exe - 1) < 0) return 2;
    self = exe;

    sigset_t s;     // the engine reads SIGCHLD from a signalfd
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);

    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/memory_max.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;
    const std::string path = dir + "/executor.json", log = dir + "/log";
    if (!std::freopen(log.c_str(), "w", stderr)) return 2;
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    const auto group = [](const std::string& name, const std::string& more, const std::string& children) {
        return R"({"name":")" + name + R"(","strategy":"one_for_one","max_restarts":3,"max_seconds":30,)" + more +
               R"("children":[)" + children + "]}";
    };
    // `free` and `thrifty` start before and after the first limited child: both ways into the divided group.
    std::ofstream(path) << group("root", "",
        group("services_sup", "", child("free", 0, 256, 96)) + "," +
        group("plugins_sup", R"("on_limit":"stop_group",)", child("greedy", 32, 256, 96)) + "," +
        group("others_sup", "", child("thrifty", 32, 1024, 4) + "," + child("roomy", 160, 256, 96)));
    {
        Stack st(path);
        const auto runs = [&](const char* n) { return st.row(n).pid > 0; };
        check(st.until([&] { return runs("free") && runs("thrifty") && runs("roomy"); }), "the others run");
        const int free = st.row("free").pid, thrifty = st.row("thrifty").pid, roomy = st.row("roomy").pid;
        const std::string without = "runs WITHOUT its memory_max_bytes: ";
        if (text(log).find(without) != std::string::npos) {
            check(runs("greedy") && count(text(log), without) == 3, "each limited child runs, and the log says without a limit");
            const std::string all = text(log);
            const size_t at = all.find(without);
            std::printf("%s - NO LIMIT WAS TRIED here: %s\n", whole ? "FAIL" : "note",
                        all.substr(at, all.find('\n', at) - at).c_str());
            failures += whole;
        } else {
            check(st.until([&] { return (st.row("plugins_sup").flags & 4u) != 0; }),
                  "over its limit at each start: its group is given up");
            const std::string all = text(log);
            check(count(all, "child greedy was ended by the kernel: OVER ITS MEMORY LIMIT of 33554432 bytes") == 4,
                  "each time the log says why");
            check(count(all, "OVER ITS MEMORY LIMIT") == 4, "and of no other child");
            check(st.row("greedy").last_exit_code == -SIGKILL, "it was killed");
            check((st.row("greedy").flags & 8u) != 0, "and its row says over its memory limit");
            check(((st.row("free").flags | st.row("roomy").flags) & 8u) == 0, "no other row does");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        check(st.row("free").pid == free && st.row("roomy").pid == roomy, "same memory with no limit or a wider one: untouched");
        check(st.row("thrifty").pid == thrifty, "1 GiB reserved, 4 MiB used, limit 32 MiB: untouched");

        if (thrifty > 0 && ::kill(thrifty, SIGKILL) == 0) {     // a SIGKILL that is not the limit's
            check(st.until([&] { return runs("thrifty") && st.row("thrifty").pid != thrifty; }), "killed by hand: started again");
            check(text(log).find("child thrifty was ended by the kernel") == std::string::npos, "and not called over its limit");
            check((st.row("thrifty").flags & 8u) == 0, "nor in its row");
        }
    }
    std::printf("%s\n", failures ? "FAILED" : "PASS");
    if (failures) std::printf("%s", text(log).c_str());
    return failures ? 1 : 0;
}
