// Configuration Package values (impl/config_seed.hpp).
//
//   test_config_seed                 the file checks
//   test_config_seed live <file>     store <file> twice through a running per:
//                                    the second pass must store nothing
#include "impl/config_seed.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace theia::migrate;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static bool load(const std::string& text, std::vector<ConfigSeed>* out, std::string* err) {
    const char* dir = std::getenv("TEST_TMPDIR");
    const std::string path = std::string(dir ? dir : "/tmp") + "/seed.json";
    std::ofstream(path) << text;
    out->clear();
    err->clear();
    return load_config_seeds(path, out, err);
}

int main(int argc, char** argv) {
    std::vector<ConfigSeed> s;
    std::string err;
    if (argc == 3) {
        unsigned first = 0, second = 0;
        CHECK(load_config_seeds(argv[2], &s, &err));
        CHECK(per_seed_configs(s, &first, &err));
        CHECK(per_seed_configs(s, &second, &err));
        std::printf("%zu nodes: %u stored, then %u %s\n", s.size(), first, second, err.c_str());
        CHECK(second == 0);
        return failures != 0;
    }
    CHECK(load(R"({"configs":{"a":{"digest":"cfg_1","encoded":"0801ff"},"b":{"digest":"cfg_2","encoded":""}}})", &s, &err));
    CHECK(s.size() == 2 && s[0].node == "a" && s[0].digest == "cfg_1");
    CHECK(s.size() == 2 && s[0].bytes == std::string("\x08\x01\xff", 3) && s[1].bytes.empty());
    CHECK(!load(R"({"configs":{"a":{"digest":"d","values":{}}}})", &s, &err) && err.find("older") != std::string::npos);
    CHECK(!load(R"({"configs":{"a":{"digest":"d","encoded":"0g"}}})", &s, &err));
    CHECK(!load(R"({"configs":{"a":{"digest":"d","encoded":"080"}}})", &s, &err));
    CHECK(!load(R"({"configs":{"a":{"digest":"d","encoded":")" + std::string(2 * 4097, '0') + R"("}}})", &s, &err));
    CHECK(!load("{", &s, &err) && !err.empty());
    CHECK(!load_config_seeds("/nonexistent", &s, &err));
    std::printf(failures ? "FAILED\n" : "ok\n");
    return failures != 0;
}
