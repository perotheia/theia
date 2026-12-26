// The firewall's default allow-list does not open the configuration store (security model, rule N5).
//
// etcd (:2379) has no login: whoever reaches it writes the firewall's rules and the place keys are read
// from. It is reached on the board over loopback, which the baseline always accepts, so its port is in
// no default list. The default lives in three places that must agree, and the one a deployed board uses
// is the manifest's value (FwDaemon takes the configured value over its built-in one):
//   system/services/fw/package.art     FwConfig.dmz_tcp_ports          (the model)
//   manifest/services/manifest.py      the generated services manifest  (what a board is given)
//   services/fw/impl/FwDaemon_state.hh FwDaemonState::dmz_tcp_ports     (the built-in fallback)
// Each is read here, and the ruleset built from the default is checked for what it opens.

#include "impl/FwDaemon_state.hh"
#include "impl/fw_backend.hpp"

#include <cstdio>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); ++failures; } } while (0)

static std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// The first capture of `re` in the file at `path` ("" when the file or the line is missing).
static std::string value_in(const std::string& path, const std::string& re) {
    const std::string text = slurp(path);
    std::smatch m;
    return std::regex_search(text, m, std::regex(re)) ? m[1].str() : "";
}

static bool names_port(const std::string& csv, const std::string& port) {
    return std::regex_search(csv, std::regex("(^|[, ])" + port + "($|[, ])"));
}

int main() {
    const ara::fw::FwDaemonState built_in;
    const std::string art = value_in("system/services/fw/package.art",
                                     "string\\s+dmz_tcp_ports\\s*=\\s*\"([^\"]*)\"");
    const std::string manifest = value_in("manifest/services/manifest.py",
                                          "'dmz_tcp_ports':\\s*'([^']*)'");
    CHECK(!art.empty(), "FwConfig.dmz_tcp_ports not found in package.art");
    CHECK(!manifest.empty(), "dmz_tcp_ports not found in the services manifest");

    const struct { const char* where; std::string csv; } defaults[] = {
        {"package.art", art}, {"the services manifest", manifest}, {"FwDaemonState", built_in.dmz_tcp_ports}};
    for (const auto& d : defaults) {
        CHECK(!names_port(d.csv, "2379"), "%s opens the configuration store by default: \"%s\"",
              d.where, d.csv.c_str());
        CHECK(d.csv == "7700,7710,7711", "%s: the default list is com's three ports, got \"%s\"",
              d.where, d.csv.c_str());
    }

    // What the default opens: com's three ports and nothing else; arriving traffic is dropped otherwise.
    int rules = 0, overrides = 0, egress = 0;
    const ara::fw::FwPolicy custom{};
    const std::string rs = ara::fw::build_ruleset(manifest.empty() ? built_in.dmz_tcp_ports : manifest,
                                                  built_in.default_policy, "/nonexistent-fw.d", "",
                                                  built_in.egress_slice, "/nonexistent-cgroup", custom,
                                                  rules, overrides, egress);
    CHECK(rs.find("tcp dport { 7700, 7710, 7711 } accept") != std::string::npos,
          "the default ruleset does not open com's ports:\n%s", rs.c_str());
    CHECK(rs.find("2379") == std::string::npos, "the default ruleset names 2379:\n%s", rs.c_str());
    CHECK(rs.find("policy drop") != std::string::npos, "the default input policy is not drop:\n%s", rs.c_str());

    // A rig that is a named exception can still open it, by its own configuration.
    const std::string ex = ara::fw::build_ruleset("7700,7710,7711,2379", "drop", "/nonexistent-fw.d", "",
                                                  built_in.egress_slice, "/nonexistent-cgroup", custom,
                                                  rules, overrides, egress);
    CHECK(ex.find("tcp dport { 7700, 7710, 7711, 2379 } accept") != std::string::npos,
          "an explicit list is not honoured:\n%s", ex.c_str());

    std::fprintf(stderr, "fw-default-ports: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
