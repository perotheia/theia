// log_follow.hpp with the runtime's own logger as the writer.
#include "impl/log_follow.hpp"

#include <atomic>
#include <cstdlib>
#include <thread>

#include "Logger.hh"

using namespace theia::runtime;
static int fails = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++fails; } } while (0)

static std::string dir() {
    char d[] = "/tmp/log_follow.XXXXXX";
    return ::mkdtemp(d);
}

// Lines end in a number: each once, in order.
struct Counter {
    int last = -1, wrong = 0;
    void operator()(const std::string& l) {
        const int n = std::atoi(l.c_str() + l.rfind(' ') + 1);
        if (n != last + 1) ++wrong;
        last = n;
    }
};

int main() {
    {   // A writer in full run, over many rotations, the reader beside it.
        const std::string path = dir() + "/x.log";
        auto log = MakeLogger("file:" + path + ";max=64K;keep=20", "x");
        ara::log::LogFollower f(path);
        CHECK(f.open_at_end());
        constexpr int kLines = 40000;
        std::atomic<bool> done{false};
        std::thread w([&] { for (int i = 0; i < kLines; ++i) { log->info("line " + std::to_string(i)); if (i % 200 == 0) ::usleep(1000); } done = true; });
        Counter c;
        const auto see = [&](const std::string& l) { c(l); };
        while (!done) if (!f.drain(see)) ::usleep(200);
        w.join();
        while (f.drain(see)) {}
        CHECK(c.wrong == 0);
        CHECK(c.last == kLines - 1);
        CHECK(::access((path + ".20").c_str(), F_OK) == 0);
    }
    {   // Several rotations between two looks: the files between are read too, oldest first.
        const std::string path = dir() + "/x.log";
        auto log = MakeLogger("file:" + path + ";max=1K;keep=9", "x");
        ara::log::LogFollower f(path);
        CHECK(f.open_at_end());
        Counter c;
        for (int i = 0; i < 100; ++i) log->info(std::to_string(i));
        CHECK(::access((path + ".3").c_str(), F_OK) == 0);
        while (f.drain([&](const std::string& l) { c(l); })) {}
        CHECK(c.wrong == 0 && c.last == 99);
    }
    {   // Further behind than what is kept: it goes on with the oldest there is, and to the end.
        const std::string path = dir() + "/x.log";
        auto log = MakeLogger("file:" + path + ";max=1K;keep=2", "x");
        ara::log::LogFollower f(path);
        CHECK(f.open_at_end());
        log->info("0");
        Counter c;
        for (int i = 1; i < 500; ++i) log->info(std::to_string(i));
        while (f.drain([&](const std::string& l) { c(l); })) {}
        CHECK(c.wrong == 1 && c.last == 499);
    }
    {   // Emptied in place, and a line that comes in two parts.
        const std::string path = dir() + "/x.log";
        const int w = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        std::string got;
        const auto see = [&](const std::string& l) { got += l + "|"; };
        ara::log::LogFollower f(path);
        CHECK(::write(w, "history\n", 8) == 8 && f.open_at_end());
        CHECK(!f.drain(see) && got.empty());
        CHECK(::write(w, "one\ntw", 6) == 6 && f.drain(see) && got == "one|");
        CHECK(::write(w, "o\n", 2) == 2 && f.drain(see) && got == "one|two|");
        CHECK(::ftruncate(w, 0) == 0 && ::write(w, "a\n", 2) == 2 && f.drain(see) && got == "one|two|a|");
        CHECK(!f.drain(see));
        ::close(w);
    }
    {   // Not there yet when it is first looked for: read from its beginning when it comes.
        const std::string path = dir() + "/late/x.log";
        ara::log::LogFollower f(path);
        Counter c;
        const auto see = [&](const std::string& l) { c(l); };
        CHECK(!f.open_at_end() && !f.drain(see));
        auto log = MakeLogger("file:" + path, "x");
        for (int i = 0; i < 3; ++i) log->info(std::to_string(i));
        CHECK(f.drain(see) && c.wrong == 0 && c.last == 2);
    }
    {   // A number left out among the kept files: the older ones are found, the order stays.
        const std::string path = dir() + "/x.log";
        const auto put = [](const std::string& p, const std::string& s) { FILE* o = std::fopen(p.c_str(), "a"); std::fputs(s.c_str(), o); std::fclose(o); };
        put(path, "h\n");
        ara::log::LogFollower f(path);
        CHECK(f.open_at_end());
        put(path, "0\n");
        ::rename(path.c_str(), (path + ".5").c_str());
        put(path + ".3", "1\n");
        put(path, "2\n");
        Counter c;
        while (f.drain([&](const std::string& l) { c(l); })) {}
        CHECK(c.wrong == 0 && c.last == 2);
    }
    {   // PATH is there at every moment, whoever looks.
        const std::string path = dir() + "/x.log";
        auto log = MakeLogger("file:" + path + ";max=1K;keep=1", "x");
        std::atomic<bool> done{false};
        std::thread w([&] { for (int i = 0; i < 20000; ++i) log->info("line"); done = true; });
        int gone = 0;
        while (!done) gone += ::access(path.c_str(), F_OK) != 0;
        w.join();
        CHECK(gone == 0 && ::access((path + ".1").c_str(), F_OK) == 0 && ::access((path + ".2").c_str(), F_OK) != 0);
    }
    std::printf(fails ? "%d FAILED\n" : "log_follow: ok\n", fails);
    return fails ? 1 : 0;
}
