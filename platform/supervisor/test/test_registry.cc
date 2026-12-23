// Registry: a trace or log-level push must go where the child is BOUND, which is the
// manifest's instance + the machine index (runtime.cpp puts the same into --tipc).
#include "registry.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

int main() {
    const char* t = std::getenv("TEST_TMPDIR");
    const std::string path = std::string(t ? t : "/tmp") + "/registry_executor.json";
    std::ofstream(path)
        << R"({"name":"root","machine":"m","strategy":"one_for_one","children":[)"
        << R"({"name":"w","type":"worker","start_cmd":["bin/w"],"nodes":[)"
        << R"({"name":"a","reporting":true,"tipc_type":"0x80010001","tipc_instance":"0"},)"
        << R"({"name":"b","reporting":true,"tipc_type":"0x80010002","tipc_instance":"2"}]}]})";
    int bad = 0;
    for (unsigned n : {0u, 7u}) {
        if (n) ::setenv("THEIA_MACHINE_INSTANCE", std::to_string(n).c_str(), 1);
        else ::unsetenv("THEIA_MACHINE_INSTANCE");
        supervisor::Registry r(supervisor::Manifest(path).root());
        const auto w = r.resolve("w"), b = r.resolve("b");
        const bool ok = w.ok && b.ok && w.instance == n && b.instance == n + 2 &&
                        w.type == 0x80010001u && !r.resolve("nobody").ok;
        std::printf("%s - machine %u: w at %u, b at %u\n", ok ? "ok  " : "FAIL", n, w.instance, b.instance);
        bad += !ok;
    }
    return bad;
}
