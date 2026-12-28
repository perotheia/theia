// A node that joins a group twice is one member: the second join gives back its place (the client asked again because
// an answer came late, or because it took this supervisor for another one). The same node of another process is another.
#include "stack.h"

#include <fstream>

namespace {

supervisor::ExecReply join(Stack& st, const std::string& node, pid_t pid) {
    ExecCommand c;
    c.op = Op::PgJoin;
    c.name = node;
    c.pid = pid;
    c.group_name = "g";
    return st.sup->call(c);
}

}  // namespace

int main() {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);
    const char* t = std::getenv("TEST_TMPDIR");
    std::string dir = std::string(t ? t : "/tmp") + "/pg_join.XXXXXX";
    if (!::mkdtemp(&dir[0])) return 2;
    const std::string path = dir + "/executor.json";
    std::ofstream(path) << group("root", "", group("services_sup", "", worker("steady", "exec sleep 1000")));
    {
        Stack st(path);
        const auto a = join(st, "a", 100), again = join(st, "a", 100), b = join(st, "b", 100),
                   other = join(st, "a", 200);
        check(a.pg_instance > 0 && again.pg_instance == a.pg_instance,
              "a second join of one node is its first place: " + std::to_string(a.pg_instance) + " " +
                  std::to_string(again.pg_instance));
        check(b.pg_instance == a.pg_instance + 1,
              "the next node takes the next place, none was taken twice: " + std::to_string(b.pg_instance));
        check(other.pg_instance == b.pg_instance + 1, "the same name in another process is another member");
        ExecCommand c;
        c.op = Op::PgLeave;
        c.group_name = "g";
        c.group_type = a.pg_group_type;
        c.pg_instance = a.pg_instance;
        st.sup->call(c);
        check(join(st, "a", 100).pg_instance == a.pg_instance, "after its leave it joins anew, at the freed place");
    }
    return failures ? 1 : 0;
}
