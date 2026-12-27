// One board's own image on a person's word: the folder read, what may be asked, and the ask written whole.
#include "impl/image.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

using namespace ara::ucm::image;

static int failed = 0;
#define CHECK(x, what) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, what); ++failed; } } while (0)

static bool has(const std::string& s, const char* w) { return s.find(w) != std::string::npos; }
static void put(const std::string& file, const std::string& text) { std::ofstream(file) << text; }
static std::string got(const std::string& file) {
    std::ifstream in(file);
    std::string all((std::istreambuf_iterator<char>(in)), {});
    return all;
}

int main() {
    const char* t = std::getenv("TEST_TMPDIR");
    std::string root = std::string(t && *t ? t : "/tmp") + "/ucm-image-XXXXXX";
    if (!::mkdtemp(root.data())) { std::puts("FAIL: no temporary folder"); return 1; }
    const std::string dir = root + "/upd";
    const int64_t now = 1'800'000'000;

    // no door
    CHECK(!read("").valid, "no folder named: no door");
    CHECK(!read(dir, ::getuid()).valid, "a folder that is not there: no door");
    CHECK(has(refuse_check(read(dir, ::getuid()), now), "no update a person starts"), "check refused without a door");
    CHECK(has(refuse_install(read(dir, ::getuid()), "app-2", now, false, false, false), "no update a person starts"), "install refused without a door");

    ::mkdir(dir.c_str(), 0770);
    // an empty folder: nothing heard yet, a check may go
    Seen s = read(dir, ::getuid());
    CHECK(s.valid && s.step == 0 && s.offered.empty() && s.runs.empty(), "empty folder: valid, nothing known");
    CHECK(refuse_check(s, now).empty(), "empty folder: a check may go");
    CHECK(has(refuse_install(s, "app-2", now, false, false, false), "check first"), "nothing offered: no install");

    // what the board wrote
    put(dir + "/state", R"({"step": "offered", "runs": "app-1", "reason": "", "at": 1799999990})");
    put(dir + "/offer", R"({"release": "app-2", "checked_at": 1799999990})");
    s = read(dir, ::getuid());
    CHECK(s.step == kOffered && s.runs == "app-1" && s.offered == "app-2" && s.checked_at == 1799999990 && s.at == 1799999990, "state and offer read");
    CHECK(refuse_check(s, now).empty(), "offered: a check may go again");
    CHECK(refuse_install(s, "app-2", now, true, true, true).empty(), "the offered release, parked: in");
    CHECK(refuse_install(s, "app-2", now, false, false, false).empty(), "parked not needed: in");
    CHECK(has(refuse_install(s, "app-3", now, true, true, true), "not the release on offer"), "another release: refused, a person says when, not what");
    CHECK(has(refuse_install(s, "app-2", now, true, true, false), "not parked"), "not parked: refused");
    CHECK(has(refuse_install(s, "app-2", now, true, false, false), "does not answer"), "State Management silent: taken as not parked");
    CHECK(has(refuse_install(s, "", now, false, false, false), "not a release"), "an empty name");
    CHECK(has(refuse_install(s, "app-2 rm", now, false, false, false), "not a release"), "a name with a space");
    CHECK(has(refuse_install(s, "app-2\ninstall x", now, false, false, false), "not a release"), "a name with a line break");
    CHECK(has(refuse_install(s, std::string(72, 'a'), now, false, false, false), "not a release"), "a name too long for the model");
    CHECK(fit(std::string(71, 'a')), "71 is the longest");

    // under way
    for (const char* step : {"checking", "downloading", "installing"}) {
        put(dir + "/state", std::string(R"({"step": ")") + step + R"(", "runs": "app-1", "at": 1799999990})");
        s = read(dir, ::getuid());
        CHECK(busy(s, now), step);
        CHECK(has(refuse_check(s, now), "under way"), "under way: no check");
        CHECK(has(refuse_install(s, "app-2", now, false, false, false), "under way"), "under way: no install");
    }
    // a helper that died does not lock the door for ever
    put(dir + "/state", R"({"step": "checking", "at": 1799999000})");
    CHECK(!busy(read(dir, ::getuid()), now), "a check unheard of for over 120 s is over");
    put(dir + "/state", R"({"step": "installing", "at": 1799990200})");
    CHECK(busy(read(dir, ::getuid()), now), "an install of 3 h less 1000 s is believed");
    CHECK(!busy(read(dir, ::getuid()), now + 1000), "an install unheard of for 3 h is over");
    put(dir + "/state", R"({"step": "checking", "at": 1799999890})");
    CHECK(busy(read(dir, ::getuid()), now), "a check of 110 s ago is believed");
    for (const char* step : {"up_to_date", "done", "failed", "no_server", "offered", "", "nonsense"}) {
        put(dir + "/state", std::string(R"({"step": ")") + step + R"(", "at": 1799999999})");
        CHECK(!busy(read(dir, ::getuid()), now), step);
    }
    CHECK(step_of("no_server") == 8 && step_of("up_to_date") == 2 && step_of("up-to-date") == 0 && step_of("nonsense") == 0, "the steps' numbers are ImageStep's");

    // only the owner's own files are believed: another's, or a link, says nothing
    put(dir + "/state", R"({"step": "offered", "runs": "app-1", "at": 1799999990})");
    put(dir + "/offer", R"({"release": "app-2", "checked_at": 1799999990})");
    CHECK(read(dir, ::getuid()).offered == "app-2", "the owner's offer is read");
    CHECK(read(dir, ::getuid() + 1).offered.empty() && read(dir, ::getuid() + 1).step == 0, "another owner's files say nothing");
    CHECK(read(dir).valid, "the folder itself is still a door");
    ::rename((dir + "/offer").c_str(), (dir + "/offer.real").c_str());
    CHECK(::symlink((dir + "/offer.real").c_str(), (dir + "/offer").c_str()) == 0 && read(dir, ::getuid()).offered.empty(), "a link in its place says nothing");
    ::unlink((dir + "/offer").c_str());
    ::rename((dir + "/offer.real").c_str(), (dir + "/offer").c_str());

    // what is not JSON reads as nothing
    put(dir + "/state", "not json");
    put(dir + "/offer", "[1, 2]");
    s = read(dir, ::getuid());
    CHECK(s.valid && s.step == 0 && s.offered.empty(), "broken files: nothing known, no crash");

    // the ask: whole, by rename, nothing else left behind
    std::string why;
    CHECK(ask(dir, "install app-2", why) && got(dir + "/ask") == "install app-2\n", "the ask written");
    CHECK(ask(dir, "check", why) && got(dir + "/ask") == "check\n", "a second ask replaces the first");
    CHECK(::access((dir + "/.ask." + std::to_string(::getpid())).c_str(), F_OK) != 0, "no temporary file left");
    CHECK(!ask(root + "/none", "check", why) && has(why, "cannot write"), "no folder: refused, and why");

    std::printf(failed ? "%d FAILED\n" : "all image cases pass\n", failed);
    return failed ? 1 : 0;
}
