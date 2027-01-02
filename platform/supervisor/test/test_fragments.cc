// The files of the tree: what a file may declare, each refusal with its sentence, the order of
// the start, and what a reload does to the groups and to their neighbours.
#include "stack.h"

#include <pwd.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <vector>

using supervisor::FragmentRow;

namespace {

std::string dir, tree, order, me;

void put(const std::string& path, const std::string& text, int mode = 0644) {
    ::unlink(path.c_str());
    std::ofstream(path) << text;
    ::chmod(path.c_str(), mode);
}
void lay(const std::string& name, const std::string& text) { put(tree + "/" + name + ".json", text); }
void lift(const std::string& name) { ::unlink((tree + "/" + name + ".json").c_str()); }

std::string worker_of(const std::string& name, const std::string& cmd, const std::string& more = "") {
    return R"({"name":")" + name + R"(","type":"worker","restart":"permanent","shutdown":1000,)" + more +
           R"("start_cmd":[)" + cmd + "]}";
}
const std::string kSleep = R"("/bin/sleep","1000")";
std::string sleeper(const std::string& name) { return worker_of(name, kSleep); }
std::string file(const std::string& name, const std::string& children, const std::string& more = "",
                 const std::string& version = "1") {
    return R"({"name":")" + name + R"(","strategy":"one_for_one","max_restarts":3,"max_seconds":5,"version":")" +
           version + R"(",)" + more + R"("children":[)" + children + "]}";
}
std::string node(const std::string& name, const std::string& type, const std::string& inst) {
    return R"("nodes":[{"name":")" + name + R"(","reporting":true,"tipc_type":")" + type +
           R"(","tipc_instance":")" + inst + R"("}],)";
}

std::string why(const std::string& name, const std::string& text, supervisor::TreeFolder f = {},
                const std::string& base_file = "executor.json") {
    lay(name, text);
    if (f.path.empty()) f = {tree, {0, ::geteuid()}, "", false};
    const auto base = supervisor::load_manifest(dir + "/" + base_file);
    std::string w = "(not read)";
    for (const auto& x : supervisor::read_fragments(f, *base)) if (x.group == name) w = x.why;
    lift(name);
    return w;
}
void refused(const std::string& name, const std::string& text, const std::string& word,
             const std::string& base_file = "executor.json") {
    const std::string w = why(name, text, {}, base_file);
    check(w.find(word) != std::string::npos, "refused: " + w);
}

struct Told { uint32_t status; std::string message; std::map<std::string, FragmentRow> rows; };
Told ask(Stack& st, Op op) {
    ExecCommand c;
    c.op = op;
    auto r = st.sup->call(c);
    Told t{r.status, r.message, {}};
    for (auto& f : r.fragments) t.rows[f.file] = f;
    return t;
}
bool is(const Told& t, const std::string& name, FragmentRow::Result r) {
    auto it = t.rows.find(name + ".json");
    return it != t.rows.end() && it->second.result == r;
}
std::vector<std::string> names(Stack& st) {
    ExecCommand c;
    c.op = Op::GetTree;
    std::vector<std::string> out;
    for (auto& r : st.sup->call(c).tree) out.push_back(r.name + "<" + r.parent_name);
    std::sort(out.begin(), out.end());
    return out;
}

