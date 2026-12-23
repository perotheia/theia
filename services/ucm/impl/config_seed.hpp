// config_seed — store a Configuration Package's values through per. HAND-OWNED.
//
// config/seed_defaults.json is `artheia gen-config-defaults` output. Each entry
// carries its value already encoded (proto wire, hex) and the schema digest, so
// ucm needs no codec for other nodes' messages and runs no other program.
//
// A node that already has a stored value keeps it: this fills in what is missing,
// it never overwrites a car's own configuration.

#pragma once

#include "impl/per_migrate.hpp"

#include <cstdint>
#include <cstring>

#ifndef THEIA_CODEC_system_services_per_GetConfigReq
#define THEIA_CODEC_system_services_per_GetConfigReq
THEIA_DECLARE_REMOTE_CODEC(system_services_per_GetConfigReq)
#endif
#ifndef THEIA_CODEC_system_services_per_PutConfigReq
#define THEIA_CODEC_system_services_per_PutConfigReq
THEIA_DECLARE_REMOTE_CODEC(system_services_per_PutConfigReq)
#endif
#ifndef THEIA_CODEC_system_services_per_ConfigSnapshot
#define THEIA_CODEC_system_services_per_ConfigSnapshot
THEIA_DECLARE_REMOTE_CODEC(system_services_per_ConfigSnapshot)
#endif

namespace theia {
namespace migrate {

struct ConfigSeed {
    std::string node, digest, bytes;
};

inline bool unhex(const std::string& hex, std::string* out) {
    auto nibble = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    out->clear();
    if (hex.size() % 2) return false;
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out->push_back(static_cast<char>(hi << 4 | lo));
    }
    return true;
}

// The whole file is checked before anything is stored: a package with one bad
// entry changes nothing.
inline bool load_config_seeds(const std::string& path, std::vector<ConfigSeed>* out,
                              std::string* err) {
    const system_services_per_PutConfigReq limits = system_services_per_PutConfigReq_init_zero;
    std::ifstream f(path);
    try {
        const nlohmann::json doc = nlohmann::json::parse(f);
        for (const auto& [node, info] : doc.at("configs").items()) {
            ConfigSeed c;
            c.node   = node;
            c.digest = info.at("digest").get<std::string>();
            if (!info.contains("encoded")) {
                *err = node + ": no encoded value (made by an older gen-config-defaults)";
                return false;
            }
            if (!unhex(info.at("encoded").get<std::string>(), &c.bytes)) {
                *err = node + ": the encoded value is not hex";
                return false;
            }
            if (c.node.size() >= sizeof(limits.target_node) ||
                c.digest.size() >= sizeof(limits.digest) ||
                c.bytes.size() > sizeof(limits.config.bytes)) {
                *err = node + ": too long for per";
                return false;
            }
            out->push_back(std::move(c));
        }
    } catch (const std::exception& e) {
        *err = e.what();
        return false;
    }
    return true;
}

// Link to per's PerClient (Get/PutConfig).
struct PerClientLink {
    struct PerClientTag { static constexpr const char* kNodeName = "per_client"; };
    ::theia::runtime::RemoteRef<PerClientTag, 0x80010007u, 0u> ref;
    ::theia::runtime::TipcMux mux;
    bool                      started = false;
    std::mutex                mu;
    static PerClientLink& instance() { static PerClientLink l; return l; }
    bool ensure_started() {
        if (started) return true;
        if (!ref.connect(/*timeout_ms=*/2000)) return false;
        mux.watch_remote_ref(ref);
        mux.start();
        started = true;
        return true;
    }
};

inline bool per_seed_configs(const std::vector<ConfigSeed>& seeds, unsigned* stored,
                             std::string* err) {
    using ::theia::runtime::CallTag;
    *stored = 0;
    auto& link = PerClientLink::instance();
    std::lock_guard<std::mutex> lk(link.mu);
    if (!link.ensure_started()) { *err = "per_client unreachable"; return false; }
    for (const ConfigSeed& c : seeds) {
        system_services_per_GetConfigReq get = system_services_per_GetConfigReq_init_zero;
        std::snprintf(get.target_node, sizeof(get.target_node), "%s", c.node.c_str());
        auto cur = ::theia::runtime::call<system_services_per_ConfigSnapshot>(
            link.ref, get, 0, 5000);
        if (cur.tag != CallTag::Reply) { *err = c.node + ": GetConfig: no reply"; return false; }
        if (cur.reply.mod_rev != 0) continue;

        system_services_per_PutConfigReq put = system_services_per_PutConfigReq_init_zero;
        std::snprintf(put.target_node, sizeof(put.target_node), "%s", c.node.c_str());
        std::snprintf(put.digest, sizeof(put.digest), "%s", c.digest.c_str());
        put.config.size = static_cast<pb_size_t>(c.bytes.size());
        std::memcpy(put.config.bytes, c.bytes.data(), c.bytes.size());
        auto rep = ::theia::runtime::call<system_services_per_PerReply>(
            link.ref, put, 0, 5000);
        if (rep.tag != CallTag::Reply) { *err = c.node + ": PutConfig: no reply"; return false; }
        if (rep.reply.status != 0) {
            *err = c.node + ": PutConfig: " + rep.reply.message;
            return false;
        }
        ++*stored;
    }
    return true;
}

}  // namespace migrate
}  // namespace theia
