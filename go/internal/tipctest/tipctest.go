// Package tipctest runs a test binary in its own user and network namespace, so its
// TIPC addresses cannot meet those of a stack on this machine, and no root is needed.
package tipctest

import (
	"fmt"
	"os"
	"os/exec"
	"syscall"
	"testing"

	"golang.org/x/sys/unix"
)

const inside = "THEIA_TIPCTEST_INSIDE"

var missing = "not started through tipctest.Main"

// Main is the body of a TestMain.
func Main(m *testing.M) int {
	if os.Getenv(inside) == "" {
		c := exec.Command("/proc/self/exe", os.Args[1:]...)
		c.Env = append(os.Environ(), inside+"=1")
		c.Stdin, c.Stdout, c.Stderr = os.Stdin, os.Stdout, os.Stderr
		c.SysProcAttr = &syscall.SysProcAttr{Cloneflags: syscall.CLONE_NEWUSER | syscall.CLONE_NEWNET,
			UidMappings: []syscall.SysProcIDMap{{ContainerID: os.Getuid(), HostID: os.Getuid(), Size: 1}},
			GidMappings: []syscall.SysProcIDMap{{ContainerID: os.Getgid(), HostID: os.Getgid(), Size: 1}}}
		if err := c.Start(); err != nil {
			missing = fmt.Sprintf("no private network namespace: %v", err)
			return m.Run()
		}
		if err := c.Wait(); err != nil {
			return 1
		}
		return 0
	}
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM, 0)
	if err != nil {
		missing = fmt.Sprintf("no TIPC in this kernel: %v", err)
	} else {
		unix.Close(fd)
		missing = ""
	}
	return m.Run()
}

// Need skips a live test where TIPC cannot be used, or fails it when
// THEIA_REQUIRE_TIPC is set, so that a CI job cannot pass by skipping.
func Need(t testing.TB) {
	t.Helper()
	if missing == "" {
		return
	}
	if os.Getenv("THEIA_REQUIRE_TIPC") != "" {
		t.Fatal(missing)
	}
	t.Skip(missing)
}
