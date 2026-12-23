package theia

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"sync"
	"time"
	"unsafe"

	"golang.org/x/sys/unix"
)

// ErrAddressTaken: another process of this machine serves the node's address. Run then
// returns ExitAddressTaken, after which the supervisor does not start the process again.
var ErrAddressTaken = errors.New("address taken: another process of this machine serves it")

// ExitAddressTaken is the exit code of the C++ runtime for the same case.
const ExitAddressTaken = 78

const eventSize = int(unsafe.Sizeof(unix.TIPCEvent{}))

// subscribe asks the kernel's name table for every socket bound in the range: those there
// now, then each change, until timeout (in ms; 0 = only those there now, then a timeout
// event).
func subscribe(r unix.TIPCServiceRange, timeout uint32) (*os.File, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_SEQPACKET|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	s := unix.TIPCSubscr{Seq: r, Timeout: timeout, Filter: unix.TIPC_SUB_PORTS}
	if err = unix.Connect(fd, service(Addr{unix.TIPC_TOP_SRV, unix.TIPC_TOP_SRV})); err == nil {
		_, err = unix.Write(fd, unsafe.Slice((*byte)(unsafe.Pointer(&s)), unsafe.Sizeof(s)))
	}
	if err != nil {
		unix.Close(fd)
		return nil, fmt.Errorf("tipc name table: %w", err)
	}
	return asFile(fd, "tipc name table")
}

func readEvent(f *os.File) (unix.TIPCEvent, error) {
	var e unix.TIPCEvent
	n, err := f.Read(unsafe.Slice((*byte)(unsafe.Pointer(&e)), eventSize))
	if err == nil && n != eventSize {
		err = io.ErrUnexpectedEOF
	}
	return e, err
}

// thisMachine is the kernel's number for it, 0 without a TIPC cluster.
var thisMachine = sync.OnceValue(func() uint32 {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return 0
	}
	defer unix.Close(fd)
	return socketAddr(fd).Node
})

func socketAddr(fd int) unix.TIPCSocketAddr {
	if s, err := unix.Getsockname(fd); err == nil {
		if t, ok := s.(*unix.SockaddrTIPC); ok {
			if a, ok := t.Addr.(*unix.TIPCSocketAddr); ok {
				return *a
			}
		}
	}
	return unix.TIPCSocketAddr{}
}

// servedHere: a socket of this machine other than `own` (0: any) is bound at a. When the
// look itself fails, the node starts all the same, as in C++.
func servedHere(a Addr, own uint32) bool {
	f, err := subscribe(unix.TIPCServiceRange{Type: a.Type, Lower: a.Instance, Upper: a.Instance}, 0)
	if err != nil {
		return false
	}
	defer f.Close()
	f.SetDeadline(time.Now().Add(time.Second))
	for {
		e, err := readEvent(f)
		if err != nil || e.Event != unix.TIPC_PUBLISHED {
			return false
		}
		if (e.Port.Node == thisMachine() || e.Port.Node == 0) && e.Port.Ref != own {
			return true
		}
	}
}

// WatchAddrs calls fn in the node when an address of this type with an instance from lower
// to upper appears (up) or is gone, first for those there already. It sees bound addresses,
// on every machine the TIPC cluster reaches; a node that hangs is still up. A peer that
// ends and is back at once gives both calls, in order. The watch ends with the node.
//
// Call it from OnInit or later. The instances are the bound ones: in an isolated stack
// (`theia start --instance N`) those are the declared ones + N, see Peer.
func (n *Node) WatchAddrs(typ, lower, upper uint32, fn func(a Addr, up bool)) error {
	f, err := subscribe(unix.TIPCServiceRange{Type: typ, Lower: lower, Upper: upper}, unix.TIPC_WAIT_FOREVER)
	if err != nil {
		return err
	}
	closed := context.AfterFunc(n.ctx, func() { f.Close() })
	go func() {
		defer closed()
		defer f.Close()
		at := map[Addr]map[unix.TIPCSocketAddr]bool{}
		for {
			e, err := readEvent(f)
			if err != nil {
				if n.ctx.Err() == nil {
					n.proc.Fail(fmt.Errorf("node %s: watch of 0x%08X: %w", n.name, typ, err))
				}
				return
			}
			a := Addr{typ, e.Lower}
			switch e.Event {
			case unix.TIPC_PUBLISHED:
				if at[a] == nil {
					at[a] = map[unix.TIPCSocketAddr]bool{}
					n.Post(func() { fn(a, true) })
				}
				at[a][e.Port] = true
			case unix.TIPC_WITHDRAWN:
				delete(at[a], e.Port)
				if at[a] != nil && len(at[a]) == 0 {
					delete(at, a)
					n.Post(func() { fn(a, false) })
				}
			}
		}
	}()
	return nil
}
