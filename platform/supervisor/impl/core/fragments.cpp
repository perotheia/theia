#include "fragments.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace supervisor {

namespace {

constexpr size_t kMaxFile        = 256 * 1024;
constexpr int    kMaxShutdownMs  = 30000;   // the supervisor waits this long, doing nothing else

[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error(why); }

std::string cause() { return std::strerror(errno); }

void judge(const struct stat& st, const std::string& what, const std::set<uid_t>& owners) {
    if (!owners.count(st.st_uid)) refuse(what + " belongs to user " + std::to_string(st.st_uid));
    // In a folder with the sticky bit nobody moves another's file away.
    const bool sticky = S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX);
    if ((st.st_mode & 022) && !sticky) refuse(what + " can be written by group or others");
}

// `path` and every folder above it: who may write one of these may put another file there.
void judge_path(const std::string& path, const std::set<uid_t>& owners, const std::string& root) {
    char real[PATH_MAX];
    if (!::realpath(path.c_str(), real)) refuse(path + ": " + cause());
    std::string p = real, top = "/";
    if (!root.empty()) {
        char r[PATH_MAX];
        if (!::realpath(root.c_str(), r)) refuse(root + ": " + cause());
        top = r;
        const std::string in = top == "/" ? top : top + "/";
        if (p != top && p.compare(0, in.size(), in) != 0) refuse(path + " leads out of " + root);
    }
    for (;;) {
        struct stat st;
        if (::stat(p.c_str(), &st) != 0) refuse(p + ": " + cause());
        judge(st, p, owners);
        if (p == top || p == "/") return;
        const size_t cut = p.rfind('/');
        p = cut == 0 ? "/" : p.substr(0, cut);
    }
}

std::string read_file(const std::string& path, const std::set<uid_t>& owners) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) refuse(errno == ELOOP ? "a link, not a file" : "cannot be read: " + cause());
    struct Close { int fd; ~Close() { ::close(fd); } } closer{fd};
    struct stat st;
    if (::fstat(fd, &st) != 0) refuse("cannot be read: " + cause());
    if (!S_ISREG(st.st_mode)) refuse("not a file");
    judge(st, "the file", owners);
    std::string text;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) refuse("cannot be read: " + cause());
        if (n == 0) return text;
        text.append(buf, static_cast<size_t>(n));
        if (text.size() > kMaxFile) refuse("larger than 256 KB");
    }
}

