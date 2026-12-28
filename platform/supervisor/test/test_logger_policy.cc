// GetLoggerPolicy: each worker's sink as its THEIA_LOGGER says it, a log file's limit with it.
#include "stack.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

static int fails = 0;

int main() {
    const std::map<std::string, std::pair<std::string, std::string>> want = {
        // what the worker's logger says                 sink      path
        {"file:/dir;max=16M;keep=4",       {"file",   "/dir/w0.log;max=16M;keep=4"}},
        {"file:/dir/;max=16M",             {"file",   "/dir/w1.log;max=16M"}},
        {"file:/x/a.log;max=1M",           {"file",   "/x/a.log;max=1M"}},
        {"file:/x/a.log",                  {"file",   "/x/a.log"}},
        {"file:/dir",                      {"file",   "/dir/w4.log"}},
        {"stdio",                          {"stdio",  ""}},
        {"",                               {"file",   "/machine/w6.log;max=2M;keep=1"}},   // the machine's own
    };
    const char* order[] = {"file:/dir;max=16M;keep=4", "file:/dir/;max=16M", "file:/x/a.log;max=1M", "file:/x/a.log", "file:/dir", "stdio", ""};
    char dir[] = "/tmp/logger_policy.XXXXXX";
    const std::string path = std::string(::mkdtemp(dir)) + "/executor.json";
    std::string children;
    for (int i = 0; i < 7; ++i)
        children += std::string(i ? "," : "") + R"({"name":"w)" + std::to_string(i) + R"(","type":"worker","restart":"permanent","shutdown":1000,"logger":")" +
                    order[i] + R"(","start_cmd":["/bin/sleep","1000"]})";
    std::ofstream(path) << R"({"name":"root","strategy":"one_for_one","max_restarts":3,"max_seconds":5,"children":[)" << children << "]}";

    ::setenv("THEIA_LOGGER_POLICY", "file:/machine;max=2M;keep=1", 1);
    supervisor::Supervisor sup(supervisor::load_manifest(path), "/");
    std::string machine;
    const auto rows = sup.ctl_get_logger_policy(machine);
    if (rows.size() != 7 || machine != "file:/machine;max=2M;keep=1") { std::printf("FAIL %zu rows, %s\n", rows.size(), machine.c_str()); ++fails; }
    for (const auto& r : rows) {
        const auto& w = want.at(order[std::atoi(r.node.c_str() + 1)]);
        if (r.sink != w.first || r.path != w.second) {
            std::printf("FAIL %s: %s %s, want %s %s\n", r.node.c_str(), r.sink.c_str(), r.path.c_str(), w.first.c_str(), w.second.c_str());
            ++fails;
        }
    }
    std::printf(fails ? "%d FAILED\n" : "logger_policy: ok\n", fails);
    return fails ? 1 : 0;
}
