// EtcdStore impl — the ONLY TU that includes etcd-cpp-apiv3. Wraps
// etcd::SyncClient + etcd::Watcher behind the abstract Store (etcd_store.hpp).

#include "etcd_store.hpp"

#include <etcd/SyncClient.hpp>
#include <etcd/Watcher.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <etcd/Response.hpp>
#include <etcd/Value.hpp>

#include <memory>
#include <string>

namespace ara::per {

namespace {

// /theia/config/ for the default stack, /theia/i<N>/config/ for an isolated
// one (etcd_store.hpp).
std::string key_for(const std::string& node) { return config_prefix() + node; }

// node name from a full key (strip the prefix); "" if it doesn't match.
std::string node_from_key(const std::string& key) {
    const std::string& p = config_prefix();
    if (key.compare(0, p.size(), p) != 0) return "";
    return key.substr(p.size());
}

// Pack digest + config bytes into one opaque etcd value: "<digest>\0<bytes>".
std::string pack(const std::string& digest, const std::string& config) {
    std::string v;
    v.reserve(digest.size() + 1 + config.size());
    v.append(digest);
    v.push_back('\0');
    v.append(config);
    return v;
}

// Split a packed value back into (digest, config). A value with no NUL is
// treated as all-config / empty-digest (defensive).
void unpack(const std::string& v, std::string& digest, std::string& config) {
    auto nul = v.find('\0');
    if (nul == std::string::npos) { digest.clear(); config = v; return; }
    digest = v.substr(0, nul);
    config = v.substr(nul + 1);
}

class EtcdStore : public Store {
public:
    explicit EtcdStore(const std::string& endpoint)
        : client_("http://" + endpoint) {}

    StoreValue get(const std::string& node) override {
        StoreValue out;
        auto resp = client_.get(key_for(node));
        if (!resp.is_ok()) {
            out.available = resp.error_code() == etcdv3::ERROR_KEY_NOT_FOUND;
            return out;
        }
        out.found = true;
        unpack(resp.value().as_string(), out.digest, out.config);
        out.mod_rev = resp.value().modified_index();
        return out;
    }

    int64_t put(const std::string& node, const std::string& config,
                const std::string& digest, int64_t expect_rev) override {
        const std::string k = key_for(node);
        const std::string v = pack(digest, config);
        // The resulting revision is the RESPONSE header revision (resp.index()),
        // not value().modified_index() — the latter is only populated for a get,
        // and is 0 after a put, which would look like a CAS failure.
        if (expect_rev != 0) {
            // CAS: only write if the current mod revision matches expect_rev.
            auto resp = client_.modify_if(k, v, expect_rev);
            if (!resp.is_ok())
                return resp.error_code() == etcdv3::ERROR_COMPARE_FAILED ||
                       resp.error_code() == etcdv3::ERROR_KEY_NOT_FOUND
                           ? 0 : kUnavailable;
            return resp.index();
        }
        auto resp = client_.put(k, v);
        if (!resp.is_ok()) return kUnavailable;
        return resp.index();
    }

    ~EtcdStore() override {
        {
            std::lock_guard<std::mutex> lk(sync_->mu);
            sync_->stop = true;
        }
        sync_->cv.notify_all();
        if (watch_thread_.joinable()) watch_thread_.join();
        watcher_.reset();
    }

    void watch_prefix(std::function<void(const WatchEvent&)> cb,
                      std::function<void(bool)> on_state) override {
        cb_ = std::move(cb);
        on_state_ = std::move(on_state);
        watching_ = true;
        // First attempt here, so that with etcd up the watch is open when this
        // returns. Its keys are only recorded: nothing changed under anyone yet.
        const bool up = open_watch() && catch_up(/*emit=*/false);
        on_state_(up);
        watch_thread_ = std::thread([this, up] { watch_loop(up); });
    }

    bool is_watched() const override { return watching_; }

    bool scan(std::vector<std::pair<std::string, StoreValue>>& out) override {
        return list(out);
    }

private:
    static constexpr std::chrono::seconds kRetry{1};

    // Shared with the library's wait callback, which runs on a detached thread
    // and can outlive the store.
    struct WatchSync {
        std::mutex mu;
        std::condition_variable cv;
        bool stop = false;
        uint64_t opened = 0;   // number of the current watch
        uint64_t ended = 0;    // number of the last watch that ended
    };

