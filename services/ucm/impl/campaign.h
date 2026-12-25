// The rules of an update of several boards: what follows from the boards' own records. No store, no clock, no node.
#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ara::ucm {

using nlohmann::json;
using Records = std::map<std::string, json>;            // board → its record, update/<board>; null: it never wrote

struct Budget { int64_t open_s{1200}, go_s{2100}; };

enum class Heard { Nothing, Working, Held, Good, Bad };

// Boards that hold and have not been heard of lately → for how many seconds.
using Silent = std::map<std::string, int64_t>;

inline std::string text(const json& r, const char* k) {
    return r.is_object() && r.contains(k) && r[k].is_string() ? r[k].get<std::string>() : "";
}
inline int64_t number(const json& r, const char* k) {
    return r.is_object() && r.contains(k) && r[k].is_number() ? r[k].get<int64_t>() : 0;
}

// A record speaks of this campaign when it was begun after the opening and names it; or names none, because it ended before
// the board looked (a broken archive).
inline bool speaks_of(const json& c, const std::string& board, const json& r) {
    if (text(r, "artifact") != text(c["boards"], board.c_str()) || text(r, "artifact").empty()) return false;
    if (number(r, "started") == number(c.value("seen", json::object()), board.c_str())) return false;
    // Without a name it can only have failed: a "good" that names no campaign was laid by another way.
    return (text(r, "campaign").empty() && text(r, "result") != "good") || (text(r, "campaign") == text(c, "name") && number(r, "try") == number(c, "try"));
}

// It ran its release when the campaign was opened: nothing is laid on it, and it is good from the beginning.
inline bool was_there(const json& c, const std::string& board) { return number(c.value("there", json::object()), board.c_str()) != 0; }

inline Heard heard(const json& c, const std::string& board, const json& r) {
    if (was_there(c, board)) return Heard::Good;
    if (!speaks_of(c, board, r)) return Heard::Nothing;
    const std::string result = text(r, "result");
    if (result == "good") return Heard::Good;
    if (!result.empty() || !text(r, "reason").empty()) return Heard::Bad;      // it failed, and is on its way back
    return text(r, "step") == "checked" ? Heard::Held : Heard::Working;
}

// A holding board writes `asked` anew each time Mender asks it, every 5 s. That it CHANGES is the sign of life, seen on our own
// clock: the boards' clocks differ. After a start of UCM a board counts from its next change.
class Pulses {
public:
    static constexpr int64_t kFresh = 15;
    void look(const std::string& board, bool holds, int64_t asked, int64_t now) {
        if (!holds) { m_.erase(board); return; }
        const auto [it, first] = m_.try_emplace(board, Pulse{asked, now, false});
        if (!first && asked != 0 && asked != it->second.asked) it->second = {asked, now, true};
    }
    Silent silent(int64_t now) const {
        Silent out;
        for (const auto& [board, p] : m_)
            if (!p.heard || now - p.at > kFresh) out[board] = std::max<int64_t>(1, now - p.at);
        return out;
    }
    // Every board that holds has asked after `t`.
    bool all_after(int64_t t) const {
        return std::all_of(m_.begin(), m_.end(), [&](const auto& x) { return x.second.heard && x.second.at > t; });
    }

private:
    struct Pulse { int64_t asked, at; bool heard; };
    std::map<std::string, Pulse> m_;
};

inline std::string open_word(const json& c) { const std::string s = text(c, "state"); return s == "open" || s == "go" ? s : ""; }

// Why no campaign may be opened; "" = it may.
inline std::string refuse(const json& old, const std::vector<std::pair<std::string, std::string>>& parts, const Records& records) {
    if (!open_word(old).empty())
        return "'" + text(old, "name") + "' (try " + std::to_string(number(old, "try")) + ") is not over: it is at '" + open_word(old) + "'";
    if (parts.empty()) return "no board is named";
    std::map<std::string, int> once;
    size_t change = 0;
    for (const auto& [board, release] : parts) {
        if (board.empty() || release.empty()) return "a board without its release";
        if (++once[board] > 1) return "'" + board + "' stands in it twice";
        const auto it = records.find(board);
        if (it == records.end() || !it->second.is_object()) return "no board '" + board + "' in this vehicle: none of that name has ever reported";
        const std::string step = text(it->second, "step");
        if (step != "done") return "'" + board + "' is in the middle of an update (" + text(it->second, "artifact") + ", '" + step + "')";
        change += text(it->second, "runs") != release;
    }
    return change ? "" : "every board of it runs its release already";
}

