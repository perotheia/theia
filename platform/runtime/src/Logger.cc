#include "Logger.hh"
#include "LogFile.hh"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

namespace theia {
namespace runtime {

namespace {
const char* level_tag(LogLevel l) noexcept {
    switch (l) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
    }
    return "?    ";
}

std::string to_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(
        static_cast<unsigned char>(c))));
    return out;
}
}  // namespace

LogLevel parse_log_level(const std::string& name) noexcept {
    const std::string lo = to_lower(name);
    if (lo == "trace") return LogLevel::Trace;
    if (lo == "debug") return LogLevel::Debug;
    if (lo == "info")  return LogLevel::Info;
    if (lo == "warn" || lo == "warning") return LogLevel::Warn;
    if (lo == "error" || lo == "err")    return LogLevel::Error;
    // Unknown — fall back to the single default rather than failing.
    // Operator typos become quietly-lax, not noisy aborts.
    return kDefaultLogLevel;
}

const char* log_level_name(LogLevel l) noexcept {
    switch (l) {
        case LogLevel::Trace: return "trace";
        case LogLevel::Debug: return "debug";
        case LogLevel::Info:  return "info";
        case LogLevel::Warn:  return "warn";
        case LogLevel::Error: return "error";
    }
    return "info";
}

void ConsoleLogger::log(LogLevel level, const std::string& message) noexcept {
    // Single fprintf so concurrent loggers don't interleave mid-line.
    std::fprintf(stderr, "[%s] %s\n", level_tag(level), message.c_str());
}

std::shared_ptr<Logger> MakeConsoleLogger() noexcept {
    return std::make_shared<ConsoleLogger>();
}

// ---- Selectable sink kinds (THEIA_LOGGER) -------------------------------

namespace {

std::string iso8601_now() {
    // Millisecond-resolution UTC: "2026-06-15T17:26:13.968Z". The .mmm matters
    // for the logcat hose — log[] parses this stamp into LogRecord.ts_ns, and a
    // whole-second stamp would render every line as ".000" (the trace path
    // already carries ns). system_clock so it's the SAME wall clock the trace
    // ts uses, for a consistent timeline across tracecat/logcat.
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()).count() % 1000;
    std::tm tm{};
    ::gmtime_r(&t, &tm);
    char buf[40];
    std::size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    std::snprintf(buf + n, sizeof(buf) - n, ".%03ldZ", static_cast<long>(ms));
    return buf;
}

// Recursive mkdir (mkdir -p). Best-effort: ignores EEXIST, gives up silently on
// any other error (the subsequent open() reports the real failure).
void mkdir_p(const std::string& dir) {
    if (dir.empty()) return;
    std::string acc;
    size_t i = 0;
    if (dir[0] == '/') { acc = "/"; i = 1; }
    while (i <= dir.size()) {
        if (i == dir.size() || dir[i] == '/') {
            if (!acc.empty() && acc != "/") {
                ::mkdir(acc.c_str(), 0755);  // EEXIST etc. ignored
            }
            if (i < dir.size()) acc += '/';
        } else {
            acc += dir[i];
        }
        ++i;
    }
}

std::string file_line(LogLevel level, const std::string& message) {
    std::string line = iso8601_now();
    line += " [";
    line += level_tag(level);
    line += "] ";
    line += message;
    line += '\n';
    return line;
}

int open_log(const std::string& path, int more = 0) {
    return ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | more, 0644);
}

// A log file with a limit. One object for each path in a process: its nodes' loggers share it.
class LimitedFile {
public:
    static std::shared_ptr<LimitedFile> of(const LogFileTarget& t) {
        static std::mutex mu;
        static std::map<std::string, std::weak_ptr<LimitedFile>> all;
        std::lock_guard<std::mutex> lk(mu);
        auto& known = all[t.path];
        auto file = known.lock();
        if (!file) known = file = std::shared_ptr<LimitedFile>(new LimitedFile(t));
        return file;
    }
    ~LimitedFile() { if (fd_ >= 0) ::close(fd_); }

