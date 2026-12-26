// The supervisor measures its children each second while somebody watches, else every ten, and starts `ss` only when the
// tree is asked for. How soon it sees that a child is dead does not change with that.
#include "runtime.h"

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

using supervisor::ExecCommand;
using Op = supervisor::ExecCommand::Op;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::atomic<int> walks{0}, pid{0};

int lines(const std::string& path) {
    std::ifstream in(path);
    return static_cast<int>(std::count(std::istreambuf_iterator<char>(in), {}, '\n'));
}

// Kills the child and says after how many milliseconds another one runs.
int replaced_after() {
    const int had = pid;
    const auto t = Clock::now();
    ::kill(had, SIGKILL);
    while (pid == had && Clock::now() - t < 15s) std::this_thread::sleep_for(1ms);
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count());
}

}  // namespace

int main() {
    sigset_t s;  // the engine reads SIGCHLD from a signalfd
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);

    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/quiet.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;
    const std::string calls = dir + "/ss.calls";
    std::ofstream(calls).flush();
    std::ofstream(dir + "/ss") << "#!/bin/sh\necho x >> " << calls << "\n";
    ::chmod((dir + "/ss").c_str(), 0755);
    ::setenv("PATH", (dir + ":" + std::getenv("PATH")).c_str(), 1);
    std::ofstream(dir + "/executor.json")
        << R"({"name":"root","strategy":"one_for_one","max_restarts":50,"max_seconds":5,"children":[)"
        << R"({"name":"busy","type":"worker","restart":"permanent","shutdown":1000,)"
        << R"("start_cmd":["/bin/sh","-c","while :; do :; done"]}]})";

    supervisor::Supervisor sup(supervisor::load_manifest(dir + "/executor.json"), "/", "m");
    supervisor::EmitSink sink;
    sink.on_snapshot_begin = [](uint64_t, uint64_t) { ++walks; };
    sink.on_node_state = [](const supervisor::NodeStateData& n) { if (n.name == "busy" && n.pid > 0) pid = n.pid; };
    sup.set_emit_sink(std::move(sink));
    std::thread loop([&] { sup.run(); });
    while (pid == 0) std::this_thread::sleep_for(10ms);
    const auto call = [&](Op op) {
        ExecCommand c;
        c.op = op;
        c.group_name = "system_supervisor_NodeState";
        c.name = "listener";
        return sup.call(c);
    };

    std::this_thread::sleep_for(1500ms);
    walks = 0;
    std::this_thread::sleep_for(8s);
    check(walks <= 1, "nobody watches: " + std::to_string(walks) + " measurements in 8 s");
    check(lines(calls) == 0, "and ss was never started");
    int worst = 0;
    for (int i = 0; i < 5; ++i) worst = std::max(worst, replaced_after());
    check(worst < 500, "nobody watches: a dead child is replaced within " + std::to_string(worst) + " ms");

    std::this_thread::sleep_for(3s);
    auto tree = call(Op::GetTree).tree;
    double cpu = 0;
    size_t threads = 0;
    for (const auto& r : tree) if (r.name == "busy") cpu = r.cpu_pct / 100.0, threads = r.threads_detail.size();
    check(cpu > 20 && cpu < 130 && threads == 1, "the first who asks hears of now: " + std::to_string(cpu) + " %");
    check(lines(calls) == 1, "ss was started once for it");
    call(Op::GetTree);
    check(lines(calls) == 1, "and not again for a second page");
    walks = 0;
    for (int i = 0; i < 4; ++i) std::this_thread::sleep_for(1s), call(Op::GetTree);
    check(walks >= 3, "while somebody asks: " + std::to_string(walks) + " measurements in 4 s");
    worst = 0;
    for (int i = 0; i < 5; ++i) worst = std::max(worst, replaced_after());
    check(worst < 500, "and a dead child is replaced within " + std::to_string(worst) + " ms");

    std::this_thread::sleep_for(6s);  // the asking is over
    const int before = lines(calls);
    ExecCommand join;
    join.op = Op::PgJoin;
    join.group_name = "system_supervisor_NodeState";
    join.name = "listener";
    join.pg_join = true;
    join.pid = ::getpid();
    sup.call(join);
    walks = 0;
    std::this_thread::sleep_for(4200ms);
    check(walks >= 3, "while a member listens: " + std::to_string(walks) + " measurements in 4 s");
    check(lines(calls) == before, "without ss, of which it is not told");

    sup.request_shutdown();
    loop.join();
    return failures ? 1 : 0;
}
