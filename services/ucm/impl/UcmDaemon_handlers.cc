// UcmDaemon: reads the boards' records, keeps update/campaign. The rules are in campaign.h.
#include "lib/UcmDaemon.hh"

#include "MachineInstance.hh"
#include "ParamsConfig.hh"
#include "TimerService.hh"
#include "store.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace ara::ucm {
namespace {

constexpr uint32_t kLookMs = 2000;
constexpr const char* kKey = "update/campaign";

// Only the store beside this process. An older package may still start a ucm on a second board: that one finds none there and
// does nothing, and the campaign keeps one writer.
std::vector<uint32_t> per_at() {
    const uint32_t stack = ::theia::runtime::stack_instance_offset();
    return {stack ? stack : ::theia::runtime::machine_instance_offset()};
}

template <size_t N>
void put(char (&to)[N], const std::string& s) { std::snprintf(to, N, "%s", s.c_str()); }

// False: the store does not answer. Never written, or no JSON: null.
bool get(const std::string& key, json& out) {
    std::string t;
    if (!theia::update::store_get(per_at(), key, t)) return false;
    out = json::parse(t, nullptr, false);
    if (!out.is_object()) out = nullptr;
    return true;
}
bool records_of(const std::vector<std::string>& boards, Records& out) {
    for (const auto& b : boards)
        if (!get("update/" + b, out[b])) return false;
    return true;
}
std::vector<std::string> boards_of(const json& c) {
    std::vector<std::string> v;
    if (c.is_object() && c.contains("boards") && c["boards"].is_object())
        for (const auto& [b, r] : c["boards"].items()) v.push_back(b);
    return v;
}
bool write(const json& c) {
    return theia::update::store_put(per_at(), kKey, c.dump(-1, ' ', false, json::error_handler_t::replace));
}

bool in_window(uint32_t start, uint32_t end) {
    if (start == 0 && end == 0) return true;
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    const uint32_t now = static_cast<uint32_t>(tm.tm_hour * 60 + tm.tm_min);
    return start <= end ? now >= start && now < end : now >= start || now < end;
}
std::string not_now(const UcmDaemonState& s) {
    if (s.enforce_sm && s.sm != system_services_sm_SmState_SmState_RUNNING) return "the vehicle's state does not allow it (SM " + std::to_string(static_cast<int>(s.sm)) + ")";
    if (s.enforce_nm && (s.net == UINT32_MAX || s.net < s.min_net_state)) return "the network does not allow it (NM " + std::to_string(static_cast<int>(s.net)) + ")";
    if (s.enforce_phm && s.health >= 2) return "the vehicle has a health fault (PHM " + std::to_string(s.health) + ")";
    if (!in_window(s.window_start_min, s.window_end_min)) return "outside its time window";
    return "";
}

BoardStatus status_of(const std::string& board, const json& r) {
    BoardStatus o = system_services_ucm_BoardStatus_init_zero;
    put(o.board, board);
    put(o.release, text(r, "artifact"));
    put(o.step, text(r, "step"));
    put(o.result, text(r, "result"));
    put(o.reason, text(r, "reason"));
    put(o.campaign, text(r, "campaign"));
    o.at = static_cast<uint64_t>(number(r, "at"));
    return o;
}
UcmReply reply(bool ok, const std::string& reason, int64_t nr = 0) {
    UcmReply r = system_services_ucm_UcmReply_init_zero;
    r.accepted = ok ? 1 : 0;
    put(r.reason, reason);
    r.try_nr = static_cast<uint32_t>(nr);
    return r;
}

// The wall clock may jump (a board without a battery gets its time late): the budgets run on the steady one. After a start of
// this process they begin anew; the boards' own 30 minutes end it in any case.
int64_t waited(UcmDaemonState& s, const json& c) {
    const auto now = std::chrono::steady_clock::now();
    if (std::string is = std::to_string(number(c, "try")) + " " + text(c, "state"); is != s.standing) {
        s.standing = std::move(is);
        s.since = now;
    }
    return std::chrono::duration_cast<std::chrono::seconds>(now - s.since).count();
}

constexpr const char* kAway = "the vehicle's shared store does not answer";

// One look at the store and what follows from it. "" = done as asked, else why not.
std::string look(UcmDaemon& self, UcmDaemonState& s, const std::string& word = "", const std::string& why = "",
                 const std::string& name = "", uint32_t nr = 0) {
    json c;
    Records records;
    const bool there = get(kKey, c) && (open_word(c).empty() || records_of(boards_of(c), records));
    if (there == s.quiet) {
        if (there) self.log().info("the shared store answers again");
        else self.log().warn(std::string(kAway) + ": asked again every 2 s");
        s.quiet = !there;
    }
    if (!there) return kAway;
    const std::string state = open_word(c);
    if (!word.empty()) {
        if (state.empty()) return "no campaign is open";
        if (text(c, "name") != name || number(c, "try") != nr) return "'" + text(c, "name") + "' (try " + std::to_string(number(c, "try")) + ") is the open one";
        if (state == "go") return word == "go" ? "" : "too late: the go is said, boards may have kept it already";
        if (word == "go")
            for (const auto& b : boards_of(c))
                if (const Heard h = heard(c, b, records[b]); h != Heard::Held && h != Heard::Good) return "'" + b + "' does not run it yet, or not well";
    }
    if (!advance(c, records, waited(s, c), s.budget, word, why)) return "";
    if (text(c, "state") == "go") c["go_at"] = std::time(nullptr);
    if (!write(c)) return kAway;                                     // nothing is lost: seen again at the next look
    self.log().info("campaign '" + text(c, "name") + "' (try " + std::to_string(number(c, "try")) + "): " + text(c, "state") +
                    (text(c, "reason").empty() ? "" : ": " + text(c, "reason")));
    return "";
}

void again(UcmDaemon& self) { ::theia::runtime::send_after(::theia::runtime::process_timers(), kLookMs, self, "look"); }

}  // namespace