inline json opened(const json& old, const std::string& name, const std::vector<std::pair<std::string, std::string>>& parts,
                   const Records& records, int64_t now) {
    // The number runs on for the vehicle, whatever the name: "spring", "x", "spring" are three.
    json c = {{"name", name}, {"try", number(old, "try") + 1}, {"state", "open"}, {"reason", ""},
              {"opened_at", now}, {"boards", json::object()}, {"seen", json::object()}, {"there", json::object()}};
    for (const auto& [board, release] : parts) {
        c["boards"][board] = release;
        const auto it = records.find(board);
        c["seen"][board] = it == records.end() ? 0 : number(it->second, "started");
        if (it != records.end() && text(it->second, "runs") == release) c["there"][board] = 1;
    }
    return c;
}

// Every board runs its release and is there: a go could be said.
inline bool ready(const json& c, const Records& records, const Silent& quiet) {
    if (text(c, "state") != "open") return false;
    for (const auto& [board, release] : c["boards"].items()) {
        const auto it = records.find(board);
        const Heard h = heard(c, board, it == records.end() ? json() : it->second);
        if (h != Heard::Good && (h != Heard::Held || quiet.count(board))) return false;
    }
    return true;
}

// Between the wish for a go and the go each board shows itself once more: one that went off since its last sign is not counted.
class Wish {
public:
    bool granted(bool ready, bool wanted, const Pulses& p, int64_t now) {
        if (!ready) since_ = -1;
        else if (since_ < 0 && wanted) since_ = now;
        return since_ >= 0 && p.all_after(since_);
    }
    bool open() const { return since_ >= 0; }

private:
    int64_t since_{-1};
};

// The next state, if there is one. `waited`: seconds the campaign has stood in its state, on a clock that nobody sets.
// `word`: "go" (the wish is granted), "back" (a person said so) or nothing. True: c was changed.
inline bool advance(json& c, const Records& records, int64_t waited, const Budget& b, const std::string& word = "",
                    const std::string& why = "", const Silent& quiet = {}) {
    const std::string state = open_word(c);
    if (state.empty() || !c.contains("boards")) return false;
    std::vector<std::string> silent, lost, good, kept, bad;            // lost: it held, and then was not heard of; kept: by this campaign
    size_t held = 0;
    std::string reason;
    for (const auto& [board, release] : c["boards"].items()) {
        const auto it = records.find(board);
        const json r = it == records.end() ? json() : it->second;
        switch (heard(c, board, r)) {
            case Heard::Good:
                good.push_back(board);
                if (!was_there(c, board)) kept.push_back(board);
                break;
            case Heard::Held:
                if (quiet.count(board)) lost.push_back(board);
                else ++held;
                break;
            case Heard::Bad:
                bad.push_back(board);
                if (reason.empty()) reason = board + ": " + (text(r, "reason").empty() ? text(r, "result") : text(r, "reason"));
                break;
            default: silent.push_back(board);
        }
    }
    const auto names = [](const std::vector<std::string>& v) {
        std::string s;
        for (const auto& n : v) s += (s.empty() ? "" : ", ") + n;
        return s;
    };
    const auto to = [&](const char* next, std::string r) { c["state"] = next; c["reason"] = std::move(r); return true; };
    const size_t all = c["boards"].size();
    if (state == "open") {
        if (!bad.empty()) return to("back", reason);
        if (word == "back") return to("back", why.empty() ? "a person said so" : why);
        if (held + good.size() == all && word == "go") return to("go", "");
        if (waited >= b.open_s)
            return to("back", !silent.empty() ? "the time is over: " + names(silent) + " did not come to the end of the check"
                              : !lost.empty() ? "the time is over: " + names(lost) + " held and was not heard of any more"
                                              : "the time is over: nobody said go");
        return false;
    }
    // `go` stands until EVERY board has said how it ended: a board that asks late must still find it.
    if (good.size() == all) return to("done", "");
    if (good.size() + bad.size() == all) return to(kept.empty() ? "back" : "broken", reason + (kept.empty() ? "" : "; kept by " + names(kept)));
    if (waited >= b.go_s) {
        std::vector<std::string> missing;
        for (const auto& [board, release] : c["boards"].items())
            if (std::find(good.begin(), good.end(), board) == good.end() && std::find(bad.begin(), bad.end(), board) == bad.end()) missing.push_back(board);
        return to("broken", "not heard of since the go: " + names(missing) + (reason.empty() ? "" : "; " + reason));
    }
    return false;
}

}  // namespace ara::ucm
