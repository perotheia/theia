package theia

import (
	"context"
	"fmt"
	"math/rand/v2"
	"os"
	"time"

	"golang.org/x/sys/unix"
)

// Addr is a TIPC service address.
type Addr struct{ Type, Instance uint32 }

func (a Addr) String() string { return fmt.Sprintf("0x%08X:%d", a.Type, a.Instance) }

const (
	defaultTimeout = 3 * time.Second // when the caller's context has no deadline, as in C++
	connectRetry   = 100 * time.Millisecond
	listenBacklog  = 64
)

// bindScope: node services are visible on this machine only, or in the TIPC cluster.
func bindScope() int {
	if v := os.Getenv("THEIA_TIPC_SCOPE"); v != "" && (v[0] == 'c' || v[0] == 'C') {
		return unix.TIPC_CLUSTER_SCOPE
	}
	return unix.TIPC_NODE_SCOPE
}

func service(a Addr) *unix.SockaddrTIPC {
	return &unix.SockaddrTIPC{Addr: &unix.TIPCServiceName{Type: a.Type, Instance: a.Instance}}
}

func bindTo(fd int, a Addr, scope int) error {
	return unix.Bind(fd, &unix.SockaddrTIPC{Scope: scope,
		Addr: &unix.TIPCServiceRange{Type: a.Type, Lower: a.Instance, Upper: a.Instance}})
}

// asFile hands the socket to Go's poller, which gives it deadlines and a Close that
// ends a pending Read.
func asFile(fd int, name string) (*os.File, error) {
	if err := unix.SetNonblock(fd, true); err != nil {
		unix.Close(fd)
		return nil, err
	}
	f := os.NewFile(uintptr(fd), name)
	if err := f.SetDeadline(time.Time{}); err != nil {
		f.Close()
		return nil, fmt.Errorf("%s: no poller: %w", name, err)
	}
	return f, nil
}

// dial connects to a node, retrying until ctx ends: at boot the peer may not be up yet.
func dial(ctx context.Context, a Addr) (*os.File, error) {
	end, _ := ctx.Deadline()
	for {
		f, err := dialOnce(a, time.Until(end))
		if err == nil {
			return f, nil
		}
		select {
		case <-ctx.Done():
			return nil, fmt.Errorf("connect to %v: %w (last error: %v)", a, ctx.Err(), err)
		case <-time.After(connectRetry):
		}
	}
}

func dialOnce(a Addr, budget time.Duration) (*os.File, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_SEQPACKET|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	ms := max(1, int(budget/time.Millisecond))
	if err = unix.SetsockoptInt(fd, unix.SOL_TIPC, unix.TIPC_CONN_TIMEOUT, ms); err == nil {
		err = unix.Connect(fd, service(a))
	}
	if err != nil {
		unix.Close(fd)
		return nil, err
	}
	return asFile(fd, "tipc "+a.String())
}

// listen looks before it binds, and again after, as TipcMux does: TIPC itself lets two
// sockets share an address, and would send some callers to one and some to the other.
func listen(a Addr) (*os.File, error) {
	for try := range 6 {
		if try > 0 { // another may be here only for its own look, or be just dying
			time.Sleep(5*time.Millisecond + rand.N(20*time.Millisecond))
		}
		if servedHere(a, 0) {
			continue
		}
		if f, err := listenOnce(a); f != nil || err != nil {
			return f, err
		}
	}
	return nil, fmt.Errorf("listen on %v: %w", a, ErrAddressTaken)
}

// listenOnce returns nil, nil when another socket was bound at the same moment.
func listenOnce(a Addr) (*os.File, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_SEQPACKET|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	if err = bindTo(fd, a, bindScope()); err == nil {
		if servedHere(a, socketAddr(fd).Ref) {
			unix.Close(fd)
			return nil, nil
		}
		err = unix.Listen(fd, listenBacklog)
	}
	if err != nil {
		unix.Close(fd)
		return nil, fmt.Errorf("listen on %v: %w", a, err)
	}
	return asFile(fd, "tipc listen "+a.String())
}

func accept(l *os.File) (*os.File, error) {
	rc, err := l.SyscallConn()
	if err != nil {
		return nil, err
	}
	var fd int
	var aerr error
	err = rc.Read(func(s uintptr) bool {
		fd, _, aerr = unix.Accept4(int(s), unix.SOCK_CLOEXEC|unix.SOCK_NONBLOCK)
		return aerr != unix.EAGAIN
	})
	if err != nil {
		return nil, err
	}
	if aerr != nil {
		return nil, aerr
	}
	return asFile(fd, "tipc client")
}

// groupSocket is one member's (or watcher's) reliable-datagram socket.
// WatcherType is the one type of every group watcher's address: no node is bound under it, so a
// watcher is in no node's name table (Nina read them as plugins) and never meets a node's instance.
const WatcherType = 0x80060000

// watcherSocket binds an RDM socket at {WatcherType, its own port number}. The kernel gives that
// number once per node; a pid does not, for in pid namespaces two processes are 1.
func watcherSocket() (*os.File, Addr, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, Addr{}, err
	}
	sa, err := unix.Getsockname(fd)
	id, ok := sa.(*unix.SockaddrTIPC)
	var ref *unix.TIPCSocketAddr
	if ok {
		ref, ok = id.Addr.(*unix.TIPCSocketAddr)
	}
	if err != nil || !ok {
		unix.Close(fd)
		return nil, Addr{}, fmt.Errorf("watcher: its own port number: %v", err)
	}
	a := Addr{WatcherType, ref.Ref}
	if err = bindTo(fd, a, unix.TIPC_CLUSTER_SCOPE); err != nil {
		unix.Close(fd)
		return nil, Addr{}, fmt.Errorf("bind watcher %v: %w", a, err)
	}
	f, err := asFile(fd, "tipc watcher "+a.String())
	return f, a, err
}

func groupSocket(a Addr) (*os.File, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	if err = bindTo(fd, a, unix.TIPC_CLUSTER_SCOPE); err != nil {
		unix.Close(fd)
		return nil, fmt.Errorf("bind group %v: %w", a, err)
	}
	return asFile(fd, "tipc group "+a.String())
}

func withDefault(ctx context.Context) (context.Context, context.CancelFunc) {
	if _, ok := ctx.Deadline(); ok {
		return ctx, func() {}
	}
	return context.WithTimeout(ctx, defaultTimeout)
}