bool good_name(const std::string& n) {
    return !n.empty() && n.size() < 64 &&
           std::all_of(n.begin(), n.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-'; });
}

using Address = std::pair<unsigned long, unsigned long>;

struct Taken {
    std::set<std::string> names, nodes;
    std::set<Address>     addresses;
};

bool address_of(const NodeInfo& n, Address& a) {
    if (n.tipc_type.empty()) return false;
    a.first  = std::stoul(n.tipc_type, nullptr, 0);
    a.second = n.tipc_instance.empty() ? 0 : std::stoul(n.tipc_instance, nullptr, 0);
    return true;
}

void collect(const Node& n, Taken& t) {
    if (n.is_supervisor()) {
        t.names.insert(n.sup.name);
        for (const auto& c : n.sup.children) collect(*c, t);
        return;
    }
    t.names.insert(n.worker.name);
    for (const auto& i : n.worker.nodes) {
        t.nodes.insert(i.name);
        Address a;
        try { if (address_of(i, a)) t.addresses.insert(a); } catch (const std::exception&) {}
    }
}

void judge_name(const std::string& n, const std::set<std::string>& taken) {
    if (!good_name(n)) refuse("'" + n + "' is not a name (letters, digits, _ and -, at most 63)");
    if (taken.count(n)) refuse("the name '" + n + "' is taken");
    // RestartChild X_sup means the child X when there is one (runtime.cpp, do_restart_child).
    const std::string suf = "_sup";
    if (taken.count(n + suf)) refuse("child '" + n + "' and group '" + n + suf + "' cannot be told apart");
    if (n.size() > suf.size() && n.compare(n.size() - suf.size(), suf.size(), suf) == 0 &&
        taken.count(n.substr(0, n.size() - suf.size())))
        refuse("'" + n + "' and '" + n.substr(0, n.size() - suf.size()) + "' cannot be told apart");
}

void judge_program(const WorkerNode& w, const TreeFolder& f) {
    if (w.start_cmd.empty()) refuse("child '" + w.name + "' has no start_cmd");
    const std::string& p = w.start_cmd[0];
    if (p.empty() || p[0] != '/') refuse("child '" + w.name + "': '" + p + "' is not an absolute path");
    const std::string at = f.root + p;
    char real[PATH_MAX];
    if (!::realpath(at.c_str(), real)) refuse("child '" + w.name + "': " + p + ": " + cause());
    struct stat st;
    if (::stat(real, &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111))
        refuse("child '" + w.name + "': " + p + " is not a program");
    const std::string opt = f.root + "/opt/theia/";
    if (at.compare(0, opt.size(), opt) == 0 || std::string(real).compare(0, opt.size(), opt) == 0)
        refuse("child '" + w.name + "': " + p + " lies under /opt/theia, which its own user may write");
    try {
        judge_path(at, f.owners, f.root);
    } catch (const std::exception& e) {
        refuse("child '" + w.name + "': " + e.what());
    }
}

// The group's own users: NAME, and NAME.SOMETHING. A group's name has no '.', so no group can claim another's.
bool own_user(const std::string& user, const std::string& group) {
    if (user == group) return true;
    return user.size() > group.size() + 1 && user.compare(0, group.size() + 1, group + ".") == 0 &&
           good_name(user.substr(group.size() + 1));
}

void judge_user(const WorkerNode& w, const TreeFolder& f, const Node& base, const std::string& group, bool installed) {
    const auto& allowed = base.sup.child_users;
    // An image that names users runs every file's child as one of them: as the supervisor's own user it could write
    // what the supervisor owns (its install, its control groups) and pass for another child. What is installed always.
    if (w.user.empty() && installed)
        refuse("child '" + w.name + "' names no user: an installed group runs as its own ('" + group + "', or '" + group + ".NAME')");
    if (w.user.empty() && !allowed.empty())
        refuse("child '" + w.name + "' names no user, and the base tree's child_users say who may run");
    if (w.user.empty()) return;
    if (installed && !own_user(w.user, group))
        refuse("child '" + w.name + "': user '" + w.user + "' is not its group's own ('" + group + "', or '" + group + ".NAME')");
    if (w.user == "root" || (!own_user(w.user, group) && std::find(allowed.begin(), allowed.end(), w.user) == allowed.end()))
        refuse("child '" + w.name + "': user '" + w.user + "' is not its group's own nor among the base tree's child_users");
    if (!f.root.empty()) return;   // an image being checked: its users are not this machine's
    struct passwd pw, *found = nullptr;
    char buf[4096];
    if (::getpwnam_r(w.user.c_str(), &pw, buf, sizeof buf, &found) != 0 || !found)
        refuse("child '" + w.name + "': there is no user '" + w.user + "'");
    if (found->pw_uid == 0 || found->pw_gid == 0) refuse("child '" + w.name + "': user '" + w.user + "' is root's");
}

void judge_group(const Node& group, const std::string& name, const TreeFolder& f, const Node& base, bool installed, Taken& all) {
    const SupervisorNode& g = group.sup;
    if (g.name != name) refuse("the group is called '" + g.name + "', the file '" + name + "'");
    if (g.on_limit != OnLimit::StopGroup) refuse("on_limit can only be 'stop_group'");
    if (g.children.empty()) refuse("no children");
    Taken t = all;
    judge_name(g.name, t.names);
    t.names.insert(g.name);
    for (const auto& c : g.children) {
        if (c->is_supervisor()) refuse("a group in the group ('" + c->sup.name + "')");
        const WorkerNode& w = c->worker;
        judge_name(w.name, t.names);
        t.names.insert(w.name);
        if (w.shutdown.kind == Shutdown::kInfinity || w.shutdown.timeout_ms < 0 ||
            w.shutdown.timeout_ms > kMaxShutdownMs)
            refuse("child '" + w.name + "': shutdown is longer than 30 s, and the supervisor would wait");
        for (const auto& n : w.nodes) {
            if (!t.nodes.insert(n.name).second) refuse("the node name '" + n.name + "' is taken");
            Address a;
            bool has = false;
            try { has = address_of(n, a); } catch (const std::exception&) {
                refuse("node '" + n.name + "': '" + n.tipc_type + ":" + n.tipc_instance + "' is not an address");
            }
            if (has && !t.addresses.insert(a).second)
                refuse("the address " + n.tipc_type + ":" + std::to_string(a.second) + " of node '" + n.name + "' is taken");
        }
        judge_program(w, f);
        judge_user(w, f, base, g.name, installed);
        for (const auto& e : w.env_files)
            if (e.empty() || e[e[0] == '-' ? 1 : 0] != '/') refuse("child '" + w.name + "': env file '" + e + "' is not an absolute path");
        for (const auto& n : w.needs_path)
            if (n.empty() || n[0] != '/') refuse("child '" + w.name + "': needs_path '" + n + "' is not an absolute path");
    }
    all = std::move(t);
}

}  // namespace

