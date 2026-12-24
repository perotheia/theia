// A limit of REAL memory for one child, held by the kernel's control group (cgroup v2, memory.max).
// mem_limit_bytes (RLIMIT_AS) counts address space instead: thread stacks and malloc's arenas reserve
// hundreds of megabytes that nobody uses, so no tight number of it can be kept.
//
// The supervisor needs a control group it may divide: under systemd `Delegate=yes` in its unit. The
// kernel lets a group either hold processes or give a controller to its children, so with the first
// limited child the supervisor moves itself and the children that run into <its group>/supervisor.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace supervisor {

class MemoryGroups {
public:
    // The group of child `name`, with its limit. Returns a descriptor (close-on-exec) of its cgroup.procs:
    // a process that writes "0" there is in it. -1, and `why`, when there can be none.
    // `running`: the pids of the supervisor's children (each leads a session of its own).
    int open(const std::string& name, uint64_t max_bytes, const std::vector<pid_t>& running, std::string& why);

    // True when the kernel has ended the child for its limit since this was last asked.
    bool ended_by_limit(const std::string& name);

    void remove(const std::string& name);   // the child is deleted; it has no process any more

private:
    bool divide(const std::vector<pid_t>& running, std::string& why);
    std::string dir(const std::string& name) const;

    std::string home_;          // the group the supervisor was started in
    bool        divided_{false};
    std::map<std::string, uint64_t> kills_;   // per child: how many have been told
};

}  // namespace supervisor
