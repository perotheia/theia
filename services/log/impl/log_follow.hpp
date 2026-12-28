// A log file followed by its path, over its rotations: PATH becomes PATH.1, PATH.1 becomes PATH.2, and a new PATH begins
// (LogFile.hh LogFileTarget). Every line once and in order, while the reader is no more than the kept files behind; a file
// that shrank is read from its beginning.
#pragma once

#include <cerrno>
#include <cstdio>
#include <functional>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ara::log {

class LogFollower {
public:
    using Line = std::function<void(const std::string&)>;

    explicit LogFollower(std::string path) : path_(std::move(path)) {}
    LogFollower(LogFollower&& o) noexcept : path_(std::move(o.path_)), fd_(o.fd_), carry_(std::move(o.carry_)) { o.fd_ = -1; }
    LogFollower(const LogFollower&) = delete;
    LogFollower& operator=(const LogFollower&) = delete;
    ~LogFollower() { if (fd_ >= 0) ::close(fd_); }

    const std::string& path() const { return path_; }

    // From here on: what is in the file already is history.
    bool open_at_end() {
        fd_ = open_(path_);
        if (fd_ >= 0) ::lseek(fd_, 0, SEEK_END);
        return fd_ >= 0;
    }

    // Every line written since the last call. True if there was something. A file that was not there yet is read from its
    // beginning when it comes: all of it is new.
    bool drain(const Line& line) {
        if (fd_ < 0 && (fd_ = open_(path_)) < 0) return false;
        bool any = read_(line);
        // The writer renames when its last line is in the old file, so what is read after the rename was seen is all of it.
        for (int next; (next = newer_()) >= 0;) {
            read_(line);
            if (!carry_.empty()) { line(carry_); carry_.clear(); }
            ::close(fd_);
            fd_ = next;
            read_(line);
            any = true;
        }
        struct stat st{};
        if (::fstat(fd_, &st) == 0 && st.st_size < ::lseek(fd_, 0, SEEK_CUR)) {
            ::lseek(fd_, 0, SEEK_SET);
            carry_.clear();
            any |= read_(line);
        }
        return any;
    }

private:
    static constexpr int kKeptAtMost = 99;   // keep's highest (parse_log_file)

    static int open_(const std::string& p) { return ::open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC); }
    std::string name_(int i) const { return i == 0 ? path_ : path_ + "." + std::to_string(i); }
    static bool same_(const struct stat& a, const struct stat& b) { return a.st_ino == b.st_ino && a.st_dev == b.st_dev; }

    // Our file's place now: 0 it is PATH, i it is PATH.i, -1 it is gone. `oldest`: the last kept file there is.
    int place_(int& oldest) const {
        struct stat us{}, st{};
        oldest = 0;
        if (::fstat(fd_, &us) != 0) return 0;
        for (int i = 0; i <= kKeptAtMost; ++i) {
            if (::stat(name_(i).c_str(), &st) != 0) continue;    // no PATH between two renames, or a number left out
            if (same_(us, st)) return i;
            oldest = i;
        }
        return -1;
    }

    // The file that follows ours, open; -1: ours is still the newest, or a rename is under way (asked again next time).
    int newer_() const {
        int oldest = 0;
        const int at = place_(oldest);
        if (at == 0) return -1;
        int want = at > 0 ? at - 1 : oldest;
        int fd = open_(name_(want));
        while (fd < 0 && want > 0) fd = open_(name_(--want));    // a number left out
        if (fd < 0) return -1;
        struct stat got{}, now{};
        int again = 0;
        if (place_(again) == at && ::fstat(fd, &got) == 0 && ::stat(name_(want).c_str(), &now) == 0 && same_(got, now)) {
            if (at < 0) std::fprintf(stderr, "[log_hub] tailer: %s was renamed faster than it was read: lines are missing\n", path_.c_str());
            return fd;
        }
        ::close(fd);                         // renamed meanwhile
        return -1;
    }

    bool read_(const Line& line) {
        char buf[BUFSIZ];
        bool any = false;
        for (;;) {
            const ssize_t n = ::read(fd_, buf, sizeof(buf));
            if (n <= 0) break;
            any = true;
            carry_.append(buf, static_cast<size_t>(n));
            size_t from = 0, nl;
            while ((nl = carry_.find('\n', from)) != std::string::npos) {
                line(carry_.substr(from, nl - from));
                from = nl + 1;
            }
            carry_.erase(0, from);
            // Guard a runaway partial line (no newline) at BUFSIZ cap.
            if (carry_.size() > BUFSIZ) {
                line(carry_.substr(0, BUFSIZ));
                carry_.clear();
            }
        }
        return any;
    }

    std::string path_;
    int fd_{-1};
    std::string carry_;   // partial last line not yet terminated by '\n'
};

}  // namespace ara::log