void UcmDaemon::init(UcmDaemonState& s) {
    const auto cfg = ::theia::runtime::get_config().node(kNodeName);
    s.budget.open_s = cfg.u32("open_budget_s", 1200);
    s.budget.go_s = cfg.u32("go_budget_s", 2100);
    s.budget.person = cfg.u32("require_user_confirm", 0) != 0;
    s.enforce_sm = cfg.u32("enforce_sm", 0) != 0;
    s.enforce_nm = cfg.u32("enforce_nm", 0) != 0;
    s.enforce_phm = cfg.u32("enforce_phm", 0) != 0;
    s.min_net_state = cfg.u32("min_net_state", 6);
    s.window_start_min = cfg.u32("window_start_min", 0);
    s.window_end_min = cfg.u32("window_end_min", 0);
    pg_join<SmStateMsg>();
    pg_join<NmStatusMsg>();
    pg_join<PhmHealthStatus>();
    this->log().info(std::string("up; go is said by ") + (s.budget.person ? "a person" : "UCM itself") + ", a campaign is open for " +
                     std::to_string(s.budget.open_s) + " s at most");
    again(*this);
}

// Every board's key anew each time: there is nothing to miss while the store, per or this process was away.
void UcmDaemon::handle_info(const char* info, UcmDaemonState& s) {
    if (!info || std::strcmp(info, "look") != 0) return;
    look(*this, s);
    again(*this);
}

