// theia-update — what a Mender update does on a board, in one program (the modules of
// /usr/share/mender/modules/v3 are a few lines of sh that call it with their own name):
//
//   theia-update theia-swp|theia-release STATE TREE
//
//   ArtifactInstall   read, judge, lay the release beside the running one, switch, restart, CHECK
//   ArtifactCommit    only writes down that it stays: whoever waits for a word before it has a checked release
//   ArtifactRollback  back to the former release, and the same check on that one
//   Cleanup           old releases go
//
//   theia-update first runtime-VERSION
//
//   a new board, or a new runtime on it (colony): the runtime itself becomes the current release. The same
//   runtime once more changes nothing: a package that runs on it stays
//
//   theia-update hold             before the commit of a package that says "together": 0 go, 21 ask me again, 1 back
//   theia-update report           the record to the vehicle's shared store, if what lies there is not the newest
//   theia-update record [BOARD]   what lies there
//
// It is the only writer of `current` and `previous`. Every step is in the record BEFORE it is done
// (/var/lib/theia/update/record.json), so that the way back knows after a power cut what had been done: a
// refused update has changed nothing, and its way back changes nothing either.
//
// Exit: 0 good; 1 refused, failed, or the way back failed: the last line on stderr says which.
#include "archive.h"
#include "as_user.h"
#include "core/spec.h"
#include "link.h"
#include "store.h"

#include <nlohmann/json.hpp>

#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using nlohmann::json;
using Clock = std::chrono::steady_clock;
using std::string;

struct Failure : std::runtime_error { using std::runtime_error::runtime_error; };
// Nothing has been changed on the board when this one is thrown.
struct Refused : Failure { using Failure::Failure; };

string env(const char* name, const string& dflt) {
    const char* v = std::getenv(name);
    return v && *v ? v : dflt;
}
void say(const string& s) { std::printf("theia-update: %s\n", s.c_str()); }
void warn(const string& s) { std::fprintf(stderr, "theia-update: %s\n", s.c_str()); }

string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}
string stripped(string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); }), s.end());
    return s;
}
void sync_folder(const fs::path& p) {
    const int fd = ::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
}
// Whole or not at all, also over a power cut.
void write_file(const fs::path& p, const string& content) {
    const fs::path tmp = p.string() + ".new";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool ok = fd >= 0 && ::write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size());
    ok = ok && ::fsync(fd) == 0;
    if (fd >= 0) ::close(fd);
    if (!ok || ::rename(tmp.c_str(), p.c_str()) != 0)
        throw Failure("cannot write " + p.string() + ": " + std::strerror(errno));
    sync_folder(p.parent_path());
}
string link_of(const fs::path& p) {
    std::error_code e;
    const fs::path t = fs::read_symlink(p, e);
    return e ? "" : t.string();
}
void aim(const fs::path& link, const string& target) {
    const fs::path tmp = link.string() + ".new";
    ::unlink(tmp.c_str());
    if (::symlink(target.c_str(), tmp.c_str()) != 0 || ::rename(tmp.c_str(), link.c_str()) != 0)
        throw Failure("cannot aim " + link.string() + " at " + target + ": " + std::strerror(errno));
    sync_folder(link.parent_path());
}
fs::path real(const fs::path& p) {
    std::error_code e;
    const fs::path r = fs::canonical(p, e);
    return e ? fs::path() : r;
}

