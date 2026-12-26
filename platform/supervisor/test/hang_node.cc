// A supervised child for test_watchdog: a real node with a real heartbeat, and a
// main like the generated one (SIGTERM ends it by node.stop(), which waits for the
// handler). `hang_node MODE LIMIT_MS [BEAT_MS]`; 1 s after its start it goes
//   hang   into a handler that never returns
//   slow   into a handler of 5 s
//   stop   to SIGSTOP: the whole process stands still
//   calm…  nowhere: it beats
#include "GenServer.hh"
#include "HeartbeatPublisher.hh"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace rt = theia::runtime;
static std::atomic<bool> g_running{true};

struct State {};
struct HangNode : rt::GenServer<HangNode, State> {
    static constexpr const char* kNodeName = "hang_node";
    void handle_info(const char* info, State&) {
        for (int i = 0; std::strcmp(info, "slow") != 0 || i < 50; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::printf("%s returned pid=%d\n", info, ::getpid());
        std::fflush(stdout);
    }
    void terminate(const char*, State&) noexcept {}
};

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    std::signal(SIGTERM, [](int) { g_running = false; });
    std::printf("%s started pid=%d\n", argv[1], ::getpid());
    std::fflush(stdout);
    HangNode node;
    node.start();
    rt::HeartbeatPublisher hb(argv[1]);
    hb.watch_handler([&node] { return node.handler_busy_ms(); },
                     static_cast<uint32_t>(std::atoi(argv[2])));
    if (!hb.open()) return 3;
    hb.start(argc > 3 ? std::atoi(argv[3]) : 200);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (std::strcmp(argv[1], "stop") == 0) ::raise(SIGSTOP);
    else if (std::strncmp(argv[1], "calm", 4) != 0) rt::post_info(node, argv[1]);
    while (g_running) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    node.stop("signal");
    return 0;
}