    void write(const std::string& line) {
        std::lock_guard<std::mutex> lk(mu_);
        if (fd_ < 0) { (void)!::write(STDERR_FILENO, line.data(), line.size()); return; }
        if (size_ > 0 && size_ + line.size() > t_.max_bytes) next();
        const ssize_t n = ::write(fd_, line.data(), line.size());
        if (n > 0) size_ += static_cast<unsigned long long>(n);
    }

private:
    explicit LimitedFile(const LogFileTarget& t) : t_(t) {
        if (auto slash = t_.path.find_last_of('/'); slash != std::string::npos && slash > 0) mkdir_p(t_.path.substr(0, slash));
        // Opened and locked, it may meanwhile be somebody's PATH.1: then the new PATH is asked for.
        for (int tries = 0; tries < 10 && fd_ < 0; ++tries) {
            const int fd = open_log(t_.path);
            if (fd < 0) { say("cannot open", std::strerror(errno)); return; }
            if (!mine(fd)) { ::close(fd); say("cannot use", "another process writes it"); return; }
            struct stat here{}, there{};
            if (::fstat(fd, &here) == 0 && ::stat(t_.path.c_str(), &there) == 0 && here.st_ino == there.st_ino && here.st_dev == there.st_dev) {
                fd_ = fd;
                size_ = static_cast<unsigned long long>(here.st_size);
            } else {
                ::close(fd);
            }
        }
        if (fd_ < 0) say("cannot open", "it changes all the time");
    }

    // The lock is the open file's and ends with it. A file system without locks refuses nobody.
    static bool mine(int fd) { return ::flock(fd, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK; }

    void say(const char* what, const char* why) const {
        std::fprintf(stderr, "[theia] logger: %s '%s' (%s) — using stderr\n", what, t_.path.c_str(), why);
    }

    // A new file, everything that can fail first: at every moment there is a file to write to, and a PATH: it gets its
    // second name PATH.1 and is then replaced. Who follows PATH sees its inode change only when the last line is in the
    // old one. Where the file system has no second names it is renamed, and for a moment there is no PATH.
    void next() {
        const std::string fresh = t_.path + ".new";
        int fd = open_log(fresh, O_TRUNC);
        if (fd >= 0 && !mine(fd)) { ::close(fd); fd = -1; }
        if (fd >= 0) {
            for (unsigned i = t_.keep; i > 1; --i)
                ::rename((t_.path + "." + std::to_string(i - 1)).c_str(), (t_.path + "." + std::to_string(i)).c_str());
            const std::string first = t_.path + ".1";
            ::unlink(first.c_str());         // with keep=1 it is the one that goes
            const bool linked = ::link(t_.path.c_str(), first.c_str()) == 0;
            if (linked || ::rename(t_.path.c_str(), first.c_str()) == 0 || errno == ENOENT) {
                if (::rename(fresh.c_str(), t_.path.c_str()) == 0) {
                    ::close(fd_);
                    fd_ = fd;
                    size_ = 0;
                    return;
                }
                if (linked) ::unlink(first.c_str()); else ::rename(first.c_str(), t_.path.c_str());
            }
            ::close(fd);
            ::unlink(fresh.c_str());
        }
        if (::ftruncate(fd_, 0) == 0) size_ = 0;
        const std::string line = file_line(LogLevel::Warn, "[theia] logger: this file could not be renamed at its limit, so it was emptied");
        if (const ssize_t n = ::write(fd_, line.data(), line.size()); n > 0) size_ += static_cast<unsigned long long>(n);
    }

    const LogFileTarget t_;
    std::mutex mu_;
    int fd_{-1};
    unsigned long long size_{0};
};

class LimitedFileLogger : public Logger {
public:
    explicit LimitedFileLogger(const LogFileTarget& t) : file_(LimitedFile::of(t)) {}
    void log(LogLevel level, const std::string& message) noexcept override { file_->write(file_line(level, message)); }
private:
    std::shared_ptr<LimitedFile> file_;
};

// Drops everything.
class NullLogger : public Logger {
public:
    void log(LogLevel, const std::string&) noexcept override {}
};

// Appends "<ts> [LEVEL] message\n" to an fd. One write() per record so
// concurrent loggers can't interleave mid-line (PIPE/regular-file writes under
// the page size are atomic on Linux). Owns the fd; falls back to stderr if the
// open failed.
class FileLogger : public Logger {
public:
    explicit FileLogger(const std::string& path) {
        // Create the parent directory tree (mkdir -p) so file:/tmp/theia/x.log
        // works without the dir pre-existing — the default logger path the
        // manifest generator emits lives under /tmp/theia.
        if (auto slash = path.find_last_of('/'); slash != std::string::npos &&
            slash > 0) {
            mkdir_p(path.substr(0, slash));
        }
        fd_ = open_log(path);
        if (fd_ < 0) {
            std::fprintf(stderr,
                "[theia] logger: cannot open '%s' (%s) — using stderr\n",
                path.c_str(), std::strerror(errno));
            fd_ = STDERR_FILENO;
            owns_ = false;
        }
    }
    ~FileLogger() override { if (owns_ && fd_ >= 0) ::close(fd_); }

