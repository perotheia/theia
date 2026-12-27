// theia-tree — the files of the supervisor's tree (/usr/lib/theia/tree.d, the image's, then
// /var/lib/theia/tree.d, what is installed; one group per file).
//
//   theia-tree list                       the files as the running supervisor has them
//   theia-tree reload [--check NAME]      the supervisor reads the folders again. --check: exit 0
//                                         only when NAME's children then run for 10 s without a restart
//   theia-tree restart NAME               start the child or the group NAME again, one that ended
//                                         too (a udev rule's call when a device comes)
//   theia-tree check BASE FOLDER [ROOT]   judge the files of an image that is being built: its
//                                         executor.json, the folder, and what lies under ROOT
//   -i N (first)                          the supervisor of machine N; default: this one
//
// Exit: 0 good; 1 refused or not healthy, with the reason; 2 wrong use; 3 no supervisor answers.
#include "core/fragments.h"

#include "link.h"

#include <unistd.h>

#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using supervisor::Child;
using supervisor::Link;

const char* word(system_supervisor_FragmentResult r) {
    switch (r) {
        case system_supervisor_FragmentResult_FragmentResult_UNCHANGED: return "unchanged";
        case system_supervisor_FragmentResult_FragmentResult_STARTED:   return "started";
        case system_supervisor_FragmentResult_FragmentResult_CHANGED:   return "changed";
        case system_supervisor_FragmentResult_FragmentResult_REMOVED:   return "removed";
        default:                                                        return "REFUSED";
    }
}

void print(const system_supervisor_FragmentList& l, bool listed = false) {
    if (l.message[0]) std::printf("%s\n", l.message);
    for (pb_size_t i = 0; i < l.fragments_count; ++i) {
        const auto& f = l.fragments[i];
        std::printf("%-9s %s %s%s%s\n", listed && f.result == system_supervisor_FragmentResult_FragmentResult_UNCHANGED ? "taken" : word(f.result), f.file, f.version, f.why[0] ? ": " : "", f.why);
    }
}

int no_answer() {
    std::fprintf(stderr, "theia-tree: the supervisor does not answer\n");
    return 3;
}

