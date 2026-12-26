// The VPN's own shell feature stays off (security model, rule H7).
//
// nm joins the VPN with one command, vpn_up_command() (impl/nm_backend.hpp). The VPN offers a shell
// server of its own, switched on per board by a flag of that command. A production board has no remote
// hand but the ones the model names, so the command never carries that flag, with or without a key.

#include "impl/nm_backend.hpp"

#include <cstdio>
#include <string>

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    std::fprintf(stderr, __VA_ARGS__); std::fprintf(stderr, "\n"); ++failures; } } while (0)

int main() {
    for (const std::string key : {std::string(), std::string("made-up-join-key")}) {
        const std::string cmd = ara::nm::vpn_up_command(key);
        CHECK(cmd.rfind("tailscale up ", 0) == 0, "not the join command: %s", cmd.c_str());
        CHECK(cmd.find("--ssh") == std::string::npos, "the VPN's shell feature is switched on: %s", cmd.c_str());
        CHECK(cmd.find("--accept-routes=false") != std::string::npos, "routes accepted: %s", cmd.c_str());
        CHECK(cmd.find("--accept-dns=false") != std::string::npos, "DNS accepted: %s", cmd.c_str());
        CHECK(key.empty() == (cmd.find("--authkey") == std::string::npos), "the key's flag: %s", cmd.c_str());
    }
    std::fprintf(stderr, "nm-vpn-up-command: %s\n", failures ? "FAILED" : "OK");
    return failures ? 1 : 0;
}
