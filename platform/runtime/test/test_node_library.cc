// argv: a node library of this runtime; of one with a field more; of one with a function more;
// one without a note; then the runtime's archive(s).
#include "GenServer.hh"
#include "Logger.hh"
#include "NodeLibrary.hh"
#include "NodeRef.hh"
#include "TimerService.hh"
#include "TipcMux.hh"
#include "test_codecs.hh"
#include "own_net.hh"
#include <dirent.h>
#include <dlfcn.h>
#include <cstring>
#include <fstream>
namespace rt = theia::runtime;
using Get = platform_runtime_test_Get;
using GetReply = platform_runtime_test_GetReply;
constexpr uint32_t T = 0xE0020020u;
struct Peer { static constexpr const char* kNodeName = "late_lib"; };
struct St {};
struct Holder : rt::GenServer<Holder, St> { static constexpr const char* kNodeName = "holder"; };

static bool mapped(const std::string& path) {
    const std::string leaf = path.substr(path.rfind('/') + 1);
    std::ifstream f("/proc/self/maps");
    for (std::string l; std::getline(f, l);) if (l.find(leaf) != std::string::npos) return true;
    return false;
}
static int entries(const char* dir) {
    int n = 0; DIR* d = ::opendir(dir);
    while (::readdir(d)) ++n;
    ::closedir(d); return n;
}
static int ask(uint32_t instance) {
    rt::RemoteRef<Peer, T, 0> r;
    if (!r.connect_instance(instance, 500)) return -1;
    auto a = rt::call<GetReply>(r, Get{}, 0, 1000);
    return a.tag == rt::CallTag::Reply ? a.reply.value : -2;
}

// This process exports every symbol of the runtime, also those it does not use itself: a static
// link drops what nobody refers to, and a library would miss it.
static void exports_all(int n, char** files) {
    std::string archive;
    for (int i = 0; i < n; ++i) if (std::string(files[i]).find(".a") != std::string::npos) archive = files[i];
    CHECK(!archive.empty(), "no archive of the runtime among %d files", n);
    FILE* p = ::popen(("nm --defined-only " + archive + " 2>/dev/null").c_str(), "r");
    char line[4096], name[4000], type; int seen = 0;
    while (std::fgets(line, sizeof line, p)) {
        if (std::sscanf(line, "%*x %c %3999s", &type, name) != 2 || !std::strchr("TDBR", type)) continue;
        ++seen;
        CHECK(::dlsym(RTLD_DEFAULT, name), "not exported: %s", name);
    }
    ::pclose(p);
    CHECK(seen > 50, "only %d symbols in %s", seen, archive.c_str());
    std::printf("%d symbols of the runtime are exported\n", seen);
}

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    own_net();
    const std::string same = argv[1], field = argv[2], function = argv[3], nonote = argv[4];
    rt::TimerService timers; rt::set_process_timers(&timers);
    rt::TipcMux mux; rt::set_process_mux(&mux); mux.start();
    exports_all(argc - 5, argv + 5);
    int counter = 0;
    std::string why;

    rt::LibraryIds ids;
    CHECK(rt::read_library_ids(same, ids, why), "%s", why.c_str());
    CHECK(ids.runtime == rt::runtime_id() && ids.consumer == "qt-6.5", "ids '%s' '%s'", ids.runtime.c_str(), ids.consumer.c_str());
    std::printf("runtime %s\n", rt::runtime_id());

    // Refused before any of its code runs, with both ids in the line.
    for (const auto& lib : {field, function}) {
        why.clear();
        CHECK(!rt::NodeLibrary::open(lib, 0, &counter, "", why), "%s was loaded", lib.c_str());
        rt::LibraryIds other; std::string w;
        CHECK(rt::read_library_ids(lib, other, w) && other.runtime != rt::runtime_id(), "the other runtime has the same id");
        CHECK(why.find(other.runtime) != std::string::npos && why.find(rt::runtime_id()) != std::string::npos, "the reason: %s", why.c_str());
    }
    CHECK(!rt::NodeLibrary::open(same, 0, &counter, "qt-6.6", why) && why.find("qt-6.5") != std::string::npos, "consumer: %s", why.c_str());
    CHECK(!rt::NodeLibrary::open(nonote, 0, &counter, "", why), "without a note: loaded");
    CHECK(!rt::NodeLibrary::open(argv[0], 0, &counter, "", why), "this program: loaded");
    CHECK(!rt::NodeLibrary::open("/etc/passwd", 0, &counter, "", why), "a text file: loaded");
    CHECK(!rt::NodeLibrary::open("/nonexistent", 0, &counter, "", why), "a missing file: loaded");
    CHECK(!std::getenv("LATE_LIB_RAN"), "code of a refused library ran");
    CHECK(published(T, 0) == 0, "a refused library has an address");

    int threads = 0, files = 0;
    for (int i = 0; i < 200; ++i) {
        auto l = rt::NodeLibrary::open(same, 5, &counter, "qt-6.5", why);
        CHECK(l, "round %d: %s", i, why.c_str());
        if (!l) break;
        CHECK(l->user() == &counter, "user()");
        CHECK(ask(5) == i + 1, "round %d: the node does not answer", i);
        l.reset();
        if (i == 1) { threads = entries("/proc/self/task"); files = entries("/proc/self/fd"); }
    }
    ::usleep(50000);
    CHECK(counter == 200 && !mapped(same), "counter %d, still mapped: %d", counter, mapped(same));
    CHECK(published(T, 5) == 0, "address left");
    CHECK(entries("/proc/self/task") == threads && entries("/proc/self/fd") == files, "threads %d of %d, files %d of %d",
          entries("/proc/self/task"), threads, entries("/proc/self/fd"), files);

    {   // two at once from one file, and a second holder (Qt, for its QML)
        void* second = ::dlopen(same.c_str(), RTLD_NOW | RTLD_LOCAL);
        CHECK(second, "%s", ::dlerror());
        const int t0 = entries("/proc/self/task");
        auto a = rt::NodeLibrary::open(same, 1, &counter, "", why);
        auto b = rt::NodeLibrary::open(same, 2, &counter, "", why);
        CHECK(a && b && ask(1) > 0 && ask(2) > 0, "two instances");
        a.reset();
        CHECK(ask(2) > 0 && published(T, 1) == 0, "the other one still answers");
        b.reset();
        CHECK(mapped(same) && published(T, 2) == 0 && entries("/proc/self/task") == t0, "the node is gone, the file is held");
        ::dlclose(second);
        CHECK(!mapped(same), "the last holder let go");
    }
    {   // its address is taken
        Holder h; auto* hb = mux.add_node(h, T, 9); h.start();
        CHECK(mux.open(hb), "holder");
        CHECK(!rt::NodeLibrary::open(same, 9, &counter, "", why) && why.find("could not be bound") != std::string::npos, "taken: %s", why.c_str());
        CHECK(!mapped(same) && published(T, 9) == 1, "the first one is undisturbed");
        auto u = mux.unbind(hb); h.stop();
    }
    mux.stop();
    rt::set_process_timers(nullptr);
    return done();
}
