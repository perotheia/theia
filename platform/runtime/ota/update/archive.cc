#include "archive.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace theia::update {
namespace {

[[noreturn]] void refuse(const std::string& why) { throw std::runtime_error(why); }

bool ends_with(const std::string& s, const char* e) {
    const size_t n = std::strlen(e);
    return s.size() >= n && s.compare(s.size() - n, n, e) == 0;
}

// The archive's bytes, unpacked by gzip or zstd where the name says so.
class Source {
public:
    explicit Source(const std::string& file) {
        const int in = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
        if (in < 0) refuse("cannot open the archive: " + std::string(std::strerror(errno)));
        const char* tool = ends_with(file, ".zst") ? "zstd" : ends_with(file, "gz") ? "gzip" : nullptr;
        if (!tool) { fd_ = in; return; }
        int p[2];
        if (::pipe2(p, O_CLOEXEC) != 0) { ::close(in); refuse("no pipe"); }
        pid_ = ::fork();
        if (pid_ == 0) {
            ::dup2(in, 0);
            ::dup2(p[1], 1);
            ::execlp(tool, tool, "-dc", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::close(in);
        ::close(p[1]);
        fd_ = p[0];
        if (pid_ < 0) refuse("cannot start " + std::string(tool));
    }
    ~Source() {
        if (fd_ >= 0) ::close(fd_);
        if (pid_ > 0) ::waitpid(pid_, nullptr, 0);
    }
    Source(const Source&) = delete;

    // Exactly n bytes; false: the end, before the first of them.
    bool read(char* to, size_t n) {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::read(fd_, to + got, n - got);
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) refuse("cannot read the archive");
            if (r == 0) {
                if (got == 0) return false;
                refuse("the archive ends in the middle");
            }
            got += static_cast<size_t>(r);
        }
        return true;
    }
    // After the last member: the unpacking program must have been content as well.
    void finish() {
        char rest[65536];
        ssize_t r;
        while ((r = ::read(fd_, rest, sizeof rest)) > 0 || (r < 0 && errno == EINTR)) {}
        ::close(fd_);
        fd_ = -1;
        if (pid_ <= 0) return;
        int st = 0;
        while (::waitpid(pid_, &st, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) refuse("the archive is damaged");
    }

private:
    int   fd_{-1};
    pid_t pid_{-1};
};

struct Header {
    char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], sum[8], type, link[100], magic[8],
        user[32], group[32], major[8], minor[8], prefix[155], pad[12];
};
static_assert(sizeof(Header) == 512);

uint64_t number(const char* f, size_t n) {
    if (static_cast<unsigned char>(f[0]) & 0x80) {          // GNU: binary, for what octal cannot hold
        uint64_t v = static_cast<unsigned char>(f[0]) & 0x3f;
        for (size_t i = 1; i < n; ++i) v = (v << 8) | static_cast<unsigned char>(f[i]);
        return v;
    }
    uint64_t v = 0;
    size_t i = 0;
    while (i < n && f[i] == ' ') ++i;
    for (; i < n && f[i] && f[i] != ' '; ++i) {
        if (f[i] < '0' || f[i] > '7') refuse("the archive is damaged (a number)");
        v = v * 8 + static_cast<uint64_t>(f[i] - '0');
    }
    return v;
}

std::string text(const char* f, size_t n) { return std::string(f, ::strnlen(f, n)); }

// The name as a path below the target, "" for the folder itself.
std::string clean(const std::string& name) {
    if (name.empty() || name[0] == '/' || name.find('\0') != std::string::npos)
        refuse("the archive has an absolute path or a '..' member");
    std::string out;
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find('/', at), name.size());
        const std::string part = name.substr(at, end - at);
        if (part == "..") refuse("the archive has an absolute path or a '..' member");
        if (!part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
        at = end + 1;
    }
    return out;
}

void folders(const std::string& into, const std::string& path) {
    for (size_t at = path.find('/'); ; at = path.find('/', at + 1)) {
        const std::string d = into + "/" + path.substr(0, at);
        if (::mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) refuse("cannot make " + d + ": " + std::strerror(errno));
        if (at == std::string::npos) return;
    }
}

}  // namespace