void refusals() {
    const std::string p = "plug";
    check(why(p, file(p, sleeper("w1"))).empty(), "a group of one worker is taken");
    refused(p, "{", "not JSON");
    refused(p, "[]", "not a group");
    refused(p, R"({"name":"plug","children":[)" + sleeper("w1") + "]}", "no 'version'");
    refused(p, file("other", sleeper("w1")), "the group is called 'other'");
    refused(p, file(p, ""), "no children");
    refused(p, file(p, file("inner", sleeper("w1"))), "a group in the group");
    refused(p, file(p, sleeper("w1"), R"("on_limit":"escalate",)"), "on_limit");
    refused("services_sup", file("services_sup", sleeper("w1")), "the name 'services_sup' is taken");
    refused(p, file(p, sleeper("steady")), "the name 'steady' is taken");
    refused(p, file(p, sleeper("w1") + "," + sleeper("w1")), "the name 'w1' is taken");
    refused("x_sup", file("x_sup", sleeper("x")), "cannot be told apart");
    refused("steady_sup", file("steady_sup", sleeper("w1")), "cannot be told apart");
    refused(p, file(p, sleeper("services")), "cannot be told apart");
    refused(p, file(p, sleeper("a b")), "is not a name");
    refused(p, file(p, worker_of("w1", kSleep, node("n1", "0x80011111", "0"))), "the address 0x80011111:0");
    refused(p, file(p, worker_of("w1", kSleep, node("base_node", "0x80012222", "0"))), "the node name 'base_node'");
    refused(p, file(p, worker_of("w1", kSleep, node("n1", "zzz", "0"))), "is not an address");
    check(why(p, file(p, worker_of("w1", kSleep, node("n1", "0x80011111", "1")))).empty(), "another instance is another address");
    refused(p, file(p, worker_of("w1", R"("bin/w")")), "is not an absolute path");
    refused(p, file(p, worker_of("w1", R"("/nowhere/w")")), "No such file");
    refused(p, file(p, worker_of("w1", R"("/bin")")), "is not a program");
    refused(p, file(p, R"({"name":"w1","type":"worker","shutdown":"infinity","start_cmd":["/bin/sleep"]})"), "longer than 30 s");
    put(dir + "/open", "#!/bin/sh\n", 0777);
    refused(p, file(p, worker_of("w1", "\"" + dir + "/open\"")), "can be written by group or others");
    ::mkdir((dir + "/od").c_str(), 0700);
    ::chmod((dir + "/od").c_str(), 0777);
    put(dir + "/od/w", "#!/bin/sh\n", 0755);
    refused(p, file(p, worker_of("w1", "\"" + dir + "/od/w\"")), "can be written by group or others");
    ::symlink((dir + "/od/w").c_str(), (dir + "/link").c_str());
    refused(p, file(p, worker_of("w1", "\"" + dir + "/link\"")), "can be written by group or others");

    // The rule of the default folder: nobody but root.
    if (::geteuid() != 0) {
        const std::string w = why(p, file(p, sleeper("w1")), {tree, {0}, "", true});
        check(w.find("belongs to user") != std::string::npos, "at the default path: " + w);
    }
    lay(p, file(p, sleeper("w1")));
    ::chmod((tree + "/" + p + ".json").c_str(), 0664);
    const auto base = supervisor::load_manifest(dir + "/executor.json");
    const supervisor::TreeFolder f{tree, {0, ::geteuid()}, "", false};
    auto one = [&] { return supervisor::read_fragments(f, *base).at(0).why; };
    check(one().find("the file can be written") != std::string::npos, "refused: " + one());
    ::chmod((tree + "/" + p + ".json").c_str(), 0644);
    ::chmod(tree.c_str(), 0777);
    check(one().find("the folder: ") == 0, "refused: " + one());
    ::chmod(tree.c_str(), 0755);
    lift(p);
    put(dir + "/plug.json", file(p, sleeper("w1")));
    ::symlink((dir + "/plug.json").c_str(), (tree + "/plug.json").c_str());
    check(one().find("a link") == 0, "refused: " + one());
    lift(p);

    // Two files: the earlier name wins, and one bad file refuses nobody else.
    lay("a", file("a", sleeper("same")));
    lay("b", file("b", sleeper("same")));
    lay("c", "{");
    lay("d", file("d", sleeper("w4")));
    const auto all = supervisor::read_fragments(f, *base);
    check(all.size() == 4 && all[0].taken() && !all[1].taken() && !all[2].taken() && all[3].taken(),
          "the second to claim a name is refused, a broken file is refused alone");
    for (auto n : {"a", "b", "c", "d"}) lift(n);
    check(supervisor::read_fragments({"/nowhere/tree.d", {0}, "", true}, *base).empty(), "no folder: no files");

    // An image that is being checked lies under a folder of its own.
    ::mkdir((dir + "/img").c_str(), 0755);
    for (auto d : {"/img/usr", "/img/usr/lib", "/img/t"}) ::mkdir((dir + d).c_str(), 0755);
    put(dir + "/img/usr/lib/w", "#!/bin/sh\n", 0755);
    put(dir + "/img/t/plug.json", file(p, worker_of("w1", R"("/usr/lib/w")")));
    const auto img = supervisor::read_fragments({"/t", {0, ::geteuid()}, dir + "/img", false}, *base);
    check(img.size() == 1 && img[0].taken(), "the program is looked for in the image: " + (img.empty() ? "" : img[0].why));
}

