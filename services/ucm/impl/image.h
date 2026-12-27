// One board's own image on a person's word (UcmImageIf; ivx-docs IVX-PLT-UPD v0.1). No node, no clock of its own: the folder
// that Mender's side of the board shares with UCM, read and asked.
//
//   ask     UCM writes it, by rename: "check", or "install <release>". Nothing else of the folder is UCM's.
//   offer   {"release": "...", "checked_at": N}: what the server has for this board ("" = nothing), written by the board's root helper
//   state   {"step": "...", "runs": "...", "reason": "...", "at": N}: written by the helper, Mender's state scripts and the update module
//
// A person says when, never what: an install names the release on offer, and only that one.
#pragma once

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ara::ucm::image {

using nlohmann::json;

// The steps as the board writes them, in the order of ImageStep's numbers.
inline constexpr const char* kSteps[] = {"", "checking", "up_to_date", "offered", "downloading", "installing", "done", "failed", "no_server"};
inline constexpr int kChecking = 1, kOffered = 3, kDownloading = 4, kInstalling = 5;

// How long a step that goes on is believed without a new word: a helper that died must not lock the door for ever.
inline constexpr int64_t kCheckingFor = 120, kWorkingFor = 3 * 3600;

struct Seen {
    bool valid{false};          // the folder is there and readable
    std::string runs, offered, reason;
    int step{0};                // ImageStep
    int64_t checked_at{0}, at{0};
};

inline int step_of(const std::string& word) {
    for (int i = 1; i < static_cast<int>(sizeof kSteps / sizeof kSteps[0]); ++i)
        if (word == kSteps[i]) return i;
    return 0;
}

// Only what the board's root pieces wrote is believed: the folder is sticky and the group's to write (theia's services may ask), so a file
// of another owner, or a link, says nothing. owner: root, but for a test.
inline json read_json(const std::string& file, uid_t owner) {
    struct stat st{};
    if (::lstat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != owner) return nullptr;
    std::ifstream in(file);
    if (!in) return nullptr;
    std::stringstream all;
    all << in.rdbuf();
    json j = json::parse(all.str(), nullptr, false);
    return j.is_object() ? j : json(nullptr);
}
inline std::string word(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : ""; }
inline int64_t count(const json& j, const char* k) { return j.is_object() && j.contains(k) && j[k].is_number() ? j[k].get<int64_t>() : 0; }

inline Seen read(const std::string& dir, uid_t owner = 0) {
    Seen s;
    struct stat st{};
    if (dir.empty() || ::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || ::access(dir.c_str(), R_OK | X_OK) != 0) return s;
    s.valid = true;
    const json state = read_json(dir + "/state", owner), offer = read_json(dir + "/offer", owner);
    s.step = step_of(word(state, "step"));
    s.runs = word(state, "runs");
    s.reason = word(state, "reason");
    s.at = count(state, "at");
    s.offered = word(offer, "release");
    s.checked_at = count(offer, "checked_at");
    return s;
}

// Something goes on and was said lately enough to be believed (now: the wall clock, seconds, as the board writes `at`).
inline bool busy(const Seen& s, int64_t now) {
    const int64_t age = now - s.at;
    if (s.step == kChecking) return age < kCheckingFor;
    if (s.step == kDownloading || s.step == kInstalling) return age < kWorkingFor;
    return false;
}

// A release's name as it may stand in `ask`: one word, printable, as long as the model lets it be.
inline bool fit(const std::string& release) {
    if (release.empty() || release.size() > 71) return false;
    for (const unsigned char c : release)
        if (c <= ' ' || c >= 0x7f) return false;
    return true;
}

// "" = may be asked, else why not.
inline std::string refuse_check(const Seen& s, int64_t now) {
    if (!s.valid) return "this board has no update a person starts";
    if (busy(s, now)) return std::string("an update is under way: ") + kSteps[s.step];
    return "";
}
// parked: State Management says PARKED now; known: it answered at all.
inline std::string refuse_install(const Seen& s, const std::string& release, int64_t now, bool needs_parked, bool known, bool parked) {
    if (!s.valid) return "this board has no update a person starts";
    if (busy(s, now)) return std::string("an update is under way: ") + kSteps[s.step];
    if (!fit(release)) return "not a release's name";
    if (s.offered.empty()) return "no release is offered: check first";
    if (release != s.offered) return "'" + release + "' is not the release on offer ('" + s.offered + "')";
    if (needs_parked && !known) return "State Management does not answer: the car is taken as not parked";
    if (needs_parked && !parked) return "the car is not parked";
    return "";
}

// Into the folder by rename, so the board reads a whole line or none. False: why.
inline bool ask(const std::string& dir, const std::string& line, std::string& why) {
    const std::string tmp = dir + "/.ask." + std::to_string(::getpid()), to = dir + "/ask";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0660);
    if (fd < 0) { why = std::string("cannot write into the update folder: ") + std::strerror(errno); return false; }
    const std::string text = line + "\n";
    const bool wrote = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    ::close(fd);
    if (!wrote || ::rename(tmp.c_str(), to.c_str()) != 0) {
        why = std::string("cannot write into the update folder: ") + std::strerror(errno);
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

}  // namespace ara::ucm::image
