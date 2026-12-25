// State of UcmDaemon, owned by hand. What it knows of a campaign is in the store, not here.
#pragma once

#include "impl/campaign.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace ara::ucm {

struct UcmDaemonState {
    Budget   budget;
    bool     enforce_sm{false}, enforce_nm{false}, enforce_phm{false};
    uint32_t min_net_state{6}, window_start_min{0}, window_end_min{0};
    uint32_t sm{UINT32_MAX}, net{UINT32_MAX}, health{0};       // UINT32_MAX: never heard
    std::string standing;                                      // "TRY STATE" of the campaign that is timed, and since when
    std::chrono::steady_clock::time_point since;
    bool     quiet{false};                                     // the store's silence was already logged
};

}  // namespace ara::ucm
