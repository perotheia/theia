// A program on the board that asks the board's own supervisor: theia-tree and theia-update.
#pragma once

#include "MachineInstance.hh"
#include "NodeRef.hh"
#include "TipcMux.hh"
#include "lib/supervisor_codecs.hh"
#include "system/supervisor/supervisor.pb.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>

namespace supervisor {

struct SupervisorCtlTag { static constexpr const char* kNodeName = "supervisor_ctl"; };

// The number of this machine. theia-run.sh keeps it in a file; a shell on the board, or Mender,
// does not have it in its environment.
inline uint32_t this_machine(const std::string& root = "/opt/theia") {
    uint32_t instance = theia::runtime::machine_instance_offset();
    if (!std::getenv("THEIA_MACHINE_INSTANCE")) {
        std::unique_ptr<std::FILE, int (*)(std::FILE*)> f(
            std::fopen((root + "/config/machine_instance").c_str(), "r"), std::fclose);
        unsigned n = 0;
        if (f && std::fscanf(f.get(), "%u", &n) == 1) instance = n;
    }
    return instance;
}

struct Child {
    int      pid;
    uint32_t flags;
    bool given_up() const { return (flags & 4u) != 0; }
};

class Link {
public:
    bool up(uint32_t instance, int timeout_ms = 5000) {
        if (!ref_.connect_instance(instance, timeout_ms)) return false;
        mux_.watch_remote_ref(ref_);
        mux_.start();
        return up_ = true;
    }
    ~Link() { if (up_) mux_.stop(); }

    template <typename Reply, typename Request>
    std::unique_ptr<Reply> ask(const Request& q, int timeout_ms) {
        auto r = theia::runtime::call<Reply>(ref_, q, /*act=*/0, timeout_ms);
        gone_ = r.tag != theia::runtime::CallTag::Reply && r.tag != theia::runtime::CallTag::Timeout;
        if (r.tag != theia::runtime::CallTag::Reply) return nullptr;
        return std::make_unique<Reply>(r.reply);
    }
    // The last question has no answer because the supervisor went away, not because it is slow.
    bool gone() const { return gone_; }
    // Every row of the tree by its name; false: no answer.
    bool tree(std::map<std::string, Child>& out) {
        out.clear();
        for (uint32_t at = 0;;) {
            system_supervisor_GetTreeRequest q{};
            q.offset = at;
            const auto p = ask<system_supervisor_TreeSnapshot>(q, 10000);
            if (!p) return false;
            for (pb_size_t i = 0; i < p->children_count; ++i)
                out[p->children[i].name] = {p->children[i].pid, p->children[i].flags};
            at += p->children_count;
            if (p->last_frame || p->children_count == 0) return true;
        }
    }

private:
    theia::runtime::TipcMux mux_;
    theia::runtime::RemoteRef<SupervisorCtlTag, 0x80020001u, 0u> ref_;
    bool up_{false}, gone_{false};
};

}  // namespace supervisor