// NAME's children that start with the group run, each with one and the same process for 10 s. A slow board may take its time
// for that; one that is started again for the third time is broken, and that is said at once.
// A supervisor that is late with an answer on such a board says nothing of the group: it is asked again.
constexpr int Within = 180;
constexpr int Again = 3;
int healthy(Link& link, const std::string& name) {
    const supervisor::TreeFolder folder = supervisor::tree_folder();
    std::string version;
    std::unique_ptr<supervisor::Node> group;
    try {
        std::string text;
        std::vector<std::string> folders{folder.path};
        folders.insert(folders.end(), folder.more.begin(), folder.more.end());
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(nullptr, std::fclose);
        for (const auto& at : folders)   // the first folder that has it: a later one with the same name is refused
            if (!f) f.reset(std::fopen((at + "/" + name + ".json").c_str(), "r"));
        if (!f) throw std::runtime_error(std::strerror(errno));
        char buf[4096];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f.get())) > 0;) text.append(buf, n);
        group = supervisor::load_group(text, &version);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "theia-tree: %s.json: %s\n", name.c_str(), e.what());
        return 1;
    }
    const auto end = Clock::now() + std::chrono::seconds(Within);
    std::map<std::string, int> pids, last, again;
    auto since = Clock::now();
    std::string missing;
    bool silent = false;
    while (Clock::now() < end) {
        std::map<std::string, Child> rows;
        if (!link.tree(rows)) {
            if (link.gone()) return no_answer();
            silent = true;
            continue;
        }
        silent = false;
        std::map<std::string, int> now;
        missing.clear();
        for (const auto& c : group->sup.children) {
            if (!c->worker.run_on_start) continue;
            const auto it = rows.find(c->worker.name);
            if (it != rows.end() && it->second.given_up()) {
                std::fprintf(stderr, "theia-tree: %s: given up: %s ends again and again\n", name.c_str(), it->first.c_str());
                return 1;
            }
            if (it == rows.end() || it->second.pid <= 0) missing = c->worker.name;
            else {
                const int pid = it->second.pid;
                now[it->first] = pid;
                auto& was = last[it->first];
                if (was && was != pid && ++again[it->first] >= Again) {
                    std::fprintf(stderr, "theia-tree: %s: %s was started again %d times\n", name.c_str(), it->first.c_str(), Again);
                    return 1;
                }
                was = pid;
            }
        }
        if (!missing.empty() || now != pids) { pids = now; since = Clock::now(); }
        else if (Clock::now() - since >= std::chrono::seconds(10)) {
            std::printf("%s %s runs\n", name.c_str(), version.c_str());
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (silent) return no_answer();
    std::fprintf(stderr, "theia-tree: %s: %s within %d s\n", name.c_str(),
                 missing.empty() ? "no 10 s without a restart" : ("'" + missing + "' does not run").c_str(), Within);
    return 1;
}

int reload(Link& link, const std::string& check) {
    const auto l = link.ask<system_supervisor_FragmentList>(system_supervisor_ReloadRequest{}, 120000);
    if (!l) return no_answer();
    print(*l);
    if (l->status != 0) return 1;
    if (check.empty()) return 0;
    const system_supervisor_FragmentState* mine = nullptr;
    for (pb_size_t i = 0; i < l->fragments_count; ++i)
        if (check == l->fragments[i].group) mine = &l->fragments[i];
    if (!mine || mine->result == system_supervisor_FragmentResult_FragmentResult_REMOVED) {
        std::fprintf(stderr, "theia-tree: there is no %s.json\n", check.c_str());
        return 1;
    }
    if (mine->result == system_supervisor_FragmentResult_FragmentResult_REFUSED) return 1;
    if (mine->result == system_supervisor_FragmentResult_FragmentResult_UNCHANGED) {
        // The same file: its programs may be new all the same.
        system_supervisor_ChildSelector s{};
        std::snprintf(s.name, sizeof(s.name), "%s", check.c_str());
        const auto r = link.ask<system_supervisor_ControlReply>(s, 120000);
        if (!r) return no_answer();
        if (r->status != 0) {
            std::fprintf(stderr, "theia-tree: %s was not started anew (%u)\n", check.c_str(), r->status);
            return 1;
        }
    }
    return healthy(link, check);
}

int restart(Link& link, const std::string& name) {
    system_supervisor_ChildSelector s{};
    std::snprintf(s.name, sizeof(s.name), "%s", name.c_str());
    const auto r = link.ask<system_supervisor_ControlReply>(s, 30000);
    if (!r) return no_answer();
    if (r->status != 0) {
        std::fprintf(stderr, "theia-tree: %s: %s\n", name.c_str(), r->status == 1 ? "no such child or group" : "not started");
        return 1;
    }
    return 0;
}

int check_image(const std::string& base, const std::string& folder, const std::string& root) {
    const std::string there = root.empty() ? folder : root + "/" + folder;
    if (!std::filesystem::is_directory(there)) {
        std::fprintf(stderr, "theia-tree: there is no folder %s\n", there.c_str());
        return 1;
    }
    try {
        const auto tree = supervisor::load_manifest(base);
        const auto files = supervisor::read_fragments({folder, {0, ::geteuid()}, root, false}, *tree);
        int bad = 0;
        for (const auto& f : files) {
            std::printf("%-9s %s %s%s%s\n", f.taken() ? "taken" : "REFUSED", f.file.c_str(), f.version.c_str(),
                        f.taken() ? "" : ": ", f.why.c_str());
            bad += !f.taken();
        }
        if (files.empty()) std::fprintf(stderr, "theia-tree: no *.json in %s\n", there.c_str());
        return bad ? 1 : 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "theia-tree: %s\n", e.what());
        return 1;
    }
}

int usage() {
    std::fprintf(stderr, "theia-tree [-i N] list | reload [--check NAME] | restart NAME\n"
                         "theia-tree check BASE FOLDER [ROOT]\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    uint32_t instance = supervisor::this_machine();
    int at = 1;
    if (argc > 2 && std::strcmp(argv[1], "-i") == 0) {
        instance = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10));
        at = 3;
    }
    const std::string verb = at < argc ? argv[at] : "";
    const int rest = argc - at - 1;
    if (verb == "check" && (rest == 2 || rest == 3))
        return check_image(argv[at + 1], argv[at + 2], rest == 3 ? argv[at + 3] : "");
    const bool list = verb == "list" && rest == 0;
    const bool again = verb == "restart" && rest == 1;
    const bool with_check = rest == 2 && std::strcmp(argv[at + 1], "--check") == 0;
    if (!list && !again && !(verb == "reload" && (rest == 0 || with_check))) return usage();
    Link link;
    if (!link.up(instance, with_check ? 60000 : 5000)) return no_answer();
    if (again) return restart(link, argv[at + 1]);
    if (!list) return reload(link, with_check ? argv[at + 2] : "");
    const auto l = link.ask<system_supervisor_FragmentList>(system_supervisor_ListFragmentsRequest{}, 10000);
    if (!l) return no_answer();
    print(*l, true);
    return 0;
}
