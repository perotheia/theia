// Who starts first does not matter: a join or a watch made while no supervisor is there stands as soon as one is, and
// again when another one takes its place, whose registry begins empty and gives other addresses. Each member is one member.
#include <poll.h>
#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "PgClient.hh"
#include "own_net.hh"
#include "test_codecs.hh"

namespace rt = ::theia::runtime;
using Pg = rt::PgClient;
using Inc = platform_runtime_test_Inc;
using Feed = platform_runtime_test_CFeed;
using Clock = std::chrono::steady_clock;

namespace {

void put(std::string& o, uint32_t field, uint64_t v) {
    o.push_back(char(field << 3));
    for (; v >= 0x80; v >>= 7) o.push_back(char(v | 0x80));
    o.push_back(char(v));
}
// The strings and numbers of one flat message.
void parse(const std::string& b, std::map<uint32_t, std::string>& text, std::map<uint32_t, uint64_t>& number) {
    size_t i = 0;
    auto varint = [&] { uint64_t v = 0; for (int s = 0; i < b.size(); s += 7) { const uint8_t c = b[i++]; v |= uint64_t(c & 0x7f) << s; if (!(c & 0x80)) break; } return v; };
    while (i < b.size()) {
        const uint64_t key = varint();
        if ((key & 7) == 2) { const uint64_t n = varint(); text[key >> 3] = b.substr(i, n); i += n; }
        else number[key >> 3] = varint();
    }
}

// The registry as the supervisor has it: types and instances in the order in which they are asked for.
class Registry {
public:
    struct Group { uint32_t type; uint32_t next{0}; std::map<uint32_t, std::string> members; std::set<std::pair<uint32_t, uint32_t>> watchers; };

    Registry(uint32_t first_type, bool silent = false) : type_(first_type), silent_(silent) {
        listen_ = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        sockaddr_tipc a{}; a.family = AF_TIPC; a.addrtype = TIPC_ADDR_NAME; a.scope = TIPC_CLUSTER_SCOPE;
        a.addr.name.name = {Pg::kSupTipcType, 0};
        CHECK(::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && ::listen(listen_, 16) == 0, "bind");
        thread_ = std::thread([this] { run(); });
    }
    ~Registry() { stop_ = true; thread_.join(); }

    size_t members(const char* g) { std::lock_guard<std::mutex> l(m_); return groups_.count(g) ? groups_.at(g).members.size() : 0; }
    size_t watchers(const char* g) { std::lock_guard<std::mutex> l(m_); return groups_.count(g) ? groups_.at(g).watchers.size() : 0; }
    std::atomic<int> asked{0};

private:
    std::string membership(const std::string& name) {
        auto& g = groups_.at(name);
        std::string o;
        o.push_back(2 << 3 | 2); o.push_back(char(name.size())); o += name;
        put(o, 3, g.type);
        for (auto& [i, who] : g.members) { std::string m; put(m, 1, g.type); put(m, 2, i); o.push_back(4 << 3 | 2); o.push_back(char(m.size())); o += m; }
        return o;
    }
    static std::string frame(uint16_t sid, const std::string& body) {
        rt::TheiaMsgHeader h{}; h.proto_len = uint16_t(body.size()); h.rpc.service_id = sid;
        return std::string(reinterpret_cast<char*>(&h), sizeof h) + body;
    }
    void tell(const std::string& name) {
        for (auto [t, i] : groups_.at(name).watchers) {
            const int s = ::socket(AF_TIPC, SOCK_RDM, 0);
            sockaddr_tipc a{}; a.family = AF_TIPC; a.addrtype = TIPC_ADDR_NAME; a.scope = TIPC_CLUSTER_SCOPE; a.addr.name.name = {t, i};
            const auto f = frame(Pg::kMembershipSid, membership(name));
            ::sendto(s, f.data(), f.size(), MSG_DONTWAIT, reinterpret_cast<sockaddr*>(&a), sizeof a); ::close(s);
        }
    }
    std::string answer(uint16_t sid, const std::string& body) {
        std::map<uint32_t, std::string> t; std::map<uint32_t, uint64_t> n; parse(body, t, n);
        const std::string name = sid == Pg::kJoinSid ? t[3] : t[2];
        std::lock_guard<std::mutex> l(m_);
        auto& g = groups_.try_emplace(name, Group{type_, 0, {}, {}}).first->second;
        if (g.type == type_) ++type_;
        std::string o;
        if (sid == Pg::kJoinSid) {
            uint32_t i = 0;
            // As the supervisor does (ctl_pg_join): a node that is a member already keeps its place.
            auto has = std::find_if(g.members.begin(), g.members.end(), [&](auto& m) { return m.second == t[1]; });
            if (n[4] && has != g.members.end()) i = has->first;
            else if (n[4]) { i = g.next++; g.members.emplace(i, t[1]); tell(name); }
            put(o, 2, g.type); put(o, 3, i);
        } else if (sid == Pg::kLeaveSid) { g.members.erase(uint32_t(n[4])); tell(name); put(o, 1, 0); }
        else {
            const std::pair<uint32_t, uint32_t> w{uint32_t(n[3]), uint32_t(n[4])};
            if (n[5]) g.watchers.insert(w); else g.watchers.erase(w);
            o = membership(name);
        }
        return o;
    }
    void run() {
        std::vector<pollfd> p{{listen_, POLLIN, 0}};
        while (!stop_) {
            if (::poll(p.data(), p.size(), 20) <= 0) continue;
            if (p[0].revents) p.push_back({::accept(listen_, nullptr, nullptr), POLLIN, 0});
            for (size_t k = 1; k < p.size(); ++k) {
                if (!p[k].revents) continue;
                char b[1024]; const ssize_t n = ::recv(p[k].fd, b, sizeof b, MSG_DONTWAIT);
                if (n < 0 && errno == EAGAIN) continue;
                if (n < ssize_t(sizeof(rt::TheiaMsgHeader))) { ::close(p[k].fd); p.erase(p.begin() + long(k--)); continue; }
                ++asked;
                if (silent_) continue;
                rt::TheiaMsgHeader h; std::memcpy(&h, b, sizeof h);
                const auto f = frame(h.rpc.service_id, answer(h.rpc.service_id, std::string(b + sizeof h, size_t(n) - sizeof h)));
                ::send(p[k].fd, f.data(), f.size(), MSG_NOSIGNAL);
            }
        }
        for (auto& x : p) ::close(x.fd);
    }
    std::mutex m_;
    std::map<std::string, Group> groups_;
    uint32_t type_;
    bool silent_;
    int listen_{-1};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Member {
    rt::NodeBinding binding{};
    std::atomic<int> got{0};
    Pg pg;
    template <typename T> void takes() {
        rt::InboundEntry e; e.kind = rt::InboundEntry::Kind::Cast;
        e.dispatch = [this](const uint8_t*, uint16_t, int, uint32_t) { ++got; };
        binding.entries[rt::RemoteCodec<T>::service_id] = std::move(e);
    }
    explicit Member(const char* name) { pg.attach(name, &binding); }
};

template <typename F> int until(F f, int limit_ms) {
    const auto t = Clock::now();
    auto ms = [&] { return int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count()); };
    while (!f()) { if (ms() > limit_ms) return -1; ::usleep(5000); }
    return ms();
}

}  // namespace