    void log(LogLevel level, const std::string& message) noexcept override {
        const std::string line = file_line(level, message);
        ssize_t n = ::write(fd_, line.data(), line.size());
        (void)n;  // best-effort; nothing useful to do on a failed log write
    }
private:
    int  fd_{-1};
    bool owns_{true};
};

// Routes to syslog(3). openlog ident must outlive the logger, so we own the
// string. LOG_USER facility; the per-record priority maps from LogLevel.
class SyslogLogger : public Logger {
public:
    explicit SyslogLogger(std::string ident) : ident_(std::move(ident)) {
        ::openlog(ident_.c_str(), LOG_PID | LOG_NDELAY, LOG_USER);
    }
    ~SyslogLogger() override { ::closelog(); }

    void log(LogLevel level, const std::string& message) noexcept override {
        int pri = LOG_INFO;
        switch (level) {
            case LogLevel::Trace: pri = LOG_DEBUG;   break;
            case LogLevel::Debug: pri = LOG_DEBUG;   break;
            case LogLevel::Info:  pri = LOG_INFO;    break;
            case LogLevel::Warn:  pri = LOG_WARNING; break;
            case LogLevel::Error: pri = LOG_ERR;     break;
        }
        ::syslog(pri, "%s", message.c_str());
    }
private:
    std::string ident_;
};

}  // namespace

std::shared_ptr<Logger> MakeNullLogger() noexcept {
    return std::make_shared<NullLogger>();
}
std::shared_ptr<Logger> MakeFileLogger(const std::string& path) noexcept {
    return std::make_shared<FileLogger>(path);
}
std::shared_ptr<Logger> MakeFileLogger(const LogFileTarget& target) noexcept {
    if (target.max_bytes == 0) return MakeFileLogger(target.path);
    return std::make_shared<LimitedFileLogger>(target);
}

LogFileTarget parse_log_file(const std::string& arg) {
    LogFileTarget t;
    const auto wrong = [](const std::string& why) { LogFileTarget e; e.error = why; return e; };
    // Digits alone, at most nine of them: no sign, no space, no overflow.
    const auto number = [](const std::string& s, unsigned long long& out) {
        if (s.empty() || s.size() > 9 || s.find_first_not_of("0123456789") != std::string::npos) return false;
        out = std::stoull(s);
        return true;
    };
    auto semi = arg.find(';');
    t.path = arg.substr(0, semi);
    bool max = false, keep = false;
    while (semi != std::string::npos) {
        const auto from = semi + 1;
        semi = arg.find(';', from);
        const std::string word = arg.substr(from, semi == std::string::npos ? semi : semi - from);
        const auto eq = word.find('=');
        const std::string name = word.substr(0, eq), value = eq == std::string::npos ? "" : word.substr(eq + 1);
        unsigned long long n = 0;
        if (name == "max" && !max) {
            const char unit = value.empty() ? '0' : value.back();
            const int shift = unit == 'K' ? 10 : unit == 'M' ? 20 : unit == 'G' ? 30 : 0;
            if (!number(shift ? value.substr(0, value.size() - 1) : value, n) || (n << shift) < 1024)
                return wrong("max is a size of 1K or more, not '" + value + "'");
            t.max_bytes = n << shift;
            max = true;
        } else if (name == "keep" && !keep) {
            if (!number(value, n) || n < 1 || n > 99) return wrong("keep is 1 to 99, not '" + value + "'");
            t.keep = static_cast<unsigned>(n);
            keep = true;
        } else {
            return wrong("'" + word + "' is not max=SIZE or keep=N, each once");
        }
    }
    if (t.path.empty() && max) return wrong("no path");
    if (keep && !max) return wrong("keep without max");
    if (max && !keep) t.keep = 4;
    return t;
}