// A second folder, what is installed: read after the first, by the same rules.
void installed() {
    const std::string more = dir + "/installed.d";
    ::mkdir(more.c_str(), 0755);
    ::chmod(more.c_str(), 0755);
    const auto base = supervisor::load_manifest(dir + "/executor.json");
    const supervisor::TreeFolder f{tree, {0, ::geteuid()}, "", false, {more}};
    lay("radio", file("radio", sleeper("w_radio")));
    put(more + "/radio.json", file("radio", sleeper("w_other")));
    // An installed group runs as its own user: one called like it (the test's own user, here).
    put(more + "/" + me + ".json", file(me, worker_of("w_phone", kSleep, R"("user":")" + me + R"(",)")));
    put(more + "/bare.json", file("bare", sleeper("w_bare")));
    put(more + "/other.json", file("other", worker_of("w_other2", kSleep, R"("user":")" + me + R"(",)")));
    auto all = supervisor::read_fragments(f, *base);
    std::map<std::string, std::string> said;
    for (const auto& x : all) said[x.file] = x.why;
    check(all.size() == 5 && all[0].file == "radio.json" && all[0].taken(), "the image's file first, by its name");
    check(said.count(more + "/" + me + ".json") && said[more + "/" + me + ".json"].empty(), "an installed file of its own user is taken, by its path");
    check(said[more + "/radio.json"].find("the name 'radio' is taken") != std::string::npos,
          "an installed group of the image's name is refused: " + said[more + "/radio.json"]);
    check(said[more + "/bare.json"].find("names no user: an installed group runs as its own") != std::string::npos,
          "an installed child without a user is refused: " + said[more + "/bare.json"]);
    check(said[more + "/other.json"].find("is not its group's own") != std::string::npos,
          "an installed child of another's user is refused: " + said[more + "/other.json"]);
    // Even a user of child_users: an installed group has its own alone.
    const auto listed = supervisor::load_manifest(dir + "/users.json");
    for (const auto& x : supervisor::read_fragments(f, *listed))
        if (x.file == more + "/other.json")
            check(x.why.find("is not its group's own ('other'") != std::string::npos,
                  "an installed child of a user of child_users is refused: " + x.why);
    ::unlink((more + "/bare.json").c_str());
    ::unlink((more + "/other.json").c_str());
    ::chmod(more.c_str(), 0777);
    all = supervisor::read_fragments(f, *base);
    check(all.size() == 3 && all[0].taken() && all[1].why.find("the folder: ") == 0,
          "an installed folder others may write refuses its files alone");
    ::chmod(more.c_str(), 0755);
    {
        Stack st(dir + "/plain.json", f);
        check(st.until([&] { return st.runs("w_phone") && st.runs("w_radio"); }), "an installed group starts");
        ::unlink((more + "/" + me + ".json").c_str());
        auto t = ask(st, Op::Reload);
        check(t.status == 0 && t.rows.count(more + "/" + me + ".json") &&
              t.rows[more + "/" + me + ".json"].result == FragmentRow::kRemoved && st.row("w_phone").pid <= 0,
              "an installed file taken away: its group is stopped");
        check(st.runs("w_radio"), "the image's group stays");
    }
    lift("radio");
    ::unlink((more + "/radio.json").c_str());
    ::setenv("THEIA_TREE_DIR", tree.c_str(), 1);
    const auto env = supervisor::tree_folder();
    check(env.path == tree && env.more.empty(), "THEIA_TREE_DIR of one folder");
    ::setenv("THEIA_TREE_DIR", ("/a:" + more + ":").c_str(), 1);
    const auto two = supervisor::tree_folder();
    check(two.path == "/a" && two.more == std::vector<std::string>{more}, "THEIA_TREE_DIR of two folders");
    ::unsetenv("THEIA_TREE_DIR");
    const auto def = supervisor::tree_folder();
    check(def.is_default && def.path == "/usr/lib/theia/tree.d" &&
          def.more == std::vector<std::string>{"/var/lib/theia/tree.d"}, "the board's folders: the image's, then the installed");
}

