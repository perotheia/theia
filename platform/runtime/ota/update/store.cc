#include "store.h"

#include "NodeRef.hh"
#include "RemoteCodec.hh"
#include "TipcMux.hh"
#include "system/services/per/per.pb.h"

#include <cstdio>
#include <cstring>

THEIA_DECLARE_REMOTE_CODEC(system_services_per_PutConfigReq)
THEIA_DECLARE_REMOTE_CODEC(system_services_per_GetConfigReq)
THEIA_DECLARE_REMOTE_CODEC(system_services_per_ConfigSnapshot)
THEIA_DECLARE_REMOTE_CODEC(system_services_per_PerReply)

namespace theia::update {
namespace {

struct PerTag { static constexpr const char* kNodeName = "per_client"; };

template <typename Reply, typename Request>
bool ask(const std::vector<uint32_t>& machines, const Request& q, Reply& out) {
    for (const uint32_t m : machines) {
        runtime::RemoteRef<PerTag, 0x80010007u, 0u> ref;
        if (!ref.connect_instance(m, 400)) continue;
        runtime::TipcMux mux;
        mux.watch_remote_ref(ref);
        mux.start();
        const auto r = runtime::call<Reply>(ref, q, /*act=*/0, /*timeout_ms=*/3000);
        mux.stop();
        if (r.tag == runtime::CallTag::Reply) out = r.reply;
        return r.tag == runtime::CallTag::Reply && out.status == 0;
    }
    return false;
}

}  // namespace

bool store_put(const std::vector<uint32_t>& machines, const std::string& key, const std::string& value) {
    system_services_per_PutConfigReq q = system_services_per_PutConfigReq_init_zero;
    system_services_per_PerReply r = system_services_per_PerReply_init_zero;
    if (key.size() >= sizeof q.target_node || value.size() > sizeof q.config.bytes) return false;
    std::snprintf(q.target_node, sizeof q.target_node, "%s", key.c_str());
    std::memcpy(q.config.bytes, value.data(), value.size());
    q.config.size = static_cast<pb_size_t>(value.size());
    return ask(machines, q, r);
}

bool store_get(const std::vector<uint32_t>& machines, const std::string& key, std::string& value) {
    system_services_per_GetConfigReq q = system_services_per_GetConfigReq_init_zero;
    system_services_per_ConfigSnapshot r = system_services_per_ConfigSnapshot_init_zero;
    if (key.size() >= sizeof q.target_node) return false;
    std::snprintf(q.target_node, sizeof q.target_node, "%s", key.c_str());
    if (!ask(machines, q, r)) return false;
    value.assign(reinterpret_cast<const char*>(r.config.bytes), r.config.size);
    return true;
}

}  // namespace theia::update