UcmReply UcmDaemon::handle_call(const StartRequest& r, UcmDaemonState& s) {
    std::vector<std::pair<std::string, std::string>> parts;
    std::vector<std::string> boards;
    for (pb_size_t i = 0; i < r.parts_count; ++i) {
        parts.emplace_back(r.parts[i].board, r.parts[i].release);
        boards.push_back(r.parts[i].board);
    }
    const std::string name = r.name;
    if (name.empty()) return reply(false, "a campaign needs a name");
    if (const std::string why = not_now(s); !why.empty()) return reply(false, why);
    json old;
    Records records;
    if (!get(kKey, old) || !records_of(boards, records)) return reply(false, kAway);
    if (const std::string why = refuse(old, parts, records); !why.empty()) return reply(false, why);
    json c = opened(old, name, parts, records, std::time(nullptr));
    for (pb_size_t i = 0; i < r.parts_count; ++i) c["devices"][r.parts[i].board] = std::string(r.parts[i].device);
    if (!write(c)) return reply(false, kAway);
    this->log().info("campaign '" + name + "' (try " + std::to_string(number(c, "try")) + "): open for " + std::to_string(parts.size()) + " boards");
    return reply(true, "", number(c, "try"));
}

UcmReply UcmDaemon::handle_call(const GoRequest& r, UcmDaemonState& s) {
    const std::string why = look(*this, s, "go", "", r.name, r.try_nr);
    return reply(why.empty(), why, r.try_nr);
}

UcmReply UcmDaemon::handle_call(const BackRequest& r, UcmDaemonState& s) {
    const std::string why = look(*this, s, "back", r.reason, r.name, r.try_nr);
    return reply(why.empty(), why, r.try_nr);
}

CampaignStatus UcmDaemon::handle_call(const CampaignRequest& /*r*/, UcmDaemonState& s) {
    CampaignStatus o = system_services_ucm_CampaignStatus_init_zero;
    json c;
    Records records;
    const auto get_all = [&] { return get(kKey, c) && records_of(boards_of(c), records); };
    if (!get_all()) return o;
    o.valid = 1;
    if (c.is_null()) return o;
    put(o.name, text(c, "name"));
    o.try_nr = static_cast<uint32_t>(number(c, "try"));
    put(o.reason, text(c, "reason"));
    o.opened_at = static_cast<uint64_t>(number(c, "opened_at"));
    const std::string state = text(c, "state");
    size_t held = 0;
    for (const auto& b : boards_of(c)) {
        if (o.boards_count >= sizeof o.boards / sizeof o.boards[0]) break;
        const bool ours = speaks_of(c, b, records[b]);
        BoardStatus& row = o.boards[o.boards_count++];
        row = status_of(b, ours ? records[b] : json());
        put(row.release, text(c["boards"], b.c_str()));
        put(row.device, text(c.value("devices", json::object()), b.c_str()));
        held += heard(c, b, records[b]) == Heard::Held;
    }
    using S = system_services_ucm_CampaignState;
    o.state = static_cast<S>(state == "open" ? (held == o.boards_count ? 2 : 1) : state == "go" ? 3 : state == "done" ? 4 : state == "back" ? 5 : 6);
    if (state == "open") o.ends_at = static_cast<uint64_t>(std::max<int64_t>(0, std::time(nullptr) + s.budget.open_s - waited(s, c)));
    return o;
}

BoardStatus UcmDaemon::handle_call(const BoardRequest& r, UcmDaemonState& /*s*/) {
    std::string b = r.board;
    if (b.empty()) {
        const char* m = std::getenv("THEIA_MACHINE");
        b = std::string(m && *m ? m : "master") + "-" + std::to_string(::theia::runtime::machine_instance_offset());
    }
    json rec;
    if (!get("update/" + b, rec)) { BoardStatus o = system_services_ucm_BoardStatus_init_zero; put(o.reason, kAway); return o; }
    return status_of(b, rec);
}

void UcmDaemon::handle_cast(const SmStateMsg& m, UcmDaemonState& s) { s.sm = static_cast<uint32_t>(m.state); }
void UcmDaemon::handle_cast(const NmStatusMsg& m, UcmDaemonState& s) { s.net = static_cast<uint32_t>(m.state); }
void UcmDaemon::handle_cast(const PhmHealthStatus& m, UcmDaemonState& s) { s.health = static_cast<uint32_t>(m.level); }

}  // namespace ara::ucm
