// as-user-try [NAME]: as root, whether a health check can look at a process of its release, and nothing more. NAME is the user
// both run as (default: nobody). Exit 77: not root, or no CAP_SYS_NICE to hand on: nothing was tried.
#include "as_user.h"

#include <linux/capability.h>
#include <pwd.h>
#include <signal.h>
#include <sys/wait.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

// As the supervisor starts a child that has no user of its own: CAP_SYS_NICE inheritable and ambient, over execve.
bool as_a_child(const passwd& p) { return become(p.pw_name, p.pw_uid, p.pw_gid); }
bool plainly(const passwd& p) { return ::initgroups(p.pw_name, p.pw_gid) == 0 && ::setgid(p.pw_gid) == 0 && ::setuid(p.pw_uid) == 0; }

// The exit code of `sh -c script`, run as `turn` makes it.
int as(bool (*turn)(const passwd&), const passwd& p, const std::string& script) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        if (!turn(p)) ::_exit(126);
        ::execl("/bin/sh", "sh", "-c", script.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    int st = 0;
    ::waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
}

}  // namespace

int main(int argc, char** argv) {
    const passwd* found = ::getpwnam(argc > 1 ? argv[1] : "nobody");
    if (::geteuid() != 0 || !found || found->pw_uid == 0) { std::puts("not tried: needs root, and a user that is not"); return 77; }
    const passwd p = *found;
    if (as(as_a_child, p, "grep -q '^CapAmb:.*0000800000$' /proc/self/status") != 0) { std::puts("not tried: no CAP_SYS_NICE here"); return 77; }

    const pid_t of_the_release = ::fork();
    if (of_the_release == 0) {
        if (!as_a_child(p)) ::_exit(126);
        ::execlp("sleep", "sleep", "60", static_cast<char*>(nullptr));
        ::_exit(127);
    }
    ::usleep(300000);
    const std::string proc = "/proc/" + std::to_string(of_the_release);
    int bad = 0;
    const auto check = [&](bool ok, const char* what) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); bad += !ok; };
    check(as(plainly, p, "readlink " + proc + "/exe") != 0, "control: without the capability its own process is hidden");
    check(as(as_a_child, p, "readlink " + proc + "/exe && readlink " + proc + "/fd/0") == 0, "with it, exe and fd are seen");
    check(as(as_a_child, p, "readlink /proc/1/exe") != 0, "root's process stays hidden");
    check(as(as_a_child, p, "test \"$(id -u)\" = " + std::to_string(p.pw_uid)) == 0, "it is that user");
    check(as(as_a_child, p, "for c in CapInh CapPrm CapEff CapAmb; do grep -q \"^$c:.*[[:space:]]0000000000800000$\" /proc/self/status || exit 1; done") == 0,
          "it holds CAP_SYS_NICE and nothing else");
    check(as(as_a_child, p, "cat /etc/shadow > /dev/null 2>&1") != 0, "and reads nothing of root's");
    ::kill(of_the_release, SIGKILL);
    ::waitpid(of_the_release, nullptr, 0);
    return bad ? 1 : 0;
}
