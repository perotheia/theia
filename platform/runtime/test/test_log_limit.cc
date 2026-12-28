// A log file's limit (LogFile.hh LogFileTarget).
#include "Logger.hh"
#include "platform/runtime/src/LogFile.hh"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace theia::runtime;
static int fails = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++fails; } } while (0)

static std::string dir() {
    char d[] = "/tmp/log_limit.XXXXXX";
    return ::mkdtemp(d);
}
static std::string read(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}
static bool there(const std::string& p) { return ::access(p.c_str(), F_OK) == 0; }

int main(int argc, char** argv) {
    if (argc == 5 && std::string(argv[1]) == "write") {   // the other process, below
        if (!std::freopen(argv[4], "w", stderr)) return 8;
        MakeLogger(argv[2], "other")->info(argv[3]);
        return 0;
    }
    {   // The words: one table with the Go logger.
        std::ifstream table(argc > 1 ? argv[1] : "");
        int cases = 0;
        for (std::string line; std::getline(table, line);) {
            if (line.rfind("#", 0) == 0) continue;
            const auto bar = line.find(" | ");
            const auto t = parse_log_file(line.substr(0, bar));
            const std::string got = t.error.empty() ? t.path + " | " + std::to_string(t.max_bytes) + " | " + std::to_string(t.keep) : "wrong";
            if (got != line.substr(bar + 3)) { std::printf("FAIL %s: %s\n", line.c_str(), got.c_str()); ++fails; }
            ++cases;
        }
        CHECK(cases >= 30);
    }
    {   // Without a limit nothing is other than ever: the line, the flags, the mode, no lock, one file however long it gets.
        const std::string d = dir(), path = d + "/sub/x.log";
        ::umask(022);
        auto a = MakeLogger("file:" + path, "x"), b = MakeLogger("file:" + path, "y");
        for (int i = 0; i < 100; ++i) { a->info("[#x] line"); b->info("[#x] line"); }
        CHECK(std::regex_match(read(path), std::regex("(\\d{4}-\\d\\d-\\d\\dT\\d\\d:\\d\\d:\\d\\d\\.\\d{3}Z \\[INFO \\] \\[#x\\] line\n){200}")));
        struct stat st{};
        CHECK(::stat(path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0644);
        int files = 0, fds = 0;
        DIR* in = ::opendir((d + "/sub").c_str());
        while (auto* e = ::readdir(in)) files += e->d_name[0] != '.';
        ::closedir(in);
        CHECK(files == 1);
        for (int fd = 3; fd < 64; ++fd) {
            char at[256];
            const auto n = ::readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), at, sizeof at);
            if (n <= 0 || std::string(at, static_cast<size_t>(n)) != path) continue;
            ++fds;
            const int fl = ::fcntl(fd, F_GETFL);
            CHECK((fl & O_ACCMODE) == O_WRONLY && (fl & O_APPEND) && ::fcntl(fd, F_GETFD) == FD_CLOEXEC);
        }
        CHECK(fds == 2);   // each logger its own, as ever
    }
    {   // Two loggers of one process share the file; what was there before a restart counts; every line once, in order.
        const std::string path = dir() + "/x.log", spec = "file:" + path + ";max=1K;keep=2";
        std::ofstream(path) << std::string(1000, 'o') << "\n";
        auto a = MakeLogger(spec, "a"), b = MakeLogger(spec, "b");
        a->info("0");
        CHECK(read(path + ".1").size() == 1001);
        for (int i = 1; i < 100; ++i) (i % 2 ? b : a)->info(std::to_string(i));
        int last = 0;
        for (const auto& p : {path + ".2", path + ".1", path}) {
            const std::string text = read(p);
            CHECK(!text.empty() && text.size() <= 1024);
            std::istringstream lines(text);
            for (std::string l; std::getline(lines, l);) {
                const int n = std::atoi(l.c_str() + l.rfind(' ') + 1);
                CHECK(last == 0 || n == last + 1);
                last = n;
            }
        }
        CHECK(last == 99 && !there(path + ".3") && !there(path + ".new"));

        // Another process is refused the file, before and after a rotation, and says so; when the writer is gone it is taken.
        const auto other = [&](const std::string& word) {
            const std::string err = path + ".stderr";
            const pid_t pid = ::fork();
            if (pid == 0) {
                ::execl("/proc/self/exe", "test", "write", spec.c_str(), word.c_str(), err.c_str(), nullptr);
                ::_exit(9);
            }
            int st = 0;
            ::waitpid(pid, &st, 0);
            CHECK(st == 0);
            return read(err);
        };
        const std::string said = other("intruder");
        CHECK(said.find("another process writes it") != std::string::npos && said.find("intruder") != std::string::npos);
        CHECK(read(path).find("intruder") == std::string::npos);
        a.reset();
        b.reset();
        CHECK(other("heir").empty() && read(path).find("heir") != std::string::npos);
    }
    if (::getuid() != 0) {   // No rename possible: the limit holds, the file is emptied and says so.
        const std::string d = dir(), path = d + "/x.log";
        auto a = MakeLogger("file:" + path + ";max=1K", "a");
        ::chmod(d.c_str(), 0555);
        for (int i = 0; i < 200; ++i) a->info("line " + std::to_string(i));
        const std::string text = read(path);
        CHECK(text.size() <= 1024 && text.find("it was emptied") != std::string::npos && text.find(" line 199\n") != std::string::npos);
        ::chmod(d.c_str(), 0755);
    }
    std::printf(fails ? "%d FAILED\n" : "log_limit: ok\n", fails);
    return fails ? 1 : 0;
}