// A child's own user: only one the base tree allows, never root; and what the child gets.
void users() {
    const std::string p = "plug";
    check(why(p, file(p, worker_of("w1", kSleep, R"("user":")" + me + R"(",)")), {}, "users.json").empty(), "a user of child_users is taken");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":"other9",)")), "nor among the base tree's child_users", "users.json");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":"nosuchuser9",)")), "there is no user 'nosuchuser9'", "users.json");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":"root",)")), "nor among the base tree's child_users", "users.json");
    refused(p, file(p, sleeper("w1"), R"("child_users":["x"],)"), "child_users is the root's", "users.json");
    refused(p, file(p, worker_of("w1", kSleep, R"("rtprio_limit":100,)")), "rtprio_limit is 0 to 99", "users.json");
    refused(p, file(p, worker_of("w1", kSleep, R"("supervisor_death":"hup",)")), "supervisor_death is 'kill' or 'term'", "users.json");
    refused(p, file(p, sleeper("w1")), "names no user, and the base tree's child_users say who may run", "users.json");
    check(why(me, file(me, worker_of("w1", kSleep, R"("user":")" + me + R"(",)"))).empty(),
          "a group's own user, called like it, is taken without child_users");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":")" + me + R"(",)")), "is not its group's own nor among the base tree's child_users");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":"plug.x9",)")), "there is no user 'plug.x9'");
    refused(p, file(p, worker_of("w1", kSleep, R"("user":"plugxy",)")), "is not its group's own");

    const std::string seen = dir + "/seen";
    lay("own", file("own", worker_of("w_own",
        R"("/bin/sh","-c","echo $HOME:$USER:$LOGNAME > )" + seen + R"(; exec sleep 1000")",
        R"("user":")" + me + R"(","rtprio_limit":0,)")));
    struct rlimit hard;
    ::getrlimit(RLIMIT_RTPRIO, &hard);
    const bool over = hard.rlim_max < 99;   // a limit over the supervisor's: the child does not start
    if (over) lay("high", file("high", worker_of("w_high", kSleep, R"("user":")" + me + R"(","rtprio_limit":99,)")));
    {
        Stack st(dir + "/users-plain.json", tree);
        check(st.until([&] { return st.runs("w_own"); }), "a child of its own user runs");
        const int pid = st.row("w_own").pid;
        std::ifstream status("/proc/" + std::to_string(pid) + "/status");
        const std::string text((std::istreambuf_iterator<char>(status)), std::istreambuf_iterator<char>());
        check(text.find("NoNewPrivs:\t1") != std::string::npos, "it has no_new_privs");
        std::ifstream limits("/proc/" + std::to_string(pid) + "/limits");
        std::string line, rt;
        while (std::getline(limits, line)) if (line.find("Max realtime priority") == 0) rt = line;
        check(rt.find(" 0 ") != std::string::npos, "its rtprio_limit: " + rt);
        st.until([&] { std::ifstream f(seen); std::string l; return std::getline(f, l) && !l.empty(); });
        std::ifstream f(seen);
        std::string l;
        std::getline(f, l);
        struct passwd* pw = ::getpwnam(me.c_str());
        check(pw && l == std::string(pw->pw_dir) + ":" + me + ":" + me, "HOME, USER, LOGNAME are the user's: " + l);
        if (over) {
            check(st.until([&] { return st.given_up("w_high"); }),
                  "an rtprio_limit over the supervisor's: the child does not start, and its group gives up");
            check(st.runs("w_own"), "and nobody else goes with it");
        }
    }
    lift("own");
    lift("high");
}

