// State struct for FgGate — APP-OWNED, WRITE-ONCE.
//
// `artheia gen-fc` seeds this once and then NEVER overwrites
// it (unless --force). The node's persistent state is app behaviour,
// which gen-fc does NOT derive from the .art — so you own this file.
// Add the fields the node's handlers / init() need here; the generated
// lib/FgGate.hh #includes it and binds it as the GenServer
// State type.

#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace ara::sm {

// FgGate records each Function Group's lifecycle state in a map (fg id → FgState
// ordinal); nothing is stopped or started by it. A single FunctionGroupSm statem
// node remains as the MachineFG(0) reference for trace/observability.
struct FgGateState {
    // fg id → current FgState (0 FG_OFF .. 4 FG_RESTART). A missing fg defaults
    // to FG_OFF on first reference.
    std::map<uint32_t, uint8_t> fg_state;

    uint8_t state_of(uint32_t fg) const {
        auto it = fg_state.find(fg);
        return it == fg_state.end() ? 0 /*FG_OFF*/ : it->second;
    }
    void set_state(uint32_t fg, uint8_t st) { fg_state[fg] = st; }

    // NM readiness edge-detect: the last NETWORK_OPERATIONAL verdict seen for the
    // NetworkFG, so handle_cast(NmStatusMsg) fires FgStarted only on the RISING
    // edge to operational and FgDegraded only on the FALLING edge from it — not
    // once per ladder rung. Starts false (NETWORK_OFF at boot).
    bool net_operational = false;
};

}  // namespace ara::sm
