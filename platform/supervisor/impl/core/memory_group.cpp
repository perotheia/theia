#include "memory_group.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>

namespace supervisor {
namespace {

const std::string kRoot = "/sys/fs/cgroup";

// The kernel takes one write as one order and answers it with an error or not.
bool put(const std::string& file, const std::string& text) {
    const int fd = ::open(file.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    const int e = errno;
    ::close(fd);
    errno = e;
    return ok;
}

bool has_word(const std::string& file, const std::string& word) {
    std::ifstream in(file);
    for (std::string w; in >> w;) if (w == word) return true;
    return false;
}

std::string failed(const std::string& what) { return what + ": " + std::strerror(errno); }

uint64_t kills(const std::string& dir) {
    std::ifstream in(dir + "/memory.events");
    std::string word;
    for (uint64_t n = 0; in >> word >> n;) if (word == "oom_kill") return n;
    return 0;
}

}  // namespace

std::string MemoryGroups::dir(const std::string& name) const {
    std::string leaf = "child-" + name;     // never the name of a file of the kernel's
    for (char& c : leaf) if (c == '/') c = '_';
    return home_ + "/" + leaf;
}

bool MemoryGroups::divide(const std::vector<pid_t>& running, std::string& why) {
    if (home_.empty()) {
        std::ifstream in("/proc/self/cgroup");
        std::string at;
        for (std::string line; std::getline(in, line);)
            if (line.compare(0, 3, "0::") == 0) at = line.substr(3);
        if (at.empty() || at.find("/..") != std::string::npos ||
            ::access((kRoot + "/cgroup.controllers").c_str(), R_OK) != 0) {
            why = "no control groups of version 2 at " + kRoot;
            return false;
        }
        home_ = at == "/" ? kRoot : kRoot + at;
    }
    if (!has_word(home_ + "/cgroup.controllers", "memory")) {
        why = home_ + " has no memory controller (systemd: Delegate=yes in the supervisor's unit)";
        return false;
    }
    const std::string own = home_ + "/supervisor", procs = own + "/cgroup.procs";
    if (::mkdir(own.c_str(), 0755) != 0 && errno != EEXIST) {
        why = failed("mkdir " + own) + " (systemd: Delegate=yes in the supervisor's unit)";
        return false;
    }
    if (!put(procs, std::to_string(::getpid()))) {
        why = failed(procs);
        return false;
    }
    // A child that was forked a moment ago is no session of its own yet, and one that forks while the list is read leaves a
    // new process behind: both are still in the group, and the kernel then refuses. So its pid counts too, and the list is
    // read again, a few times.
    for (int tries = 0;; ++tries) {
        {
            std::ifstream in(home_ + "/cgroup.procs");
            for (pid_t pid = 0; in >> pid;) {
                const pid_t session = ::getsid(pid);
                for (const pid_t child : running)
                    if (pid == child || session == child) put(procs, std::to_string(pid));   // it may have ended meanwhile
            }
        }
        if (put(home_ + "/cgroup.subtree_control", "+memory")) break;
        if (errno == EBUSY && tries < 20) {
            ::usleep(1000);
            continue;
        }
        why = failed(home_ + "/cgroup.subtree_control");
        if (errno == EBUSY) why += " (processes that are not the supervisor's are in its group)";
        return false;
    }
    return divided_ = true;
}

int MemoryGroups::open(const std::string& name, uint64_t max_bytes, const std::vector<pid_t>& running,
                       std::string& why) {
    if (!divided_ && !divide(running, why)) return -1;
    const std::string d = dir(name);
    if (::mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) {
        why = failed("mkdir " + d);
        return -1;
    }
    if (!put(d + "/memory.max", std::to_string(max_bytes))) {
        why = failed(d + "/memory.max");
        return -1;
    }
    put(d + "/memory.swap.max", "0");       // no such file without swap
    put(d + "/memory.oom.group", "1");      // the child as a whole, not one of its processes
    kills_[name] = kills(d);
    const int fd = ::open((d + "/cgroup.procs").c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) why = failed(d + "/cgroup.procs");
    return fd;
}

bool MemoryGroups::ended_by_limit(const std::string& name) {
    const auto it = kills_.find(name);
    if (it == kills_.end()) return false;
    const uint64_t now = kills(dir(name));
    const bool more = now > it->second;
    it->second = now;
    return more;
}

void MemoryGroups::remove(const std::string& name) {
    if (kills_.erase(name)) ::rmdir(dir(name).c_str());
}

}  // namespace supervisor