// A program with its arguments, no shell. Its output is ours, or goes into *out. 127: it is not there.
int run(const std::vector<string>& argv, string* out = nullptr, const std::function<void()>& prepare = {},
        int timeout_s = 0, bool* timed_out = nullptr) {
    std::fflush(nullptr);
    int p[2] = {-1, -1};
    if (out && ::pipe2(p, O_CLOEXEC) != 0) return 127;
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int null = ::open("/dev/null", O_RDONLY);
        ::dup2(null, 0);
        if (out) ::dup2(p[1], 1);
        if (prepare) prepare();
        std::vector<char*> a;
        for (const auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        ::execvp(a[0], a.data());
        ::_exit(127);
    }
    if (out) ::close(p[1]);
    if (pid < 0) { if (out) ::close(p[0]); return 127; }
    const auto end = Clock::now() + std::chrono::seconds(timeout_s);
    if (out) ::fcntl(p[0], F_SETFL, O_NONBLOCK);
    int st = 0;
    for (bool ended = false; !ended;) {
        ended = ::waitpid(pid, &st, WNOHANG) == pid;
        char buf[4096];
        for (ssize_t n; out && (n = ::read(p[0], buf, sizeof buf)) > 0;)
            if (out->size() < (1u << 20)) out->append(buf, static_cast<size_t>(n));
        if (ended) break;
        if (timeout_s > 0 && Clock::now() >= end) {
            if (timed_out) *timed_out = true;
            ::kill(-pid, SIGKILL);          // its own group, where it made one
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &st, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (out) ::close(p[0]);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

// One path component: ^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$
bool good_name(const string& s) {
    if (s.empty() || s.size() > 64) return false;
    const auto alnum = [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    return alnum(s[0]) && std::all_of(s.begin(), s.end(), [&](char c) { return alnum(c) || std::strchr("._+-", c); });
}

struct Timing { int wait_s{60}, stable_s{10}, hook_s{10}; };

class Board {
public:
    Board(string type, fs::path tree)
        : type_(std::move(type)), tree_(std::move(tree)), root_(env("THEIA_ROOT", "/opt/theia")),
          state_(env("THEIA_UPDATE_DIR", "/var/lib/theia/update")), releases_(root_ / "releases"),
          current_(root_ / "current"), previous_(root_ / "previous"), record_(state_ / "record.json") {}

    void install();
    void commit();
    void back();
    void cleanup();
    void first(const string& name);
    bool report(int64_t asked = 0);
    int  hold();
    bool print_record(string of) const;
    bool print_board();
    // The reason of a failed step, for whoever reads the record; the step stays what it was.
    void failed(const string& why) {
        if (rec_.is_null()) return;
        rec_["reason"] = why;
        try { save(); } catch (const std::exception& e) { warn(e.what()); }
    }

private:
    // ---- the record ---------------------------------------------------------------------------
    void load() {
        rec_ = nullptr;
        if (!fs::exists(record_)) return;
        json r = json::parse(read_file(record_), nullptr, false);
        if (!r.is_object()) throw Failure("the record " + record_.string() + " cannot be read: what the last update did is not known");
        rec_ = std::move(r);
    }
    void save() {
        rec_["at"] = static_cast<int64_t>(std::time(nullptr));
        write_file(record_, rec_.dump(1) + "\n");
    }
    void step(const char* s) {
        rec_["step"] = s;
        rec_["boot"] = boot();
        save();
        // For the tests only, and never with the board's own record: the power is cut here.
        if (env("THEIA_UPDATE_CUT_AT", "") == s && state_ != "/var/lib/theia/update") ::raise(SIGKILL);
    }
    string field(const char* k) const { return rec_.is_object() ? rec_.value(k, string()) : string(); }
    static string boot() { return stripped(read_file("/proc/sys/kernel/random/boot_id")); }
    // Why an update that nobody judged goes back.
    string stopped() const {
        const string at = field("step");
        const bool again = !field("boot").empty() && field("boot") != boot();
        if (at == "checked" && !field("campaign").empty())
            return again ? "the board was restarted while it held" : "it held, and Mender gave up or was started anew";
        return again ? "the board was restarted at '" + at + "'" : "stopped at '" + at + "'";
    }
    void finish(const char* result, const string& reason) {
        rec_["result"] = result;
        rec_["reason"] = reason;
        step("done");
    }

    // ---- the shared store: update/<board> --------------------------------------------------------
    // A vehicle has several boards of one machine (zonal): the number tells them apart. Not a number alone: per
    // would take it for the instance of the node to be told.
    // One update, one name: the new release's tree may call the machine otherwise.
    string board() const {
        if (field("step") != "done" && !field("board").empty()) return field("board");
        const string m = machine();
        return m.empty() ? "" : m + "-" + std::to_string(supervisor::this_machine(root_));
    }
    string machine() const {
        const json tree = json::parse(read_file(current_ / "config" / "executor.json"), nullptr, false);
        return tree.is_object() ? tree.value("machine", string()) : string();
    }
    // The campaign that UCM opened: name, try, state (open, go, back, done, broken), boards {board: release}.
    // Null: there is none, or the store does not answer (`answers` says which).
    json campaign(bool& answers) const {
        string text;
        answers = theia::update::store_get(per_at(), "update/campaign", text);
        const json c = json::parse(text, nullptr, false);
        return answers && c.is_object() ? c : json();
    }
    void need_campaign(const json& app);
    // per runs on the first board of a vehicle; a board alone may have any number.
    std::vector<uint32_t> per_at() const {
        const uint32_t own = supervisor::this_machine(root_);
        return root_ == "/opt/theia" && own != 0 ? std::vector<uint32_t>{0u, own} : std::vector<uint32_t>{own};
    }

    // ---- the payload --------------------------------------------------------------------------
    fs::path payload(const string& name) const {
        for (const fs::path& p : {tree_ / "files" / name, tree_ / name})
            if (fs::is_regular_file(p)) return p;
        return {};
    }
    string payload_name() const {
        string n = read_file(payload("version.txt"));
        while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
        return n;
    }
    fs::path archive() const {
        const bool release = type_ == "theia-release";
        std::set<fs::path> found;
        std::error_code e;
        for (const auto& f : fs::directory_iterator(tree_ / "files", e)) {
            const string n = f.path().filename();
            if (n.find(".tar") != string::npos && (!release || n.rfind("release.tar", 0) == 0)) found.insert(f.path());
        }
        if (found.empty()) throw Refused("REFUSED: no archive in the payload");
        if (found.size() > 1) throw Refused("REFUSED: more than one archive in the payload");
        return *found.begin();
    }

    void take_back();
    fs::path base() const;
    void lay(const fs::path& from, const fs::path& to);
    void judge(const fs::path& release);
    string machine_folder(const fs::path& from) const;
    void need_runtime(const string& pin) const;
    void give_to_theia(const fs::path& release) const;

    // ---- the supervisor -----------------------------------------------------------------------
    std::vector<pid_t> supervisors() const;
    void restart();
    std::set<string> resting() const;
    void check(const fs::path& release, const std::set<string>& excused);
    void hook(const fs::path& release, int seconds) const;
    Timing timing(const json& app) const;
    void migrate(const char* verb, const fs::path& release);

    string    type_;
    fs::path  tree_, root_, state_, releases_, current_, previous_, record_;
    json      rec_;
};

// ---- laying and judging ---------------------------------------------------------------------------

std::vector<std::pair<string, string>> processes(const json& app) {
    std::vector<std::pair<string, string>> out;
    if (!app.is_object() || !app.contains("processes")) return out;
    if (!app["processes"].is_array()) throw Refused("REFUSED: app.json: 'processes' is no list");
    for (const auto& p : app["processes"]) {
        const string name = p.is_object() ? p.value("name", string()) : "";
        const string exe = p.is_object() ? p.value("exe", name) : "";
        if (!good_name(name) || !good_name(exe)) throw Refused("REFUSED: app.json: invalid process name '" + name + "' (" + exe + ")");
        out.emplace_back(name, exe);
    }
    return out;
}

json app_of(const fs::path& folder) {
    if (!fs::exists(folder / "app.json")) return nullptr;
    json a = json::parse(read_file(folder / "app.json"), nullptr, false);
    if (!a.is_object()) throw Refused("REFUSED: app.json cannot be read");
    return a;
}

// Which part of a package for several machines is this board's: the machine that the running tree is for.
string Board::machine_folder(const fs::path& from) const {
    std::set<string> have;
    std::error_code e;
    for (const auto& d : fs::directory_iterator(from / "manifest", e))
        if (fs::exists(d.path() / "executor.json")) have.insert(d.path().filename());
    if (have.empty()) throw Refused("REFUSED: the package has no manifest/<machine>/executor.json");
    string mine = env("THEIA_MACHINE", "");
    if (mine.empty()) {
        mine = machine();
    }
    if (have.count(mine)) return mine;
    if (have.size() == 1) return *have.begin();
    if (mine.empty() && have.count("master")) return "master";     // a tree of before the machine was written in it
    throw Refused("REFUSED: the package is for other machines than '" + mine + "'");
}

string output_of(const std::vector<string>& argv) {
    string out;
    return run(argv, &out, [] { const int n = ::open("/dev/null", O_WRONLY); ::dup2(n, 2); }) == 0 ? stripped(out) : "";
}
string installed_runtime() {
    string v = output_of({"dpkg-query", "-W", "-f=${Version}", "theia-runtime"});
    if (v.empty()) v = output_of({"rpm", "-q", "--qf", "%{VERSION}", "theia-runtime"});
    if (v.empty()) {
        std::istringstream s(output_of({"sh", "-c", "opkg status theia-runtime | sed -n 's/^Version: *//p'"}));
        s >> v;
    }
    return v;
}
// "0.3" of "1:0.3.2-trixie-arm64": a patch level more or less is no other runtime.
string major_minor(string v) {
    if (const size_t c = v.find(':'); c != string::npos) v = v.substr(c + 1);
    v = v.substr(0, v.find('-'));
    const size_t a = v.find('.');
    return a == string::npos ? v : v.substr(0, v.find('.', a + 1));
}

void Board::need_runtime(const string& pin) const {
    if (pin.empty()) return;
    const int most = std::atoi(env("THEIA_SWP_RUNTIME_WAIT_S", "0").c_str());
    for (int waited = 0;; waited += 10) {
        const string got = installed_runtime();
        if (!got.empty() && major_minor(got) == major_minor(pin)) {
            say("runtime dependency satisfied (requires '" + pin + "', installed '" + got + "')");
            return;
        }
        const string what = "requires '" + pin + "', installed '" + (got.empty() ? "none" : got) + "'";
        if (waited >= most) throw Refused("REFUSED: the package does not fit the runtime of this board (" + what + "): update the runtime first");
        if (waited == 0) say("runtime not ready (" + what + "): waiting for it, up to " + std::to_string(most) + " s");
        std::this_thread::sleep_for(std::chrono::seconds(10));
    }
}

void copy_into(const fs::path& from, const fs::path& to) {          // cp keeps a service's file capabilities
    if (!fs::is_directory(from)) return;
    if (run({"cp", "-a", from.string() + "/.", to.string() + "/"}) != 0) throw Refused("REFUSED: cannot copy " + from.string());
}
void put_file(const fs::path& from, const fs::path& to) {
    std::error_code e;
    if (!fs::copy_file(from, to, fs::copy_options::overwrite_existing, e)) throw Refused("REFUSED: cannot copy " + from.string() + ": " + e.message());
}

// Whose services a package is laid over: a runtime's, never those that a former package brought along. A
// runtime laid as an update stays the one below the packages that come after it.
fs::path Board::base() const {
    const fs::path now = real(current_);
    if (link_of(current_).rfind("releases/runtime-", 0) == 0) return now;
    const string named = stripped(read_file(now / ".base"));
    if (good_name(named) && fs::is_directory(releases_ / named / "bin")) return releases_ / named;
    return real(root_);
}

// A software package becomes a release: the running one's services, the package's own programs over them, and
// the package's tree. A theia-release is one already.
void Board::lay(const fs::path& from, const fs::path& to) {
    if (type_ == "theia-release") return;
    const fs::path base = this->base();
    if (!fs::is_directory(base / "bin")) throw Refused("REFUSED: " + base.string() + " has no bin/: is there a runtime on this board?");
    const fs::path manifest = from / "manifest" / machine_folder(from);
    for (const char* d : {"bin", "lib", "config"}) fs::create_directories(to / d);
    say("services from " + base.string());
    write_file(to / ".base", base == real(root_) ? "" : base.filename().string() + "\n");
    copy_into(base / "bin", to / "bin");
    copy_into(base / "lib", to / "lib");
    copy_into(from / "bin", to / "bin");
    copy_into(from / "lib", to / "lib");
    for (const auto& d : fs::directory_iterator(from)) {             // what it brings besides (release-swp --asset)
        const string n = d.path().filename();
        if (!d.is_directory() || n == "bin" || n == "lib" || n == "config" || n == "manifest" || n == "migration") continue;
        fs::create_directories(to / n);
        copy_into(d.path(), to / n);
    }
    // The services' settings (sm.json, com.json, …) come along with their programs; what says which tree this is does not.
    static const std::set<string> kTree = {"executor.json", "execution.json", "application.json", "machine.json", "machines.json", "service.json"};
    if (fs::is_directory(base / "config"))
        for (const auto& f : fs::directory_iterator(base / "config"))
            if (f.is_regular_file() && f.path().extension() == ".json" && !kTree.count(f.path().filename())) put_file(f.path(), to / "config" / f.path().filename());
    for (const auto& f : fs::directory_iterator(manifest))
        if (f.path().extension() == ".json") put_file(f.path(), to / "config" / f.path().filename());
    if (fs::exists(from / "manifest" / "machines.json")) put_file(from / "manifest" / "machines.json", to / "config" / "machines.json");
    if (json app = app_of(from); !app.is_null()) {
        // Its processes are those of all machines: what only another machine's tree starts is not missing here.
        std::map<string, std::set<string>> starts;
        for (const auto& d : fs::directory_iterator(from / "manifest")) {
            if (!fs::exists(d.path() / "executor.json")) continue;
            std::function<void(const json&)> names = [&](const json& n) {
                if (!n.is_object()) return;
                if (n.contains("start_cmd")) starts[d.path().filename()].insert(n.value("name", string()));
                if (n.contains("children") && n["children"].is_array()) for (const auto& c : n["children"]) names(c);
            };
            names(json::parse(read_file(d.path() / "executor.json"), nullptr, false));
        }
        const string here = manifest.filename();
        json keep = json::array();
        for (const auto& p : app.value("processes", json::array())) {
            const string n = p.value("name", string());
            const bool elsewhere = std::any_of(starts.begin(), starts.end(), [&](const auto& m) { return m.first != here && m.second.count(n); });
            if (starts[here].count(n) || !elsewhere) keep.push_back(p);
            else say("'" + n + "' runs on another machine of the vehicle, not here");
        }
        if (app.contains("processes")) app["processes"] = keep;
        write_file(to / "app.json", app.dump(1) + "\n");
    }
    if (fs::exists(from / "health")) { put_file(from / "health", to / "health"); fs::permissions(to / "health", fs::perms(0755)); }
    if (fs::exists(from / "migration" / "migration.json")) {        // kept: the way back needs it
        fs::create_directories(to / "migration");
        copy_into(from / "migration", to / "migration");
    }
    if (fs::exists(manifest / "certs"))
        warn("WARNING: the package carries certs/: NOT installed (the board's own are in /etc/theia/pki)");
}

// What the supervisor would find out in a minute, before anything is switched.
void Board::judge(const fs::path& release) {
    const fs::path tree = release / "config" / "executor.json";
    if (!fs::exists(tree)) throw Refused("REFUSED: the release has no config/executor.json");
    std::unique_ptr<supervisor::Node> root;
    try { root = supervisor::load_manifest(tree); }
    catch (const std::exception& e) { throw Refused(string("REFUSED: the release's tree cannot be read: ") + e.what()); }
    std::function<void(const supervisor::Node&)> look = [&](const supervisor::Node& n) {
        for (const auto& c : n.sup.children) {
            if (c->is_supervisor()) { look(*c); continue; }
            const auto& w = c->worker;
            if (!w.run_on_start || w.start_cmd.empty()) continue;
            const string& cmd = w.start_cmd[0];
            if (cmd.find('/') == string::npos) continue;             // looked up in PATH
            const fs::path p = cmd[0] == '/' ? fs::path(cmd) : release / cmd;
            if (::access(p.c_str(), X_OK) != 0)
                throw Refused("REFUSED: '" + w.name + "' would not start: " + cmd + " is not in the release");
        }
    };
    look(*root);
    for (const auto& [name, exe] : processes(app_of(release)))
        if (::access((release / "bin" / exe).c_str(), X_OK) != 0)
            throw Refused("REFUSED: app.json names '" + name + "', and bin/" + exe + " is not in the release");
}

// What a release starts by itself. A tree that cannot be read: nothing.
std::set<string> starts(const fs::path& release) {
    std::set<string> out;
    std::function<void(const supervisor::Node&)> look = [&](const supervisor::Node& n) {
        for (const auto& c : n.sup.children)
            if (c->is_supervisor()) look(*c);
            else if (c->worker.run_on_start) out.insert(c->worker.name);
    };
    try { look(*supervisor::load_manifest(release / "config" / "executor.json")); }
    catch (const std::exception&) { out.clear(); }
    return out;
}

void Board::give_to_theia(const fs::path& release) const {
    const passwd* pw = ::geteuid() == 0 ? ::getpwnam("theia") : nullptr;
    if (!pw) return;
    const uid_t u = pw->pw_uid;
    const gid_t g = pw->pw_gid;
    const auto give = [&](const fs::path& p) {
        struct stat s{};                      // only what is not theia's yet: chown takes a file's capabilities away
        if (::lstat(p.c_str(), &s) == 0 && s.st_uid != u && ::lchown(p.c_str(), u, g) != 0)
            throw Refused("REFUSED: cannot give " + p.string() + " to theia: " + std::strerror(errno));
    };
    give(release);
    for (const auto& f : fs::recursive_directory_iterator(release)) give(f.path());
}

// ---- the supervisor -------------------------------------------------------------------------------

std::vector<pid_t> Board::supervisors() const {
    std::vector<pid_t> out;
    const string want = real(root_ / "bin" / "supervisor");
    std::error_code e;
    for (const auto& d : fs::directory_iterator("/proc", e)) {
        const string n = d.path().filename();
        if (want.empty() || n.find_first_not_of("0123456789") != string::npos) continue;
        string exe = link_of(d.path() / "exe");
        if (const string gone = " (deleted)"; exe.size() > gone.size() && exe.compare(exe.size() - gone.size(), gone.size(), gone) == 0)
            exe.resize(exe.size() - gone.size());                    // its file was replaced under it
        if (exe == want) out.push_back(std::atoi(n.c_str()));
    }
    return out;
}

void Board::restart() {
    const auto quiet = [] { const int n = ::open("/dev/null", O_WRONLY); ::dup2(n, 1); ::dup2(n, 2); };
    if (root_ == "/opt/theia" && run({"systemctl", "cat", "theia-supervisor"}, nullptr, quiet) == 0) {
        run({"systemctl", "reset-failed", "theia-supervisor"}, nullptr, quiet);     // a broken release used its starts up
        if (run({"systemctl", "restart", "theia-supervisor"}) != 0) throw Failure("systemd cannot start theia-supervisor");
        say("supervisor restarted (systemd)");
        return;
    }
    // No service manager (a container): ours alone, by its own path, never one that only has the same name.
    for (const pid_t p : supervisors()) ::kill(p, SIGTERM);
    for (int i = 0; i < 100 && !supervisors().empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (const pid_t p : supervisors()) ::kill(p, SIGKILL);
    const string launcher = root_ / "bin" / "theia-run", log = root_ == "/opt/theia" ? string("/var/log/theia-supervisor.log") : (state_ / "supervisor.log").string();
    if (::access(launcher.c_str(), X_OK) != 0) throw Failure("there is no " + launcher + " to start the supervisor with");
    ::setenv("THEIA_ROOT_DIR", root_.c_str(), 1);
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        if (::fork() != 0) ::_exit(0);
        const int in = ::open("/dev/null", O_RDONLY), out = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        ::dup2(in, 0);
        ::dup2(out, 1);
        ::dup2(out, 2);
        for (int fd = 3; fd < 256; ++fd) ::close(fd);
        ::execl(launcher.c_str(), launcher.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    if (pid > 0) ::waitpid(pid, nullptr, 0);
    say("supervisor started (theia-run)");
}

// The children that do not run NOW: what was down before the update is not the update's fault.
std::set<string> Board::resting() const {
    std::set<string> out;
    supervisor::Link link;
    std::map<string, supervisor::Child> rows;
    if (!link.up(supervisor::this_machine(root_), 2000) || !link.tree(rows)) return out;
    for (const auto& [name, c] : rows) if (c.pid <= 0 || c.given_up()) out.insert(name);
    return out;
}

Timing Board::timing(const json& app) const {
    const json gate = app.is_object() && app.contains("gate") && app["gate"].is_object() ? app["gate"] : json::object();
    const auto pick = [&](const char* var, const char* key, int dflt, int cap) {
        const string e = env(var, "");
        if (!e.empty() && e.find_first_not_of("0123456789") == string::npos) return std::atoi(e.c_str());
        if (!gate.contains(key) || !gate[key].is_number_unsigned()) return dflt;
        const uint64_t v = gate[key].get<uint64_t>();
        if (v > static_cast<uint64_t>(cap)) warn(string("gate.") + key + "=" + std::to_string(v) + " of app.json CLAMPED to the board's cap " + std::to_string(cap));
        return static_cast<int>(std::clamp<uint64_t>(v, 1, static_cast<uint64_t>(cap)));       // a package cannot switch it off
    };
    Timing t;
    t.wait_s = pick("THEIA_OTA_HEALTH_WAIT_S", "wait_s", 60, 300);
    t.stable_s = pick("THEIA_OTA_APP_STABLE_S", "stable_s", 10, 60);
    t.hook_s = std::max(1, pick("THEIA_OTA_HOOK_TIMEOUT_S", "hook_timeout_s", 10, 60));
    return t;
}

// The supervisor answers, and every process that its release starts keeps its pid for stable_s, all within
// wait_s; then the release's own `health`.
void Board::check(const fs::path& release, const std::set<string>& excused) {
    const json app = app_of(release);
    const Timing t = timing(app);
    std::set<string> need;
    const auto root = supervisor::load_manifest(release / "config" / "executor.json");
    std::function<void(const supervisor::Node&)> collect = [&](const supervisor::Node& n) {
        for (const auto& c : n.sup.children)
            if (c->is_supervisor()) collect(*c);
            else if (c->worker.run_on_start && c->worker.restart == supervisor::RestartType::Permanent) need.insert(c->worker.name);
    };
    collect(*root);
    std::set<string> own;
    for (const auto& p : processes(app)) own.insert(p.first);
    for (const auto& n : own) need.insert(n);
    for (const auto& n : excused)
        if (!own.count(n) && need.erase(n)) warn("WARNING: '" + n + "' did not run before this update: not looked at");
    if (t.wait_s == 0) {
        warn("WARNING: the check is DISABLED (THEIA_OTA_HEALTH_WAIT_S=0): nobody looks whether the release runs");
        return;
    }
    say("check: " + std::to_string(need.size()) + " processes, wait " + std::to_string(t.wait_s) + " s, stable " +
        std::to_string(t.stable_s) + " s");

    struct Seen { int pid{-1}, changes{0}; Clock::time_point since; };
    std::map<string, Seen> seen;
    const auto begin = Clock::now(), end = begin + std::chrono::seconds(t.wait_s);
    std::vector<pid_t> last;
    string why = "the supervisor does not answer";
    std::unique_ptr<supervisor::Link> link;
    for (;; std::this_thread::sleep_for(std::chrono::milliseconds(500))) {
        const auto now = Clock::now();
        if (now >= end) throw Failure("CHECK FAILED on " + release.filename().string() + " within " + std::to_string(t.wait_s) + " s: " + why);
        const auto sup = supervisors();
        if (sup.size() != 1 || sup != last) {                        // not there, or another one: from the beginning
            last = sup;
            link.reset();
            why = sup.empty() ? "no supervisor runs" : "the supervisor does not stay up";
            continue;
        }
        if (!link) {
            link = std::make_unique<supervisor::Link>();
            if (!link->up(supervisor::this_machine(root_), 1000)) { link.reset(); why = "the supervisor does not answer"; continue; }
        }
        std::map<string, supervisor::Child> rows;
        if (!link->tree(rows)) { link.reset(); why = "the supervisor does not answer"; continue; }
        const auto answered = Clock::now();                          // counted from an answer to the next question
        why.clear();
        for (const auto& n : need) {
            const auto it = rows.find(n);
            Seen& s = seen[n];
            const int pid = it == rows.end() ? 0 : it->second.pid;
            if (it != rows.end() && it->second.given_up()) throw Failure("CHECK FAILED on " + release.filename().string() + ": process '" + n + "' ends again and again");
            if (pid != s.pid) { if (s.pid > 0) ++s.changes; s.pid = pid; s.since = answered; }
            if (!why.empty()) continue;
            if (it == rows.end()) why = "process '" + n + "' MISSING";
            else if (s.changes > 0 && (pid <= 0 || now - s.since < std::chrono::seconds(t.stable_s))) why = "process '" + n + "' RESTARTING (" + std::to_string(s.changes) + " times)";
            else if (pid <= 0) why = "process '" + n + "' does not run";
            else if (now - s.since < std::chrono::seconds(t.stable_s)) why = "process '" + n + "' NOT STABLE yet";
        }
        if (why.empty()) break;
    }
    say("check OK: every process ran " + std::to_string(t.stable_s) + " s without a restart, " +
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - begin).count()) + " s after the start");
    link.reset();                                                    // its threads end before we fork
    hook(release, t.hook_s);
}

// releases/<name>/health: as the user theia, with what the supervisor hands to the release's processes (as_user.h), in
// the release's folder, nothing on its stdin; the last line it prints is its word.
void Board::hook(const fs::path& release, int seconds) const {
    const fs::path h = release / "health";
    if (!fs::exists(h)) return;
    const passwd* pw = ::geteuid() == 0 ? ::getpwnam("theia") : nullptr;
    if (::geteuid() == 0 && !pw) throw Failure("CHECK FAILED: a health check, and no user 'theia' to run it as");
    const uid_t u = pw ? pw->pw_uid : 0;
    const gid_t g = pw ? pw->pw_gid : 0;
    const bool drop = pw != nullptr;
    string out;
    bool late = false;
    const int rc = run({"./health"}, &out, [&] {
        ::setpgid(0, 0);
        if (drop && !become("theia", u, g)) ::_exit(126);
        if (::chdir(release.c_str()) != 0) ::_exit(126);
        ::setenv("THEIA_ROOT", root_.c_str(), 1);
        ::setenv("THEIA_RELEASE", release.c_str(), 1);
        ::setenv("THEIA_ARTIFACT", release.filename().c_str(), 1);
        ::setenv("LD_LIBRARY_PATH", (release / "lib").c_str(), 1);
    }, seconds, &late);
    while (!out.empty() && out.back() == '\n') out.pop_back();
    const size_t nl = out.rfind('\n');
    say("health check said: " + (out.empty() ? string("nothing") : out.substr(nl == string::npos ? 0 : nl + 1).substr(0, 240)));
    if (late) throw Failure("CHECK FAILED: the health check took longer than " + std::to_string(seconds) + " s");
    if (rc != 0) throw Failure("CHECK FAILED: the health check ended with " + std::to_string(rc));
}

void Board::migrate(const char* verb, const fs::path& release) {
    say(string("migration of the settings: ") + verb);
    const int rc = run({root_ / "bin" / "theia-migrate", verb, release / "migration"});
    if (rc == 0) return;
    if (rc == 3 || rc == 127) rec_["migrating"] = false;             // no copy taken, nothing changed: nothing to restore
    throw Failure(string("the migration of the settings failed (") + verb + ")");
}

// The update never waits for this and never fails by it: a board that works does not go back because nobody could be
// told. The file `reported` holds what the store has; anything else is sent at the next call.
bool Board::report(int64_t asked) {
    try {
        load();
        // A board that never had an update says that it is there: UCM opens a campaign only for names that have reported.
        json r = rec_.is_null() ? json{{"artifact", fs::path(link_of(current_)).filename().string()}, {"step", "done"}, {"result", ""}, {"reason", ""}, {"started", 0}} : rec_;
        if (field("board").empty()) r["board"] = board();
        r["runs"] = fs::path(link_of(current_)).filename().string();
        if (asked) r["asked"] = asked;
        if (r["board"] == "") { warn("the record is not in the shared store: this board's tree does not say its machine"); return false; }
        if (const string why = r.value("reason", string()); why.size() > 1000) r["reason"] = why.substr(0, 1000);
        const string text = r.dump(-1, ' ', false, json::error_handler_t::replace);
        // Compared with the store, not with a note of what was sent: a store that lost its data is told again.
        const string key = "update/" + r["board"].get<string>();
        string has;
        const bool there = theia::update::store_get(per_at(), key, has);
        if (there && has == text) return true;
        if (!there || !theia::update::store_put(per_at(), key, text)) {
            warn("the record is not in the shared store yet (step '" + field("step") + "'): per or etcd does not answer; it stays in " + record_.string());
            return false;
        }
        return true;
    } catch (const std::exception& e) { warn(string("the record is not in the shared store: ") + e.what()); }
    return false;
}

bool Board::print_board() {
    load();
    const string b = board();
    if (!b.empty()) std::puts(b.c_str());
    return !b.empty();
}

bool Board::print_record(string of) const {
    if (of.empty()) of = board();
    string text;
    if (!theia::update::store_get(per_at(), "update/" + of, text)) { warn("the shared store does not answer"); return false; }
    if (text.empty()) { warn("no record of '" + of + "' in the shared store"); return false; }
    std::puts(text.c_str());
    return true;
}

// "together" in the signed app.json: this package is one of several, and never stays by one board's word.
void Board::need_campaign(const json& app) {
    if (!app.is_object() || !app.contains("together")) return;
    if (!app["together"].is_boolean()) throw Refused("REFUSED: app.json: 'together' is true or false");
    if (!app["together"].get<bool>()) return;
    const string mine = "this package belongs to an update of several boards, and ";
    bool answers = false;
    const json c = campaign(answers);
    if (!answers) throw Refused("REFUSED: " + mine + "the vehicle's shared store does not answer");
    const string b = board();
    if (c.is_null() || c.value("state", string()) != "open" || !c.contains("boards") || !c["boards"].is_object() ||
        c["boards"].value(b, string()) != field("artifact"))
        throw Refused("REFUSED: " + mine + "none is open for " + b + " with this release");
    rec_["campaign"] = c.value("name", string());
    rec_["try"] = c.value("try", 0);
    // The settings are the vehicle's, not the board's: of the boards that get one release, the lowest number migrates them.
    const auto nr = [](const string& s) { return std::atoi(s.substr(s.rfind('-') + 1).c_str()); };
    for (const auto& [other, release] : c["boards"].items())
        if (release == field("artifact") && nr(other) < nr(b)) rec_["migrated_by"] = other;
    say("one of several boards: update '" + field("campaign") + "', try " + std::to_string(rec_.value("try", 0)));
}

// Mender asks this before the commit, every few seconds, for as long as its settings say; then it goes back by itself.
int Board::hold() {
    load();
    if (field("campaign").empty() || field("step") != "checked") return 0;      // the commit itself judges
    if (rec_.value("go", false)) return 0;
    bool answers = false;
    const json c = campaign(answers);
    if (!answers) return 21;                                         // the word may come yet
    if (c.is_null() || c.value("name", string()) != field("campaign") || c.value("try", 0) != rec_.value("try", 0)) {
        failed("the update '" + field("campaign") + "' (try " + std::to_string(rec_.value("try", 0)) + ") is over: another one is in the store");
        warn(field("reason"));
        return 1;
    }
    const string state = c.value("state", string());
    if (state == "open") { report(std::time(nullptr)); return 21; }  // UCM sees by it that this board is still there
    if (state == "go" || state == "done") {                          // done: the others kept it already, by the same go
        rec_["go"] = true;
        save();
        say("all boards run it: go");
        return 0;
    }
    failed("all boards go back: " + c.value("reason", string("no reason given")));
    warn(field("reason"));
    return 1;
}

// ---- the lifecycle --------------------------------------------------------------------------------

void Board::install() {
    // One path component, and never the running release: its folder would be written over.
    const string name = payload_name();
    std::error_code e;
    fs::create_directories(state_, e);
    load();
    if (rec_.is_object() && field("step") != "done") {
        // The former one was neither kept nor taken back: first that.
        warn("the former update (" + field("artifact") + ") stopped at '" + field("step") + "': taking it back first");
        take_back();
    }
    rec_ = {{"artifact", good_name(name) ? name : "?"}, {"type", type_}, {"started", static_cast<int64_t>(std::time(nullptr))},
            {"board", ""}, {"from", link_of(current_)}, {"former_previous", link_of(previous_)}, {"result", ""}, {"reason", ""}};
    rec_["board"] = board();
    step("judging");
    if (!good_name(name)) throw Refused("REFUSED: invalid release name in version.txt (one of [A-Za-z0-9._+-], at most 64)");
    const fs::path to = releases_ / name, part = releases_ / (".laying-" + name);
    const fs::path now = real(current_);
    if (now.empty()) throw Refused("REFUSED: there is no current release on this board: a runtime first");
    if (real(to) == now) throw Refused("REFUSED: '" + name + "' is the currently running release");
    if (name.rfind("runtime-", 0) == 0 && type_ != "theia-release") throw Refused("REFUSED: '" + name + "' is a runtime's name");
    if (fs::is_symlink(to)) throw Refused("REFUSED: releases/" + name + " is a link, not a release of ours");

    const fs::path file = archive();
    const fs::path work = type_ == "theia-release" ? part : releases_ / (".unpacked-" + name);
    struct Gone { std::vector<fs::path> p; ~Gone() { std::error_code x; for (const auto& d : p) fs::remove_all(d, x); } } gone{{part, work}};
    for (const auto& d : gone.p) fs::remove_all(d);
    fs::create_directories(work);
    try { theia::update::unpack(file, work); }
    catch (const std::runtime_error& x) { throw Refused(string("REFUSED: ") + x.what()); }
    const json app = app_of(work);
    processes(app);                                                  // its names become paths
    need_campaign(app);
    fs::path pin = payload("requires_runtime.txt");
    if (pin.empty()) pin = work / "requires_runtime.txt";
    need_runtime(stripped(read_file(pin)));

    step("laying");
    report();
    fs::create_directories(part);
    lay(work, part);
    write_file(part / ".mender_version", name + "\n");
    judge(part);
    give_to_theia(part);
    fs::remove_all(to);                                              // of a former try
    fs::rename(part, to);
    ::sync();                                                        // all of it, before anything points to it
    say("laid releases/" + name);
    // Allowed, a package may leave a program out; but the check below looks only at what the new tree names.
    string gone_now;
    const std::set<string> then = starts(to);
    for (const auto& n : starts(now))
        if (!then.count(n)) gone_now += (gone_now.empty() ? "'" : ", '") + n + "'";
    if (!gone_now.empty()) warn("WARNING: runs with " + now.filename().string() + " and is not started by " + name + ": " + gone_now);

    const std::set<string> excused = resting();
    step("switching");
    if (const string other = field("migrated_by"); !other.empty()) say("the settings are " + other + "'s to migrate");
    else if (fs::exists(to / "migration" / "migration.json")) {
        rec_["migrating"] = true;
        save();
        migrate("forward", to);
    }
    aim(previous_, field("from"));
    aim(current_, "releases/" + name);
    say("current -> releases/" + name + " (previous -> " + field("from") + ")");
    if (fs::exists(work / "manifest" / "models.json") && ::access((root_ / "bin" / "theia").c_str(), X_OK) == 0) {
        ::setenv("THEIA_SHARE_DIR", (current_ / "share").c_str(), 1);
        if (run({root_ / "bin" / "theia", "models", "pull", "--descriptor", work / "manifest" / "models.json"}) != 0)
            warn("WARNING: the models could not be fetched; the update goes on");
    }
    step("checking");
    restart();
    check(to, excused);
    step("checked");
}

void Board::commit() {
    load();
    const string name = field("artifact");
    if (field("step") == "done" && field("result") == "good" && link_of(current_) == "releases/" + name) return;    // asked again
    if (field("step") != "checked" || link_of(current_) != "releases/" + name)
        throw Failure("COMMIT FAILED: " + (name.empty() ? string("there is no update") : name + " was not checked on this board (step '" + field("step") + "')"));
    if (!field("campaign").empty() && !rec_.value("go", false))      // also when the package came without the script
        throw Failure("COMMIT FAILED: " + name + " is one of several boards' updates, and nobody said go");
    finish("good", "");
    say("committed " + name);
}

void Board::back() {
    load();
    // An update that could not even write its record has changed nothing: the record is of the one before it.
    const string mine = payload_name();
    if (!mine.empty() && good_name(mine) && !field("artifact").empty() && field("artifact") != mine) {
        say("nothing to take back: " + mine + " changed nothing on this board");
        return;
    }
    take_back();
}

void Board::take_back() {
    const string name = field("artifact"), at = field("step"), from = field("from"), why = field("reason"), ended = why.empty() ? stopped() : why;
    if (name.empty()) { say("nothing to take back: no update was begun"); return; }
    if (at == "done" && (field("result") == "refused" || field("result") == "back")) { say("nothing to take back: " + name + " is off this board"); return; }
    std::error_code e;                                               // a power cut may have left them; never a release in use
    if (good_name(name)) for (const char* p : {".laying-", ".unpacked-"}) fs::remove_all(releases_ / (p + name), e);
    if (at == "judging" || at == "laying") {
        finish("refused", why.empty() ? "stopped while it was laid" : why);
        say("nothing to take back: the board still runs " + from);
        return;
    }
    if (from.empty() || !fs::exists(root_ / from / "config" / "executor.json")) {
        finish("back failed", "no release to go back to (" + (from.empty() ? string("none") : from) + ")" + (why.empty() ? "" : "; " + why));
        throw Failure("ROLLBACK FAILED: no previous release to roll back to");
    }
    const bool migrated = rec_.value("migrating", false);
    const bool switched = link_of(current_) != from;
    if (!switched && !migrated && at == "switching") {               // before the first link: nothing was started anew
        if (const string p = field("former_previous"); !p.empty()) aim(previous_, p);
        else ::unlink(previous_.c_str());
        finish("refused", why.empty() ? "stopped before the switch" : why);
        say("nothing to take back: the board still runs " + from);
        return;
    }
    aim(current_, from);
    if (const string p = field("former_previous"); !p.empty()) aim(previous_, p);
    else ::unlink(previous_.c_str());
    say("ROLLBACK current -> " + from + (why.empty() ? " (the update stopped at '" + at + "')" : ""));
    try {
        restart();
        check(real(root_ / from), {});
        if (migrated) {
            migrate("rollback", releases_ / name);
            restart();                                               // they read their settings as they start
            check(real(root_ / from), {});
        }
    } catch (const std::exception& e) {
        finish("back failed", string(e.what()) + (why.empty() ? "" : "; before that: " + why));
        throw Failure(string("ROLLBACK FAILED: ") + from + " is laid again and is not well: " + e.what());
    }
    finish("back", ended);
    say("the board runs " + from + " again");
}

// The board's own runtime becomes its release: releases/NAME is a link to the root, and `current` names it.
void Board::first(const string& name) {
    if (!good_name(name) || name.rfind("runtime-", 0) != 0) throw Refused("REFUSED: a first release is called runtime-<version>");
    load();
    if (rec_.is_object() && field("step") != "done") throw Refused("REFUSED: the update " + field("artifact") + " is under way ('" + field("step") + "')");
    if (::access((root_ / "bin" / "supervisor").c_str(), X_OK) != 0) throw Refused("REFUSED: there is no runtime in " + root_.string());
    const fs::path as = releases_ / name;
    if (fs::exists(as) && !fs::is_symlink(as)) throw Refused("REFUSED: releases/" + name + " is a release that came as an update");
    const bool there = link_of(as) == root_.string(), named = link_of(current_) == "releases/" + name;
    if (there && !named && fs::exists(current_ / "config" / "executor.json") && link_of(current_).rfind("releases/runtime-", 0) != 0) {
        say("unchanged: " + name + " is there, and " + link_of(current_) + " stays on it");      // the same runtime once more
        return;
    }
    fs::create_directories(releases_);
    if (!there) aim(as, root_.string());
    if (!named) aim(current_, "releases/" + name);
    // The names of runtimes that lay in the same folder before: there is nothing of them to go back to.
    std::vector<fs::path> gone;
    for (const auto& d : fs::directory_iterator(releases_))
        if (d.path() != as && link_of(d.path()) == root_.string()) gone.push_back(d.path());
    for (const auto& g : gone) {
        if (link_of(previous_) == "releases/" + g.filename().string()) ::unlink(previous_.c_str());
        ::unlink(g.c_str());
    }
    say(there && named ? "unchanged: current -> releases/" + name : "current -> releases/" + name);
}

// What nobody points to, oldest first, beyond the three newest; never a runtime.
void Board::cleanup() {
    std::error_code e;
    load();
    if (rec_.is_object() && field("step") != "done") return;
    for (const char* l : {"current.new", "previous.new"}) ::unlink((root_ / l).c_str());
    const size_t keep = static_cast<size_t>(std::max(0, std::atoi(env("THEIA_SWP_RETAIN", "3").c_str())));
    std::vector<std::pair<fs::file_time_type, fs::path>> old;
    for (const auto& d : fs::directory_iterator(releases_, e)) {
        const string n = d.path().filename();
        if (d.is_symlink() || !d.is_directory() || n.rfind("runtime-", 0) == 0) continue;
        if (n.rfind(".laying-", 0) == 0 || n.rfind(".unpacked-", 0) == 0) { fs::remove_all(d.path(), e); continue; }
        if (real(d.path()) == real(current_) || real(d.path()) == real(previous_)) continue;
        old.emplace_back(d.last_write_time(), d.path());
    }
    std::sort(old.rbegin(), old.rend());
    for (size_t i = keep; i < old.size(); ++i) {
        fs::remove_all(old[i].second, e);
        say("pruned " + old[i].second.filename().string());
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    ::umask(022);
    const string type = argc > 1 ? argv[1] : "", state = argc > 2 ? argv[2] : "";
    if (type == "first" && !state.empty()) {
        try { Board("theia-release", "").first(state); }
        catch (const std::exception& e) { warn(e.what()); return 1; }
        return 0;
    }
    if (type == "report") return Board("", "").report() ? 0 : 1;
    if (type == "hold") {
        try { return Board("", "").hold(); }
        catch (const std::exception& e) { warn(e.what()); return 1; }
    }
    if (type == "board") return Board("", "").print_board() ? 0 : 1;
    if (type == "record") return Board("", "").print_record(state) ? 0 : 1;
    if ((type != "theia-swp" && type != "theia-release") || state.empty()) {
        std::fprintf(stderr, "theia-update theia-swp|theia-release STATE TREE\ntheia-update first runtime-VERSION\n"
                             "theia-update hold\ntheia-update report\ntheia-update record [BOARD]\ntheia-update board\n");
        return 2;
    }
    if (state == "SupportsRollback") { std::puts("Yes"); return 0; }
    if (state == "NeedsArtifactReboot") { std::puts("No"); return 0; }
    Board board(type, argc > 3 ? argv[3] : "");
    try {
        if (state == "ArtifactInstall") board.install();
        else if (state == "ArtifactCommit") board.commit();
        else if (state == "ArtifactRollback") board.back();
        else if (state == "Cleanup") board.cleanup();
    } catch (const std::exception& e) {
        if (state == "ArtifactInstall") board.failed(e.what());
        if (state != "Cleanup") board.report();
        warn(e.what());                                              // the last line
        return 1;
    }
    if (state != "Cleanup") board.report();
    return 0;
}
