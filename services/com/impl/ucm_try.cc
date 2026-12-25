// ucm-try start NAME BOARD=RELEASE[=DEVICE]... | go NAME TRY | back NAME TRY WHY | show | board [BOARD]     JSON on stdout
#include "impl/ucm_link.hpp"

#include "nlohmann/json.hpp"

#include <cstdio>
#include <cstdlib>

using nlohmann::json;
using namespace services_com;

static json of(const UcmBoardRow& b) {
    return {{"board", b.board}, {"device", b.device}, {"release", b.release}, {"step", b.step}, {"result", b.result},
            {"reason", b.reason}, {"campaign", b.campaign}, {"at", b.at},
            {"runs", b.runs}, {"former", b.former}, {"silent_s", b.silent_s}};
}

int main(int argc, char** argv) {
    const std::vector<std::string> a(argv + 1, argv + argc);
    UcmLink& ucm = UcmLink::instance();
    const std::string verb = a.empty() ? "" : a[0];
    UcmAnswer r;
    bool there = false;
    json out;
    if (verb == "show") {
        UcmCampaignRow c;
        there = ucm.campaign(c);
        out = {{"valid", c.valid}, {"name", c.name}, {"try", c.try_nr}, {"state", c.state}, {"reason", c.reason},
               {"opened_at", c.opened_at}, {"ends_at", c.ends_at}, {"boards", json::array()}};
        for (const auto& b : c.boards) out["boards"].push_back(of(b));
    } else if (verb == "board") {
        UcmBoardRow b;
        there = ucm.board(a.size() > 1 ? a[1] : "", b);
        out = of(b);
    } else {
        if (verb == "start" && a.size() > 2) {
            std::vector<UcmPartRow> parts;
            for (size_t i = 2; i < a.size(); ++i) {
                const size_t x = a[i].find('='), y = x == std::string::npos ? x : a[i].find('=', x + 1);
                if (x == std::string::npos) return 2;
                parts.push_back({a[i].substr(0, x), a[i].substr(x + 1, y == std::string::npos ? y : y - x - 1), y == std::string::npos ? "" : a[i].substr(y + 1)});
            }
            there = ucm.begin(a[1], parts, r);
        } else if (verb == "go" && a.size() == 3) {
            there = ucm.go(a[1], static_cast<uint32_t>(std::atoi(a[2].c_str())), r);
        } else if (verb == "back" && a.size() == 4) {
            there = ucm.back(a[1], static_cast<uint32_t>(std::atoi(a[2].c_str())), a[3], r);
        } else {
            std::fputs("ucm-try start NAME BOARD=RELEASE[=DEVICE]... | go NAME TRY | back NAME TRY WHY | show | board [BOARD]\n", stderr);
            return 2;
        }
        out = {{"accepted", r.accepted}, {"reason", r.reason}, {"try", r.try_nr}};
    }
    if (!there) { std::fputs("ucm does not answer\n", stderr); return 1; }
    std::puts(out.dump().c_str());
    return 0;
}