std::string read_all(const std::string& path) {
    std::ifstream f(path);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
std::string limit_of(int pid, const std::string& what) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/limits");
    for (std::string line; std::getline(f, line);) if (line.find(what) == 0) return line;
    return "";
}

// What a unit said and a file of the tree now says: env files, the arguments from them, umask, core, the
// address families, a path to wait for, and a group started again after it gave up.
void sandbox() {
    const std::string p = "plug";
    refused(p, file(p, worker_of("w1", kSleep, R"("env_files":["etc/x.env"],)")), "env file 'etc/x.env' is not an absolute path");
    refused(p, file(p, worker_of("w1", kSleep, R"("needs_path":"dev/x",)")), "needs_path 'dev/x' is not an absolute path");
    refused(p, file(p, worker_of("w1", kSleep, R"("umask":"9",)")), "umask is octal");
    refused(p, file(p, worker_of("w1", kSleep, R"("address_families":["ipx"],)")), "'ipx' is not an address family");

    const std::string env = dir + "/board.env", open_env = dir + "/open.env", out = dir + "/sandbox";
    put(env, "# the board's\nA=one\nB=\"two words\"\n\n");
    put(open_env, "A=x\n", 0666);
    const auto shell = [&](const std::string& n, const std::string& script, const std::string& more) {
        return worker_of(n, R"("/bin/sh","-c",")" + script + R"(","x","${B}","$B")", more);
    };
    lay("sb", file("sb",
        shell("w_env", "echo $A:$B:$# > " + out + ".env; env > " + out + ".dump; exec sleep 1000",
              R"("env_files":["-/nowhere/x.env",")" + env + R"("],"umask":"0077","core":false,)") + "," +
        worker_of("w_mask", R"("/bin/sh","-c","umask > )" + out + R"(.mask; exec sleep 1000")", R"("umask":"0027",)") + "," +
        worker_of("w_shell", R"("/bin/sh","-c","r=kept; echo $r ${r} \"$1\" > )" + out + R"(.shell; exec sleep 1000","x","$NOBODY")") + "," +
        worker_of("w_missing", kSleep, R"("env_files":["/nowhere/x.env"],)") + "," +
        worker_of("w_open", kSleep, R"("env_files":[")" + open_env + R"("],)") + "," +
        worker_of("w_net", R"("/usr/bin/python3","-c","import socket\nr=[]\nfor f in (socket.AF_UNIX, socket.AF_INET):\n  try: socket.socket(f).close(); r.append('ok')\n  except OSError as e: r.append(str(e.errno))\nopen(')" + out + R"x(.net','w').write(' '.join(r))\nimport time; time.sleep(1000)")x", R"("address_families":["unix"],)") + "," +
        worker_of("w_wait", kSleep, R"("needs_path":[")" + dir + R"(/device",")" + dir + R"(/device2"],)")));
    lay("again", file("again", worker_of("w_again", R"("/bin/sh","-c","echo x >> )" + out + R"(.again; exit 1")"),
                      R"("retry_after_s":2,)"));
    ::unlink((dir + "/device").c_str());
    ::unlink((dir + "/device2").c_str());
    {
        Stack st(dir + "/plain.json", tree);
        check(st.until([&] { return st.runs("w_env") && st.runs("w_mask") && st.runs("w_net"); }), "the children of the env files run");
        st.until([&] { return !read_all(out + ".env").empty(); });
        check(read_all(out + ".env") == "one:two words:3\n", "env files over env, ${B} one word, $B two: " + read_all(out + ".env"));
        st.until([&] { return read_all(out + ".dump").find("B=") != std::string::npos; });
        check(read_all(out + ".dump").find("\nA=one\n") != std::string::npos &&
              read_all(out + ".dump").find("\nB=two words\n") != std::string::npos, "the env files are in the child's environment");
        std::istringstream core(limit_of(st.row("w_env").pid, "Max core file size").substr(19));
        std::string soft, hard;
        core >> soft >> hard;
        check(soft == "0" && hard == "0", "core: false is RLIMIT_CORE 0, the hard limit too: " + soft + " " + hard);
        st.until([&] { return !read_all(out + ".shell").empty(); });
        check(read_all(out + ".shell") == "kept kept $NOBODY\n", "a shell's own variables are left to it: " + read_all(out + ".shell"));
        st.until([&] { return !read_all(out + ".mask").empty(); });
        check(read_all(out + ".mask") == "0027\n", "umask: " + read_all(out + ".mask"));
        st.until([&] { return !read_all(out + ".net").empty(); });
        check(read_all(out + ".net") == "ok " + std::to_string(EAFNOSUPPORT), "address_families unix: inet is refused: " + read_all(out + ".net"));
        check(st.row("w_missing").pid <= 0 && st.row("w_open").pid <= 0, "a missing env file, or one others may write: not started");
        check(st.row("w_wait").pid <= 0, "needs_path not there: waiting");
        put(dir + "/device", "");
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        check(st.row("w_wait").pid <= 0, "one of two needs_path there: still waiting");
        put(dir + "/device2", "");
        check(st.until([&] { return st.runs("w_wait"); }), "needs_path all there: started");
        check(st.until([&] { return st.given_up("w_again"); }), "a group that ends again and again gives up");
        const size_t first = read_all(out + ".again").size();
        check(st.until([&] { return read_all(out + ".again").size() > first; }), "and is started again after retry_after_s");
    }
    lift("sb");
    lift("again");
}

