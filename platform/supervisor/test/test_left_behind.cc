// A supervisor that is killed (SIGKILL: it stops nobody) leaves no child behind, or the next one
// starts a second copy beside it. Also not a child whose program has rights of its own (file
// capabilities, set-uid, set-gid): the kernel forgets the parent-death signal in its exec. The test
// takes set-gid, for which it needs no root, only a second group of its user. What a child puts into
// a session of its own is meant to outlive the supervisor, and stays. A child with "supervisor_death":
// "term" gets SIGTERM instead and ends in its own way.
#include "stack.h"

#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fstream>
#include <map>

namespace {

bool copy(const std::string& from, const std::string& to) {
    std::ofstream(to, std::ios::binary) << std::ifstream(from, std::ios::binary).rdbuf();
    return ::chmod(to.c_str(), 0755) == 0;
}

// The program runs with another group than who starts it.
bool set_gid(const std::string& file) {
    gid_t all[256];
    const int n = ::getgroups(256, all);
    for (int i = 0; i < n; ++i) {
        struct stat st{};
        if (all[i] != ::getegid() && ::chown(file.c_str(), static_cast<uid_t>(-1), all[i]) == 0 &&
            ::chmod(file.c_str(), 02755) == 0 && ::stat(file.c_str(), &st) == 0 && (st.st_mode & S_ISGID))
            return ::prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 0;
    }
    return false;
}

pid_t pid_in(const std::string& file) {
    pid_t pid = 0;
    for (int i = 0; i < 100 && !(std::ifstream(file) >> pid); ++i) ::usleep(50 * 1000);
    return pid;
}

// Whoever loses its parent becomes this process's child (main), so no pid is used again meanwhile.
bool ended(pid_t pid, int tenths) {
    for (int i = 0; i <= tenths; ++i, ::usleep(100 * 1000))
        if (::waitpid(pid, nullptr, WNOHANG) == pid) return true;
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s <left_node>\n", argv[0]); return 2; }
    ::prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/left.XXXXXX";
    if (!::mkdtemp(&dir[0])) { std::perror("mkdtemp"); return 2; }

    const std::string plain = dir + "/plain", rights = dir + "/rights";
    if (!copy(argv[1], plain) || !copy(argv[1], rights)) { std::perror("copy"); return 2; }
    const bool gid = set_gid(rights);
    if (!gid) std::puts("NOT TRIED: a program with rights of its own (this user has one group only, or may gain none)");

    std::string children;
    const auto add = [&](const std::string& name, const std::string& program, const std::string& mode,
                         const std::string& more = "") {
        children += std::string(children.empty() ? "" : ",") + R"({"name":")" + name +
                    R"(","type":"worker","restart":"permanent","shutdown":1000,)" + more + R"("start_cmd":[")" + program + "\",\"" +
                    dir + "/pid." + name + "\",\"" + mode + "\"]}";
    };
    add("plain", plain, "foreign");
    add("starter", plain, "starter");
    const std::string term = R"("supervisor_death":"term",)";
    add("gentle", plain, "gentle", term);
    add("gentle_foreign", plain, "gentle_foreign", term);
    if (gid) add("gentle_rights", rights, "gentle", term);
    if (gid) { add("rights", rights, "main"); add("foreign", rights, "foreign"); }
    std::ofstream(dir + "/executor.json") << group("root", "", children);

    const pid_t engine = ::fork();
    if (engine == 0) {
        Stack s(dir + "/executor.json");
        for (;;) ::pause();
    }
    std::map<std::string, pid_t> pid;
    for (const std::string n : {"plain", "starter", "starter.own", "gentle", "gentle_foreign", "rights", "foreign", "gentle_rights"}) {
        if (!gid && (n == "rights" || n == "foreign" || n == "gentle_rights")) continue;
        pid[n] = pid_in(dir + "/pid." + n);
        check(pid[n] > 0 && ::kill(pid[n], 0) == 0, n + " runs");
    }
    ::usleep(200 * 1000);
    ::kill(engine, SIGKILL);
    ::waitpid(engine, nullptr, 0);

    check(ended(pid["plain"], 20), "a child ends with the supervisor, whatever its program");
    check(ended(pid["starter"], 20), "so does one that has started another process");
    check(!ended(pid["starter.own"], 5), "what it started in a session of its own stays");
    for (const std::string n : {"gentle", "gentle_foreign", "gentle_rights"})
        if (pid.count(n))
            check(ended(pid[n], 20) && ::access((dir + "/pid." + n + ".bye").c_str(), F_OK) == 0,
                  n + ": supervisor_death \"term\" lets it end in its own way");
    if (gid) {
        check(ended(pid["rights"], 20), "a child with rights of its own ends too");
        check(!ended(pid["foreign"], 5), "control: with such a program, and without the runtime, it lives on");
    }
    for (const char* n : {"starter.own", "foreign"})
        if (pid[n] > 0) { ::kill(pid[n], SIGKILL); ::waitpid(pid[n], nullptr, 0); }
    return failures ? 1 : 0;
}
