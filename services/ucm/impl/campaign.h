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

struct Budget { int64_t open_s{1200}, go_s{2100}; bool person{false}; };

enum class Heard { Nothing, Working, Held, Good, Bad };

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

inline Heard heard(const json& c, const std::string& board, const json& r) {
    if (!speaks_of(c, board, r)) return Heard::Nothing;
    const std::string result = text(r, "result");
    if (result == "good") return Heard::Good;
    if (!result.empty() || !text(r, "reason").empty()) return Heard::Bad;      // it failed, and is on its way back
    return text(r, "step") == "checked" ? Heard::Held : Heard::Working;
}

inline std::string open_word(const json& c) { const std::string s = text(c, "state"); return s == "open" || s == "go" ? s : ""; }

// Why no campaign may be opened; "" = it may.
inline std::string refuse(const json& old, const std::vector<std::pair<std::string, std::string>>& parts, const Records& records) {
    if (!open_word(old).empty())
        return "'" + text(old, "name") + "' (try " + std::to_string(number(old, "try")) + ") is not over: it is at '" + open_word(old) + "'";
    if (parts.size() < 2) return "one board alone needs no campaign";
    std::map<std::string, int> once;
    for (const auto& [board, release] : parts) {
        if (board.empty() || release.empty()) return "a board without its release";
        if (++once[board] > 1) return "'" + board + "' stands in it twice";
        const auto it = records.find(board);
        if (it == records.end() || !it->second.is_object()) return "no board '" + board + "' in this vehicle: none of that name has ever reported";
        const std::string step = text(it->second, "step");
        if (step != "done") return "'" + board + "' is in the middle of an update (" + text(it->second, "artifact") + ", '" + step + "')";
        const std::string result = text(it->second, "result");       // "": it never had an update, and says what it runs
        if (text(it->second, "artifact") == release && (result == "good" || result.empty())) return "'" + board + "' runs " + release + " already";
    }
    return "";
}

inline json opened(const json& old, const std::string& name, const std::vector<std::pair<std::string, std::string>>& parts,
                   const Records& records, int64_t now) {
    // The number runs on for the vehicle, whatever the name: "spring", "x", "spring" are three.
    json c = {{"name", name}, {"try", number(old, "try") + 1}, {"state", "open"}, {"reason", ""},
              {"opened_at", now}, {"boards", json::object()}, {"seen", json::object()}};
    for (const auto& [board, release] : parts) {
        c["boards"][board] = release;
        const auto it = records.find(board);
        c["seen"][board] = it == records.end() ? 0 : number(it->second, "started");
    }
    return c;
}

// The next state, if there is one. `waited`: seconds the campaign has stood in its state, on a clock that nobody sets.
// `word`: what a person said, "go", "back" or nothing. True: c was changed.
inline bool advance(json& c, const Records& records, int64_t waited, const Budget& b, const std::string& word = "",
                    const std::string& why = "") {
    const std::string state = open_word(c);
    if (state.empty() || !c.contains("boards")) return false;
    std::vector<std::string> silent, good, bad;
    size_t held = 0;
    std::string reason;
    for (const auto& [board, release] : c["boards"].items()) {
        const auto it = records.find(board);
        const json r = it == records.end() ? json() : it->second;
        switch (heard(c, board, r)) {
            case Heard::Good: good.push_back(board); break;
            case Heard::Held: ++held; break;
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
        if (held + good.size() == all && (!b.person || word == "go")) return to("go", "");
        if (waited >= b.open_s)
            return to("back", silent.empty() ? "the time is over: nobody said go"
                                             : "the time is over: " + names(silent) + " did not come to the end of the check");
        return false;
    }
    // `go` stands until EVERY board has said how it ended: a board that asks late must still find it.
    if (good.size() == all) return to("done", "");
    if (good.size() + bad.size() == all) return to(good.empty() ? "back" : "broken", reason + (good.empty() ? "" : "; kept by " + names(good)));
    if (waited >= b.go_s) {
        std::vector<std::string> missing;
        for (const auto& [board, release] : c["boards"].items())
            if (std::find(good.begin(), good.end(), board) == good.end() && std::find(bad.begin(), bad.end(), board) == bad.end()) missing.push_back(board);
        return to("broken", "not heard of since the go: " + names(missing) + (reason.empty() ? "" : "; " + reason));
    }
    return false;
}

}  // namespace ara::ucm
