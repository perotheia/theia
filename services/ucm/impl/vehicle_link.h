// What SM, NM and PHM say when asked. False: no answer.
#pragma once

#include "NodeRef.hh"
#include "RemoteCodec.hh"
#include "TipcMux.hh"
#include "system/services/nm/nm.pb.h"
#include "system/services/phm/phm.pb.h"
#include "system/services/sm/sm.pb.h"

#include <cstdint>

THEIA_DECLARE_REMOTE_CODEC(system_services_sm_SmEmpty)
THEIA_DECLARE_REMOTE_CODEC(system_services_sm_SmStateMsg)
THEIA_DECLARE_REMOTE_CODEC(system_services_nm_NetStatusReq)
THEIA_DECLARE_REMOTE_CODEC(system_services_nm_NmStatusMsg)
THEIA_DECLARE_REMOTE_CODEC(system_services_phm_PhmStatusReq)
THEIA_DECLARE_REMOTE_CODEC(system_services_phm_PhmStatusMsg)

namespace ara::ucm {

struct SmTag  { static constexpr const char* kNodeName = "sm_daemon"; };
struct NmTag  { static constexpr const char* kNodeName = "nm_daemon"; };
struct PhmTag { static constexpr const char* kNodeName = "phm_gate"; };

// Connected anew each time: any of them may have been restarted since. Short: com waits 8 s for UCM.
template <typename Tag, uint32_t Type, typename Reply, typename Request>
bool ask_node(const Request& q, Reply& out) {
    theia::runtime::RemoteRef<Tag, Type, 0u> ref;
    if (!ref.connect(/*timeout_ms=*/500)) return false;
    theia::runtime::TipcMux mux;
    mux.watch_remote_ref(ref);
    mux.start();
    const auto r = theia::runtime::call<Reply>(ref, q, /*act=*/0, /*timeout_ms=*/1000);
    mux.stop();
    if (r.tag != theia::runtime::CallTag::Reply) return false;
    out = r.reply;
    return true;
}

inline bool sm_state(uint32_t& v) {
    system_services_sm_SmStateMsg m = system_services_sm_SmStateMsg_init_zero;
    const system_services_sm_SmEmpty q = system_services_sm_SmEmpty_init_zero;
    if (!ask_node<SmTag, 0x8001000Du>(q, m)) return false;
    v = static_cast<uint32_t>(m.state);
    return true;
}
inline bool net_state(uint32_t& v) {
    system_services_nm_NmStatusMsg m = system_services_nm_NmStatusMsg_init_zero;
    const system_services_nm_NetStatusReq q = system_services_nm_NetStatusReq_init_zero;
    if (!ask_node<NmTag, 0x8001002Eu>(q, m)) return false;
    v = static_cast<uint32_t>(m.state);
    return true;
}
// The worst of all it watches; what it announces is one part's.
inline bool worst_health(uint32_t& v) {
    system_services_phm_PhmStatusMsg m = system_services_phm_PhmStatusMsg_init_zero;
    const system_services_phm_PhmStatusReq q = system_services_phm_PhmStatusReq_init_zero;
    if (!ask_node<PhmTag, 0x80010075u>(q, m)) return false;
    v = static_cast<uint32_t>(m.worst);
    return true;
}

}  // namespace ara::ucm