void live() {
    const std::string path = dir + "/executor.json";
    const auto mark = [&](const std::string& n) {
        return worker_of(n, R"("/bin/sh","-c","echo )" + n + " >> " + order + R"(; exec sleep 1000")");
    };
    lay("zz", file("zz", mark("wz")));
    lay("aa", file("aa", mark("wa") + "," + worker_of("late", kSleep, R"("run_on_start":false,)")));
    put(path, group("root", "", group("services_sup", "", mark("steady"))));
    std::vector<std::string> at_start;
    {
        Stack st(path, tree);
        check(st.until([&] { return st.runs("steady") && st.runs("wa") && st.runs("wz"); }), "the groups of the files run");
        check(st.row("late").pid <= 0 && st.row("late").name == "late", "run_on_start false: declared, not started");
        const auto l = ask(st, Op::ListFragments);
        check(l.rows.size() == 2 && is(l, "aa", FragmentRow::kTaken) && l.rows.at("aa.json").version == "1", "the list has both files");
        at_start = names(st);
        const int steady = st.row("steady").pid, wa = st.row("wa").pid, wz = st.row("wz").pid;

        auto r = ask(st, Op::Reload);
        check(r.status == 0 && is(r, "aa", FragmentRow::kTaken) && is(r, "zz", FragmentRow::kTaken) &&
              st.row("wa").pid == wa && st.row("wz").pid == wz, "a reload with nothing new touches nobody");

        lay("mm", file("mm", worker_of("wm", R"("/bin/sh","-c","exec sleep 1000")", node("nm", "0x80013333", "0"))));
        r = ask(st, Op::Reload);
        check(is(r, "mm", FragmentRow::kStarted) && st.until([&] { return st.runs("wm"); }), "a new file: its group starts");
        check(st.sup->registry().resolve("nm").ok, "its node is known by name");
        check(st.row("wa").pid == wa && st.row("wz").pid == wz && st.row("steady").pid == steady, "the others keep their processes");

        ExecCommand h;
        h.op = Op::SuspendChild;
        h.name = "wm";
        st.sup->call(h);
        check(st.row("wm").pid <= 0, "wm is held");
        ask(st, Op::Reload);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(st.row("wm").pid <= 0, "a held child of an unchanged file stays held");

        lay("aa", file("aa", mark("wa"), "", "2"));
        r = ask(st, Op::Reload);
        check(is(r, "aa", FragmentRow::kChanged) && r.rows.at("aa.json").version == "2" &&
              st.until([&] { return st.runs("wa"); }) && st.row("wa").pid != wa && ::kill(wa, 0) != 0,
              "a changed file: its group is started anew, the old process is gone");
        check(st.row("late").name.empty(), "a child that the new file does not have is out of the tree");

        lay("zz", "{");
        r = ask(st, Op::Reload);
        check(r.status == 0 && is(r, "zz", FragmentRow::kRefused) && st.row("wz").name.empty() && ::kill(wz, 0) != 0,
              "a file that breaks: its group is stopped, " + r.rows.at("zz.json").why);
        check(is(ask(st, Op::ListFragments), "zz", FragmentRow::kRefused), "the list keeps saying so");

        // A name passes from one file to another in one reload.
        lay("nn", file("nn", mark("wm")));
        lift("mm");
        r = ask(st, Op::Reload);
        check(is(r, "mm", FragmentRow::kRemoved) && is(r, "nn", FragmentRow::kStarted) &&
              st.until([&] { return st.runs("wm"); }) && st.row("wm").parent_name == "nn", "a file goes, another takes its child's name");
        check(!st.sup->registry().resolve("nm").ok, "the node of the old file is not known any more");
        check(st.row("steady").pid == steady, "the base tree was never touched");

        const std::string old = path + ".old";
        ::rename(path.c_str(), old.c_str());
        put(path, group("root", "", group("services_sup", "", mark("other"))));
        lift("nn");
        r = ask(st, Op::Reload);
        check(r.status == 4 && st.runs("wm"), "a changed base refuses the whole reload: " + r.message);
        ::rename(old.c_str(), path.c_str());
        check(ask(st, Op::Reload).status == 0 && st.row("wm").name.empty(), "with the old base it goes on");

        lay("aa", file("aa", mark("wa") + "," + worker_of("late", kSleep, R"("run_on_start":false,)")));
        lay("zz", file("zz", mark("wz")));
        ask(st, Op::Reload);
        check(names(st) == at_start, "by reloads the same tree as by a start");

        // A plugin that dies again and again takes nobody with it.
        lay("bad", file("bad", worker_of("sick", R"("/bin/false")")));
        ask(st, Op::Reload);
        check(st.until([&] { return st.given_up("sick"); }) && st.row("steady").pid == steady, "a sick group stops alone, on_limit not written");
        lay("bad", file("bad", sleeper("sick"), "", "2"));
        ask(st, Op::Reload);
        check(st.until([&] { return st.runs("sick"); }), "its next file starts it with a full budget");
        lift("bad");
    }
    // The base first, then the files by their names.
    put(order, "");
    {
        Stack st(path, tree);
        st.until([&] { return st.runs("wz"); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(names(st) == at_start, "a new supervisor has the same tree");
        ExecCommand c;
        c.op = Op::GetTree;
        const int a = st.row("steady").pid, b = st.row("wa").pid, d = st.row("wz").pid;
        check(a < b && b < d, "started in the order base, aa, zz");
    }
}

}  // namespace

int main() {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_BLOCK, &s, nullptr);
    char t[] = "/tmp/tree.XXXXXX";              // not TEST_TMPDIR: its parents may be open to a group
    if (!::mkdtemp(t)) return 2;
    dir = t;
    tree = dir + "/tree.d";
    order = dir + "/order";
    ::mkdir(tree.c_str(), 0755);
    ::chmod(tree.c_str(), 0755);
    me = ::getpwuid(::geteuid())->pw_name;
    put(dir + "/users.json", group("root", R"("child_users":[")" + me + R"(","nosuchuser9","root"],)", group("services_sup", "",
        worker_of("steady", kSleep, node("base_node", "0x80011111", "0")))));
    put(dir + "/executor.json", group("root", "", group("services_sup", "",
        worker_of("steady", kSleep, node("base_node", "0x80011111", "0")))));
    // A base tree whose child runs as it is: the live parts of installed() and users() run on it.
    put(dir + "/plain.json", group("root", "", group("services_sup", "", sleeper("steady"))));
    put(dir + "/users-plain.json", group("root", R"("child_users":[")" + me + R"("],)", group("services_sup", "", sleeper("steady"))));
    refusals();
    installed();
    users();
    sandbox();
    live();
    return failures ? 1 : 0;
}