int main() {
    own_net();
    const char *inc = rt::msg_type_name<Inc>(), *feed = rt::msg_type_name<Feed>();
    Member view("view"), other("other"), source("source");
    view.takes<Inc>(); view.takes<Feed>(); other.takes<Inc>();
    std::atomic<int> changes{0};

    // Nobody is there: each says so at once, and is kept.
    const auto t = Clock::now();
    CHECK(!view.pg.join<Inc>().ok && !other.pg.join<Inc>().ok && !view.pg.join<Feed>().ok, "a join without a supervisor said ok");
    CHECK(!source.pg.watch<Inc>(0, 0, [&] { ++changes; }).ok, "a watch without a supervisor said ok");
    CHECK(Clock::now() - t < std::chrono::seconds(1), "to ask nobody took long");
    CHECK(!other.pg.join<Feed>().ok, "ok"); other.pg.leave<Feed>();          // no longer wanted when one comes
    ::usleep(5000000);

    auto both = [&](Registry& r) { return r.members(inc) == 2 && r.members(feed) == 1 && source.pg.members<Inc>().size() == 2; };
    auto heard = [&](const char* when) {
        view.got = other.got = 0;
        Inc m{};
        source.pg.encode_broadcast_members<Inc>(m);
        CHECK(until([&] { return view.got == 1 && other.got == 1; }, 1000) >= 0, "%s: heard %d and %d times", when, view.got.load(), other.got.load());
        ::usleep(50000);
        CHECK(view.got == 1 && other.got == 1, "%s: heard twice", when);
    };
    uint32_t before = 0;
    {
        Registry r(0x80030010u);
        const int took = until([&] { return both(r); }, 3000);
        CHECK(took >= 0, "5 s late: members %zu %zu, watched %zu", r.members(inc), r.members(feed), source.pg.members<Inc>().size());
        std::printf("a supervisor 5 s late: all stand after %d ms\n", took);
        CHECK(changes > 0, "the watcher was not told");
        heard("late");
        const auto again = view.pg.join<Inc>();                              // one who asks again by himself is no second member
        CHECK(again.ok && again.type >= 0x80030010u && r.members(inc) == 2, "asked again: %zu members", r.members(inc));
        ::usleep(1500000);
        CHECK(both(r) && r.watchers(inc) == 1, "not one member each: %zu %zu", r.members(inc), r.members(feed));
        const int n = r.asked; ::usleep(1200000);
        CHECK(r.asked == n, "%d questions with nothing open", r.asked - n);
        before = again.type;
    }
    ::usleep(300000);
    for (int round = 0; round < 3; ++round) {                                // another one, whose types are others
        Registry r(0x80030020u + 0x10u * uint32_t(round));
        const int took = until([&] { return both(r); }, 3000);
        CHECK(took >= 0, "started anew: members %zu %zu, watched %zu", r.members(inc), r.members(feed), source.pg.members<Inc>().size());
        std::printf("a supervisor started anew: all stand after %d ms\n", took);
        heard("anew");
        ::usleep(1200000);
        CHECK(both(r), "anew: not one member each");
        CHECK(published(before, 0) == 0, "the address that the former one gave is still held");
        if (round == 2) {
            view.pg.leave<Inc>();
            CHECK(until([&] { return r.members(inc) == 1; }, 500) >= 0, "leave");
        }
    }
    {   // one that takes calls and says nothing, then a good one
        Member m("late"); m.takes<Inc>();
        { Registry r(0x80030070u, true); CHECK(!m.pg.join<Inc>().ok && r.asked > 0, "a silent supervisor said ok"); }
        Registry r(0x80030080u);
        CHECK(until([&] { return r.members(inc) == 2; }, 6000) >= 0, "after a silent one: %zu members", r.members(inc));   // and `other`
        ::usleep(300000);
        CHECK(r.members(inc) == 2, "the one that left came back, or one is there twice");
        const auto s = Clock::now(); m.pg.leave_all();
        CHECK(Clock::now() - s < std::chrono::seconds(1) && r.members(inc) == 1, "leave_all");
    }
    return done();
}
