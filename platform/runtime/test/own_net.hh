// A TIPC name table of this test's own: parallel tests, and a stack that runs on this host,
// use the same addresses. Without user namespaces it says so and uses the host's.
#pragma once
#include <linux/tipc.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstdint>

inline int checks = 0, bad = 0;
#define CHECK(ok, ...) do { ++checks; if (!(ok)) { ++bad; std::printf("FAIL %s:%d ", __FILE__, __LINE__); \
    std::printf(__VA_ARGS__); std::puts(""); } } while (0)

inline int done() { std::printf("%d checks, %d failed\n", checks, bad); return bad ? 1 : 0; }

inline void own_net() {
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) std::puts("note: no network namespace of my own");
    const int s = ::socket(AF_TIPC, SOCK_SEQPACKET, 0);
    if (s >= 0) { ::close(s); return; }
    std::puts("SKIPPED: no TIPC on this host");
    std::exit(std::getenv("THEIA_REQUIRE_TIPC") ? 1 : 0);
}

// How often {type, instance} is published now (the kernel's own answer).
inline int published(uint32_t type, uint32_t instance) {
    const int s = ::socket(AF_TIPC, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_tipc top{};
    top.family = AF_TIPC; top.addrtype = TIPC_ADDR_NAME;
    top.addr.name.name.type = TIPC_TOP_SRV; top.addr.name.name.instance = TIPC_TOP_SRV;
    if (::connect(s, reinterpret_cast<sockaddr*>(&top), sizeof top) != 0) { ::close(s); return -1; }
    tipc_subscr q{};
    q.seq = {type, instance, instance}; q.timeout = 0; q.filter = TIPC_SUB_PORTS;
    if (::send(s, &q, sizeof q, 0) != sizeof q) { ::close(s); return -1; }
    int n = 0;
    for (tipc_event e{}; ::recv(s, &e, sizeof e, 0) == sizeof e && e.event == TIPC_PUBLISHED;) ++n;
    ::close(s);
    return n;
}