    // The directory under the prefix. False when etcd did not answer.
    bool list(std::vector<std::pair<std::string, StoreValue>>& out) {
        auto resp = client_.ls(config_prefix());
        if (!resp.is_ok()) return resp.error_code() == etcdv3::ERROR_KEY_NOT_FOUND;
        const auto& keys = resp.keys();
        const auto& vals = resp.values();
        for (std::size_t i = 0; i < keys.size() && i < vals.size(); ++i) {
            std::string node = node_from_key(keys[i]);
            if (node.empty()) continue;
            StoreValue v;
            v.found = true;
            unpack(vals[i].as_string(), v.digest, v.config);
            v.mod_rev = vals[i].modified_index();
            out.emplace_back(std::move(node), std::move(v));
        }
        return true;
    }

    // Open the recursive watch over the config prefix. The library reports an
    // etcd that is away differently by version: 0.2.x throws from the
    // constructor, 0.15.x returns a watch that has already ended. So ask etcd
    // first, take the exception for "away", and let the wait callback report a
    // watch that ends, at once or later.
    bool open_watch() {
        std::vector<std::pair<std::string, StoreValue>> ignored;
        if (!list(ignored)) return false;
        uint64_t n;
        {
            std::lock_guard<std::mutex> lk(sync_->mu);
            n = ++sync_->opened;
        }
        auto sync = sync_;
        try {
            watcher_ = std::make_unique<etcd::Watcher>(
                client_, config_prefix(),
                [this](etcd::Response resp) { on_watch(resp); },
                [sync, n](bool /*cancelled*/) {
                    std::lock_guard<std::mutex> lk(sync->mu);
                    sync->ended = std::max(sync->ended, n);
                    sync->cv.notify_all();
                },
                /*recursive=*/true);
        } catch (const std::exception&) {
            watcher_.reset();
            return false;
        }
        return true;
    }

    // Compare what etcd holds with the revisions last seen; emit the differences
    // (a revision may also be LOWER: etcd restored from a backup). Called after
    // the watch is open, so a change in between is seen at least once.
    bool catch_up(bool emit) {
        std::vector<std::pair<std::string, StoreValue>> now;
        if (!list(now)) return false;
        for (auto& [node, v] : now) {
            {
                std::lock_guard<std::mutex> lk(seen_mu_);
                int64_t& rev = seen_[node];
                if (rev == v.mod_rev) continue;
                rev = v.mod_rev;
            }
            if (!emit) continue;
            WatchEvent we;
            we.target_node = node;
            we.cur = v;
            cb_(we);
        }
        return true;
    }

    // Keeps the watch open for the life of the store.
    void watch_loop(bool up) {
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(sync_->mu);
                if (up) {
                    sync_->cv.wait(lk, [this] {
                        return sync_->stop || sync_->ended >= sync_->opened; });
                } else {
                    sync_->cv.wait_for(lk, kRetry, [this] { return sync_->stop; });
                }
                if (sync_->stop) return;
            }
            if (up) {
                up = false;
                on_state_(false);
                continue;          // wait kRetry before the next attempt
            }
            watcher_.reset();      // joins the ended watch
            if (open_watch() && catch_up(/*emit=*/true)) {
                up = true;
                on_state_(true);
            }
        }
    }

    void on_watch(const etcd::Response& resp) {
        if (!cb_) return;
        for (const auto& ev : resp.events()) {
            WatchEvent we;
            we.target_node = node_from_key(ev.kv().key());
            if (we.target_node.empty()) continue;
            {
                std::lock_guard<std::mutex> lk(seen_mu_);
                seen_[we.target_node] = ev.kv().modified_index();
            }
            // current value
            we.cur.found = true;
            unpack(ev.kv().as_string(), we.cur.digest, we.cur.config);
            we.cur.mod_rev = ev.kv().modified_index();
            // previous value (absent on first put)
            if (ev.has_prev_kv()) {
                we.prev.found = true;
                unpack(ev.prev_kv().as_string(), we.prev.digest, we.prev.config);
                we.prev.mod_rev = ev.prev_kv().modified_index();
            }
            cb_(we);
        }
    }

    etcd::SyncClient client_;
    std::unique_ptr<etcd::Watcher> watcher_;
    std::function<void(const WatchEvent&)> cb_;
    std::function<void(bool)> on_state_;
    bool watching_ = false;
    std::mutex seen_mu_;
    std::unordered_map<std::string, int64_t> seen_;   // node -> last mod revision
    std::shared_ptr<WatchSync> sync_ = std::make_shared<WatchSync>();
    std::thread watch_thread_;
};

}  // namespace

std::unique_ptr<Store> make_etcd_store(const std::string& endpoint) {
    try {
        return std::make_unique<EtcdStore>(endpoint);
    } catch (...) {
        return nullptr;
    }
}

}  // namespace ara::per
