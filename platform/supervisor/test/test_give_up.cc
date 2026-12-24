// on_limit "stop_group": a group whose children used up their restarts is left stopped, and
// says so; every other group runs on, with the same processes. Started again from outside, a
// child has a full budget. Without the word the supervisor still ends (test_escalation_exit).
//
// The engine itself, in a thread; no node of the supervisor and no TIPC.
#include "runtime.h"

#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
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

std::string worker(const std::string& name, const std::string& sh) {
    return R"({"name":")" + name + R"(","type":"worker","restart":"permanent","shutdown":1000,)"
           R"("start_cmd":["/bin/sh","-c",")" + sh + "\"]}";
}

std::string group(const std::string& name, const std::string& more, const std::string& children) {
    return R"({"name":")" + name + R"(","strategy":"one_for_one","max_restarts":3,"max_seconds":5,)" +
           more + R"("children":[)" + children + "]}";
}

const std::string kStop = R"("on_limit":"stop_group",)";

struct Stack {
    std::unique_ptr<supervisor::Supervisor> sup;
    std::thread loop;
    int rc = -1;

    explicit Stack(const std::string& path) {
        sup = std::make_unique<supervisor::Supervisor>(supervisor::load_manifest(path), "/", "m");
        loop = std::thread([this] { rc = sup->run(); });
    }
    ~Stack() {
        sup->request_shutdown();
        if (loop.joinable()) loop.join();
    }
    supervisor::TreeRow row(const std::string& name) {
        ExecCommand c;
        c.op = Op::GetTree;
        for (auto& r : sup->call(c).tree) if (r.name == name) return r;
        return {};
    }
    uint32_t ask(Op op, const std::string& name) {
        ExecCommand c;
        c.op = op;
        c.name = name;
        return sup->call(c).status;
    }
    bool until(const std::function<bool()>& f) {
        for (int i = 0; i < 100; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(100)))
            if (f()) return true;
        return false;
    }
    bool given_up(const std::string& n) { auto r = row(n); return (r.flags & 4u) && r.state == 0 && r.pid <= 0; }
    bool runs(const std::string& n) { auto r = row(n); return !(r.flags & 4u) && r.state == 2 && r.pid > 0; }
};

bool refused(const std::string& path, const std::string& manifest) {
    std::ofstream(path) << manifest;
    try { supervisor::load_manifest(path); } catch (const std::exception&) { return true; }
    return false;
}

}  // namespace

int main() {
    // The engine reads SIGCHLD from a signalfd: no thread may take it another way.
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);

    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/give_up.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;
    const std::string path = dir + "/executor.json", well = dir + "/well", log = dir + "/log";
    const auto said = [&] {                       // how often the log has it
        std::ifstream in(log);
        const std::string all((std::istreambuf_iterator<char>(in)), {});
        int n = 0;
        for (size_t p = all.find("GIVEN UP"); p != std::string::npos; p = all.find("GIVEN UP", p + 1)) ++n;
        return n;
    };
    if (!std::freopen(log.c_str(), "w", stderr)) return 2;
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    // It dies at each start until the file `well` is there.
    const std::string sick = "[ -e " + well + " ] && exec sleep 1000; sleep 0.05; exit 1";
    std::ofstream(path) << group("root", "",
        group("services_sup", "", worker("steady", "exec sleep 1000")) + "," +
        group("plugins_sup", kStop, worker("sick", sick) + "," + worker("mate", "exec sleep 1000")) + "," +
        group("outer_sup", kStop, worker("calm", "exec sleep 1000") + "," +
              group("inner_sup", "", worker("deep", sick))));
    {
        Stack st(path);
        check(st.until([&] { return st.runs("steady"); }), "a child of another group runs");
        const int steady = st.row("steady").pid;
        check(st.until([&] { return st.given_up("sick") && st.given_up("mate"); }),
              "at the limit the group's children are stopped and marked, the healthy one too");
        check(st.row("plugins_sup").flags == 4u && st.row("plugins_sup").state == 0, "so is the group's row");
        check(st.until([&] { return st.given_up("deep") && st.given_up("calm"); }),
              "a group inside such a group: the outer one takes the loss");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        check(st.runs("steady") && st.row("steady").pid == steady, "the other group's child has its pid");
        check(st.given_up("sick"), "and nothing starts the group again by itself");
        check(said() == 2, "the log says it once for each group (" + std::to_string(said()) + ")");

        check(st.ask(Op::RestartChild, "mate") == 0 && st.runs("mate"), "RestartChild starts one of them");
        check(st.given_up("sick") && st.row("plugins_sup").flags == 0, "the other one stays marked, the group does not");
        std::ofstream(well) << "x";
        check(st.ask(Op::StartChild, "sick") == 0 && st.runs("sick"), "StartChild starts the other, by its name alone");
        check(st.ask(Op::StartChild, "sick") != 0, "a second StartChild is refused as before");

        check(st.ask(Op::StartChild, "stranger") == 7 && st.row("stranger").name.empty(),
              "a name that the manifest does not have is refused as such (7), and not added");
        check(st.ask(Op::StartChild, "plugins_sup") == 4, "a group is not a child to start");

        // A full budget again: one crash is an ordinary restart.
        const int pid = st.row("sick").pid;
        ::kill(pid, SIGKILL);
        check(st.until([&] { return st.runs("sick") && st.row("sick").pid != pid; }), "one crash: restarted as usual");
        ::unlink(well.c_str());
        ::kill(st.row("sick").pid, SIGKILL);
        check(st.until([&] { return st.given_up("sick") && st.given_up("mate"); }), "sick again: given up again");
        check(said() == 3, "and said once more (" + std::to_string(said()) + ")");
        std::ofstream(well) << "x";
        check(st.ask(Op::RestartChild, "plugins_sup") == 0 && st.runs("sick") && st.runs("mate") &&
              st.row("plugins_sup").flags == 0, "RestartChild with the group's name starts all of them");
        check(st.runs("steady") && st.row("steady").pid == steady, "the other group's child still has its pid");
    }

    ::unlink(well.c_str());
    // Without the word: the supervisor ends, with 1.
    std::ofstream(path) << group("root", "", group("plugins_sup", "", worker("sick", sick)));
    {
        Stack st(path);
        st.loop.join();
        check(st.rc == 1, "a group without the word escalates as before");
    }

    check(refused(path, group("root", "", group("g", R"("on_limit":"stop",)", worker("w", "true")))),
          "a word that is not known is refused");
    check(refused(path, group("root", kStop, worker("w", "true"))), "the root cannot have it");
    check(!refused(path, group("root", "", group("g", R"("on_limit":"escalate",)", worker("w", "true")))),
          "the default may be written out");
    return failures ? 1 : 0;
}
