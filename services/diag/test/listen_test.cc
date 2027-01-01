// What diag's DoIP server binds: the address named, and nothing for what is not one.
#include "impl/listen.hpp"

#include <cstdio>

int main() {
    int bad = 0;
    const auto check = [&](bool ok, const char* what) { if (!ok) { ++bad; std::printf("FAIL %s\n", what); } };
    sockaddr_in a{};
    check(ara::diag::parse_listen("127.0.0.1:13400", a) && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && a.sin_port == htons(13400), "loopback");
    check(ara::diag::parse_listen("192.0.2.7:1", a) && ntohl(a.sin_addr.s_addr) == 0xC0000207u && a.sin_port == htons(1), "an address");
    check(ara::diag::parse_listen("0.0.0.0:65535", a) && a.sin_addr.s_addr == htonl(INADDR_ANY), "everywhere, by its name");
    for (const char* s : {"", ":", "13400", ":13400", "127.0.0.1", "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:65536", "127.0.0.1:134000",
                          "127.0.0.1:13x", "127.0.0.1:-1", "127.0.0.1: 1", "localhost:13400", "127.0.0:13400", "[::1]:13400", "* :13400"}) {
        sockaddr_in b{};
        check(!ara::diag::parse_listen(s, b) && b.sin_family == 0, s);
    }
    std::printf(bad ? "%d FAILED\n" : "all right\n", bad);
    return bad ? 1 : 0;
}
