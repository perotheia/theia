#include "impl/ucm_link.hpp"

#include "NodeRef.hh"
#include "PgClient.hh"
#include "TipcMux.hh"
#include "lib/ucm_codecs.hh"
#include "system/services/sm/sm.pb.h"
#include "system/services/ucm/ucm.pb.h"

#include <pb_decode.h>

#include <algorithm>
#include <cstdio>
#include <mutex>

namespace services_com {
namespace {

constexpr const char* kSmStateGroup = "system_services_sm_SmStateMsg";

struct UcmDaemonTag { static constexpr const char* kNodeName = "ucm_daemon"; };

template <size_t N>
void put(char (&to)[N], const std::string& s) { std::snprintf(to, N, "%s", s.c_str()); }

template <typename Reply, typename Request>
bool ask(const Request& q, Reply& out) {
    theia::runtime::RemoteRef<UcmDaemonTag, 0x8001000Eu, 0u> ref;
    if (!ref.connect(/*timeout_ms=*/1000)) return false;
    theia::runtime::TipcMux mux;
    mux.watch_remote_ref(ref);
    mux.start();
    const auto r = theia::runtime::call<Reply>(ref, q, /*act=*/0, /*timeout_ms=*/8000);
    mux.stop();
    if (r.tag != theia::runtime::CallTag::Reply) return false;
    out = r.reply;
    return true;
}

template <typename Request>
bool answer(const Request& q, UcmAnswer& out) {
    system_services_ucm_UcmReply r = system_services_ucm_UcmReply_init_zero;
    if (!ask(q, r)) return false;
    out = {r.accepted != 0, r.reason, r.try_nr};
    return true;
}

UcmBoardRow row(const system_services_ucm_BoardStatus& b) {
    return {b.board, b.device, b.release, b.step, b.result, b.reason, b.campaign, b.at, b.runs, b.former, b.silent_s};
}

}  // namespace

struct UcmLink::Impl {
    theia::runtime::PgClient pg;
    std::mutex mu;
    SmStateSample sm;
    bool started{false};
};

UcmLink::UcmLink() : impl_(new Impl()) {}
UcmLink::~UcmLink() { stop(); delete impl_; }
UcmLink& UcmLink::instance() { static UcmLink s; return s; }

bool UcmLink::start() {
    if (impl_->started) return true;
    impl_->pg.attach("com-ucm-link-sm", /*binding=*/nullptr);
    const auto g = impl_->pg.join_raw_named(kSmStateGroup, [this](const uint8_t* p, uint16_t len) {
        system_services_sm_SmStateMsg m = system_services_sm_SmStateMsg_init_zero;
        pb_istream_t is = pb_istream_from_buffer(p, len);
        if (!pb_decode(&is, system_services_sm_SmStateMsg_fields, &m)) return;
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->sm = {static_cast<uint32_t>(m.state), m.ts_ns, true};
    });
    return impl_->started = g.ok;
}

void UcmLink::stop() {
    if (!impl_->started) return;
    impl_->pg.shutdown();
    impl_->started = false;
}

bool UcmLink::begin(const std::string& name, const std::vector<UcmPartRow>& parts, UcmAnswer& out) {
    system_services_ucm_StartRequest q = system_services_ucm_StartRequest_init_zero;
    constexpr size_t kMost = sizeof q.parts / sizeof q.parts[0];
    if (parts.size() > kMost) { out = {false, "more than " + std::to_string(kMost) + " boards", 0}; return true; }
    if (name.size() >= sizeof q.name) { out = {false, "the name is too long", 0}; return true; }
    put(q.name, name);
    for (const auto& p : parts) {
        auto& to = q.parts[q.parts_count++];
        if (p.board.size() >= sizeof to.board || p.release.size() >= sizeof to.release) { out = {false, "a name is too long", 0}; return true; }
        put(to.board, p.board);
        put(to.release, p.release);
        put(to.device, p.device);
    }
    return answer(q, out);
}

bool UcmLink::go(const std::string& name, uint32_t try_nr, UcmAnswer& out) {
    system_services_ucm_GoRequest q = system_services_ucm_GoRequest_init_zero;
    put(q.name, name);
    q.try_nr = try_nr;
    return answer(q, out);
}

bool UcmLink::back(const std::string& name, uint32_t try_nr, const std::string& reason, UcmAnswer& out) {
    system_services_ucm_BackRequest q = system_services_ucm_BackRequest_init_zero;
    put(q.name, name);
    q.try_nr = try_nr;
    put(q.reason, reason);
    return answer(q, out);
}

bool UcmLink::campaign(UcmCampaignRow& out) {
    system_services_ucm_CampaignRequest q = system_services_ucm_CampaignRequest_init_zero;
    system_services_ucm_CampaignStatus r = system_services_ucm_CampaignStatus_init_zero;
    if (!ask(q, r)) return false;
    out = {r.valid != 0, r.name, r.reason, r.try_nr, static_cast<uint32_t>(r.state), r.opened_at, r.ends_at, {}};
    for (pb_size_t i = 0; i < r.boards_count; ++i) out.boards.push_back(row(r.boards[i]));
    return true;
}

bool UcmLink::board(const std::string& board, UcmBoardRow& out) {
    system_services_ucm_BoardRequest q = system_services_ucm_BoardRequest_init_zero;
    system_services_ucm_BoardStatus r = system_services_ucm_BoardStatus_init_zero;
    put(q.board, board);
    if (!ask(q, r)) return false;
    out = row(r);
    return true;
}

bool UcmLink::image(UcmImageRow& out) {
    system_services_ucm_ImageRequest q = system_services_ucm_ImageRequest_init_zero;
    system_services_ucm_ImageStatus r = system_services_ucm_ImageStatus_init_zero;
    if (!ask(q, r)) return false;
    out = {r.valid != 0, r.runs, r.offered, r.reason, static_cast<uint32_t>(r.step), r.checked_at, r.at};
    return true;
}

bool UcmLink::check(UcmAnswer& out) {
    system_services_ucm_CheckRequest q = system_services_ucm_CheckRequest_init_zero;
    return answer(q, out);
}

bool UcmLink::install(const std::string& release, UcmAnswer& out) {
    system_services_ucm_InstallRequest q = system_services_ucm_InstallRequest_init_zero;
    if (release.size() >= sizeof q.release) { out = {false, "not a release's name", 0}; return true; }
    put(q.release, release);
    return answer(q, out);
}

SmStateSample UcmLink::sm_state() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->sm;
}

}  // namespace services_com
