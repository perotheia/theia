// ucm_link — com's way to UcmDaemon (TIPC 0x8001000E), for UcmView. The nanopb structs stay in ucm_link.cc.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace services_com {

struct UcmPartRow  { std::string board, release, device; };
struct UcmAnswer   { bool accepted{false}; std::string reason; uint32_t try_nr{0}; };
struct UcmBoardRow { std::string board, device, release, step, result, reason, campaign; uint64_t at{0}; std::string runs, former; uint32_t silent_s{0}; };
struct UcmCampaignRow {
    bool valid{false};
    std::string name, reason;
    uint32_t try_nr{0}, state{0};
    uint64_t opened_at{0}, ends_at{0};
    std::vector<UcmBoardRow> boards;
};
struct UcmImageRow { bool valid{false}; std::string runs, offered, reason; uint32_t step{0}; uint64_t checked_at{0}, at{0}; };
struct SmStateSample { uint32_t state{0}; uint64_t ts_ns{0}; bool valid{false}; };   // 0 OFF .. 2 RUNNING

// Every call connects anew: UCM may be restarted by the very update it coordinates. False: it does not answer.
class UcmLink {
public:
    static UcmLink& instance();
    bool start();                        // follows the state machine's group; the calls work without it
    void stop();

    bool begin(const std::string& name, const std::vector<UcmPartRow>& parts, UcmAnswer& out);
    bool go(const std::string& name, uint32_t try_nr, UcmAnswer& out);
    bool back(const std::string& name, uint32_t try_nr, const std::string& reason, UcmAnswer& out);
    bool campaign(UcmCampaignRow& out);
    bool board(const std::string& board, UcmBoardRow& out);      // "" = the one that UCM runs on
    SmStateSample sm_state();
    // One board's own image (UcmImageIf): what it runs and is offered; ask the server; install the release on offer.
    bool image(UcmImageRow& out);
    bool check(UcmAnswer& out);
    bool install(const std::string& release, UcmAnswer& out);

private:
    UcmLink();
    ~UcmLink();
    struct Impl;
    Impl* impl_;
};

}  // namespace services_com