TreeFolder tree_folder() {
    TreeFolder f;
    const char* d = std::getenv("THEIA_TREE_DIR");
    f.is_default = !(d && *d);
    if (f.is_default) {
        f.path = kTreeDir;
        f.more = {kInstalledTreeDir};
        return f;
    }
    f.owners.insert(::geteuid());
    std::string all = d;
    for (size_t at = 0; at <= all.size();) {
        const size_t end = std::min(all.find(':', at), all.size());
        if (end > at) (f.path.empty() ? f.path : f.more.emplace_back()) = all.substr(at, end - at);
        at = end + 1;
    }
    return f;
}

std::vector<Fragment> read_fragments(const TreeFolder& folder, const Node& base) {
    std::vector<Fragment> out;
    std::vector<std::string> folders{folder.path};
    folders.insert(folders.end(), folder.more.begin(), folder.more.end());
    std::vector<std::string> bad;   // per fragment: what is wrong with its folder
    std::vector<bool> installed;    // per fragment: of a folder after the first
    for (size_t k = 0; k < folders.size(); ++k) {
        const std::string dir = folder.root + folders[k];
        DIR* d = ::opendir(dir.c_str());
        if (!d) {
            if (errno == ENOENT) continue;
            throw std::runtime_error(dir + ": " + cause());
        }
        std::vector<Fragment> here;
        while (const dirent* e = ::readdir(d)) {
            const std::string n = e->d_name;
            if (n.size() <= 5 || n[0] == '.' || n.compare(n.size() - 5, 5, ".json") != 0) continue;
            Fragment f;
            f.file  = k == 0 ? n : folders[k] + "/" + n;
            f.path  = dir + "/" + n;
            f.group = n.substr(0, n.size() - 5);
            here.push_back(std::move(f));
        }
        ::closedir(d);
        std::sort(here.begin(), here.end(), [](const Fragment& a, const Fragment& b) { return a.file < b.file; });
        std::string folder_bad;
        try { judge_path(dir, folder.owners, folder.root); } catch (const std::exception& e) { folder_bad = e.what(); }
        for (auto& f : here) {
            out.push_back(std::move(f));
            bad.push_back(folder_bad);
            installed.push_back(k > 0);
        }
    }

    Taken all;
    collect(base, all);
    for (size_t i = 0; i < out.size(); ++i) {
        Fragment& f = out[i];
        try {
            if (!bad[i].empty()) refuse("the folder: " + bad[i]);
            f.text = read_file(f.path, folder.owners);
            auto g = load_group(f.text, &f.version);
            judge_group(*g, f.group, folder, base, installed[i], all);
            f.tree = std::move(g);
        } catch (const std::exception& e) {
            f.why = e.what();
        }
    }
    return out;
}

}  // namespace supervisor
