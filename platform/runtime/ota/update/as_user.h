#pragma once

// A release's `health` becomes the user of the release's processes, and holds what the supervisor hands to them:
// CAP_SYS_NICE (supervisor: runtime.cpp, `sys_nice`), and nothing else. Linux shows where /proc/PID/exe and
// /proc/PID/fd/* point only to whoever holds every capability that PID holds: without it a health check that looks at
// its own processes fails on every board whose supervisor has its file capabilities.

#include <grp.h>
#include <linux/capability.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

// Of a forked child, root, before it executes. false: it is not that user, or not with these rights: do not go on.
inline bool become(const char* name, uid_t uid, gid_t gid) {
    if (::prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) != 0) return false;
    if (::initgroups(name, gid) != 0 || ::setgid(gid) != 0 || ::setuid(uid) != 0) return false;
    __user_cap_header_struct head{};
    head.version = _LINUX_CAPABILITY_VERSION_3;
    __user_cap_data_struct had[2]{}, now[2]{};
    if (::syscall(SYS_capget, &head, had) != 0) return false;
    const unsigned bit = CAP_TO_MASK(CAP_SYS_NICE) & had[CAP_TO_INDEX(CAP_SYS_NICE)].permitted;    // a container may have none
    __user_cap_data_struct& mine = now[CAP_TO_INDEX(CAP_SYS_NICE)];
    mine.permitted = mine.effective = mine.inheritable = bit;
    if (::syscall(SYS_capset, &head, now) != 0) return false;                                      // all others are gone
    if (bit && ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_SYS_NICE, 0, 0) != 0) return false;
    return ::setuid(0) != 0;                                                                       // no way back
}
