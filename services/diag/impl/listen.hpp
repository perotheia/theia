// listen.hpp — "IPv4:port" as an address to bind. In-process + header-only, so that it is unit-testable.
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstdint>
#include <string>

namespace ara::diag {

// false for anything else: an empty address, a name, a port of 0 or above 65535. Never "everywhere" by mistake.
inline bool parse_listen(const std::string& s, sockaddr_in& out) {
    const size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon + 1 == s.size() || s.size() - colon > 6) return false;
    uint32_t port = 0;
    for (size_t i = colon + 1; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        port = port * 10 + uint32_t(s[i] - '0');
    }
    if (port == 0 || port > 65535) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    if (::inet_pton(AF_INET, s.substr(0, colon).c_str(), &a.sin_addr) != 1) return false;
    out = a;
    return true;
}

}  // namespace ara::diag