std::shared_ptr<Logger> MakeSyslogLogger(const std::string& ident) noexcept {
    return std::make_shared<SyslogLogger>(ident);
}

// An isolated stack (`theia start --instance N`, N != 0) writes its file logs
// one directory down, <dir>/i<N>/<file>, so two stacks with the same process
// names on one host don't interleave in one file. Default stack: unchanged.
std::string isolated_log_path(const std::string& path) {
    const char* v = std::getenv("THEIA_PG_SUPERVISOR_INSTANCE");
    if (!v || !*v) return path;
    char* end = nullptr;
    const unsigned long inst = std::strtoul(v, &end, 10);
    if (end == v || *end != '\0' || inst == 0) return path;
    const auto slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
    const std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
    return dir + "/i" + std::to_string(inst) + "/" + file;
}

std::shared_ptr<Logger> MakeLogger(const std::string& spec,
                                   const std::string& ident) noexcept {
    // Split "<kind>[:<arg>]" on the FIRST ':' (a file path may contain more).
    std::string kind = spec, arg;
    if (auto pos = spec.find(':'); pos != std::string::npos) {
        kind = spec.substr(0, pos);
        arg  = spec.substr(pos + 1);
    }
    kind = to_lower(kind);
    if (kind.empty() || kind == "stdio") return MakeConsoleLogger();
    if (kind == "null")                  return MakeNullLogger();
    if (kind == "file") {
        LogFileTarget t = parse_log_file(arg);
        if (t.error.empty()) {
            t.path = isolated_log_path(t.path);
            return MakeFileLogger(t);
        }
        std::fprintf(stderr, "[theia] logger: THEIA_LOGGER='%s': %s — using stderr\n", spec.c_str(), t.error.c_str());
        return MakeConsoleLogger();
    }
    if (kind == "syslog")                return MakeSyslogLogger(ident);
    // Unknown kind: lax fallback to stderr (don't fail process boot on a typo).
    std::fprintf(stderr,
        "[theia] logger: unknown kind '%s' in THEIA_LOGGER='%s' — using stdio\n",
        kind.c_str(), spec.c_str());
    return MakeConsoleLogger();
}

// ---- Process-wide logger handle (#386) ----------------------------------

namespace {
// Held by shared_ptr so the app's logger outlives any node thread that
// grabbed it. Published once on the main thread before nodes start, so
// no lock is needed for the publish/read race in practice; the
// shared_ptr copy in process_logger() is the only concurrent access and
// the pointer is set-once.
std::shared_ptr<Logger>& process_logger_slot() noexcept {
    static std::shared_ptr<Logger> slot;
    return slot;
}
}  // namespace

void set_process_logger(std::shared_ptr<Logger> logger) noexcept {
    process_logger_slot() = std::move(logger);
}

Logger& process_logger() noexcept {
    auto& slot = process_logger_slot();
    if (!slot) {
        // App never published one — back it with a console sink so a
        // config push (or any caller) can't dereference null.
        slot = MakeConsoleLogger();
    }
    return *slot;
}

}  // namespace runtime
}  // namespace theia