void unpack(const std::string& file, const std::string& into) {
    Source in(file);
    Header h;
    std::string long_name;
    const uint64_t kMost = 8ull << 30;                      // of all members together
    uint64_t total = 0;
    bool any = false;
    while (in.read(reinterpret_cast<char*>(&h), sizeof h)) {
        const auto* raw = reinterpret_cast<const unsigned char*>(&h);
        if (std::all_of(raw, raw + sizeof h, [](unsigned char c) { return c == 0; })) break;
        uint64_t sum = 0;
        for (size_t i = 0; i < sizeof h; ++i)
            sum += (i >= offsetof(Header, sum) && i < offsetof(Header, sum) + 8) ? ' ' : raw[i];
        if (sum != number(h.sum, 8)) refuse("the archive is damaged (a checksum)");
        any = true;
        const uint64_t size = number(h.size, 12);
        if (size > kMost || (total += size) > kMost) refuse("the archive is too large");
        const uint64_t padded = (size + 511) / 512 * 512;

        if (h.type == 'L' || h.type == 'x' || h.type == 'g') {   // a long name; the pax form of one
            if (size > 65536) refuse("the archive is damaged (a name)");
            std::string body(padded, '\0');
            if (padded && !in.read(&body[0], padded)) refuse("the archive ends in the middle");
            body.resize(size);
            if (h.type == 'L') long_name = body.c_str();
            for (size_t at = 0; h.type != 'L' && at < body.size();) {      // "LEN KEY=VALUE\n"
                const size_t len = std::strtoul(body.c_str() + at, nullptr, 10);
                if (len < 5 || len > body.size() - at) refuse("the archive is damaged (a pax header)");
                const std::string rec = body.substr(at, len - 1);
                const size_t k = rec.find(' ') + 1, eq = rec.find('=', k);
                const std::string key = eq == std::string::npos ? "" : rec.substr(k, eq - k);
                if (key == "path" && h.type == 'x') long_name = rec.substr(eq + 1);
                else if (key == "path" || key == "size" || key == "linkpath" || key.compare(0, 11, "GNU.sparse.") == 0)
                    refuse("the archive has a '" + key + "' header, which is not taken");
                at += len;
            }
            continue;
        }
        std::string name = text(h.name, sizeof h.name);
        if (std::memcmp(h.magic, "ustar\0", 6) == 0 && h.prefix[0]) name = text(h.prefix, sizeof h.prefix) + "/" + name;
        if (!long_name.empty()) { name = long_name; long_name.clear(); }
        const std::string path = clean(name);
        if (h.type == '5') {
            if (!into.empty() && !path.empty()) folders(into, path);
            if (size) refuse("the archive is damaged (a folder with content)");
            continue;
        }
        if (h.type != '0' && h.type != '\0')
            refuse("the archive has a symlink/hardlink/device member (only plain files and folders are taken): " + path);
        if (path.empty()) refuse("the archive has a file without a name");
        int out = -1;
        if (!into.empty()) {
            if (path.find('/') != std::string::npos) folders(into, path.substr(0, path.rfind('/')));
            const std::string to = into + "/" + path;
            ::unlink(to.c_str());
            out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
            if (out < 0) refuse("cannot write " + to + ": " + std::strerror(errno));
            ::fchmod(out, number(h.mode, 8) & 0111 ? 0755 : 0644);
        }
        std::vector<char> buf(1 << 16);
        for (uint64_t left = padded, data = size; left > 0;) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(left, buf.size()));
            if (!in.read(buf.data(), n)) { if (out >= 0) ::close(out); refuse("the archive ends in the middle"); }
            const size_t use = static_cast<size_t>(std::min<uint64_t>(data, n));
            for (size_t w = 0; out >= 0 && w < use;) {
                const ssize_t r = ::write(out, buf.data() + w, use - w);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) { const int e = errno; ::close(out); refuse("cannot write " + path + ": " + std::strerror(e)); }
                w += static_cast<size_t>(r);
            }
            left -= n;
            data -= use;
        }
        if (out >= 0) ::close(out);
    }
    in.finish();
    if (!any) refuse("the archive is empty");
}

}  // namespace theia::update
