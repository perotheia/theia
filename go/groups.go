package theia

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"os"
	"sync"
	"sync/atomic"

	"golang.org/x/sys/unix"
	"google.golang.org/protobuf/proto"

	suppb "github.com/perotheia/theia/go/msgs/system/supervisor"
)

// Process groups (OTP's pg): one group per message type, its members kept by the
// supervisor. A receiver joins; a sender watches the group and sends to each member.
//
// Group messages of one type from one sender arrive in order. Between two types there
// is no order: when that matters, use a Ref.

// ErrNotWatched: Broadcast of a type this node does not Watch.
var ErrNotWatched = errors.New("group not watched")

type groups struct {
	mu      sync.Mutex
	joined  map[string]membership
	watched map[string]*watch
	watcher Addr // where the supervisor pushes membership changes
	recv    *os.File
	sendFD  int
	sendMu  sync.Mutex
}

type membership struct {
	sock *os.File
	addr Addr
}

type watch struct {
	members []Addr
	pushes  int
}

// Join makes the node a member of T's group: broadcasts of T reach its OnCast handler.
func Join[T proto.Message](ctx context.Context, n *Node) error { return n.join(ctx, nameOf[T]()) }

// Leave ends the membership.
func Leave[T proto.Message](ctx context.Context, n *Node) error { return n.leave(ctx, nameOf[T]()) }

// Watch lets the node Broadcast T, and keeps the group's member list current.
func Watch[T proto.Message](ctx context.Context, n *Node) error { return n.watch(ctx, nameOf[T]()) }

// Members are T's current members, nil when the node does not watch the group.
func Members[T proto.Message](n *Node) []Addr {
	n.pg.mu.Lock()
	defer n.pg.mu.Unlock()
	if w := n.pg.watched[nameOf[T]()]; w != nil {
		return append([]Addr{}, w.members...)
	}
	return nil
}

func (n *Node) join(ctx context.Context, group string) error {
	n.pg.mu.Lock()
	_, member := n.pg.joined[group]
	n.pg.mu.Unlock()
	if member {
		return nil
	}
	r, err := Call[*suppb.PgJoinReply](ctx, n.proc.sup, &suppb.PgJoinReq{
		NodeName: n.name, Pid: int32(os.Getpid()), GroupName: group, Join: true})
	if err != nil {
		return fmt.Errorf("join %s (the supervisor allocates groups): %w", group, err)
	}
	if r.Status != 0 {
		return fmt.Errorf("join %s: supervisor status %d", group, r.Status)
	}
	a := Addr{r.GroupType, r.Instance}
	s, err := groupSocket(a)
	if err != nil {
		return err
	}
	n.pg.mu.Lock()
	n.pg.joined[group] = membership{s, a}
	n.pg.mu.Unlock()
	go n.readGroup(s)
	return nil
}

func (n *Node) leave(ctx context.Context, group string) error {
	n.pg.mu.Lock()
	m, ok := n.pg.joined[group]
	delete(n.pg.joined, group)
	n.pg.mu.Unlock()
	if !ok {
		return nil
	}
	m.sock.Close()
	_, err := Call[*suppb.ControlReply](ctx, n.proc.sup, &suppb.PgLeaveReq{
		NodeName: n.name, GroupName: group, GroupType: m.addr.Type, Instance: m.addr.Instance})
	return err
}

var watchers atomic.Uint32

func (n *Node) watch(ctx context.Context, group string) error {
	n.pg.mu.Lock()
	if n.pg.recv == nil {
		// PgClient.hh's rule: the node's type, and an instance no node listens on, another
		// for each node of the process.
		a := Addr{n.addr.Type, uint32(os.Getpid())&0x7FFF | 0x8000 | (watchers.Add(1)-1)<<16}
		s, err := groupSocket(a)
		if err != nil {
			n.pg.mu.Unlock()
			return err
		}
		n.pg.recv, n.pg.watcher = s, a
		go n.readGroup(s)
	}
	w := n.pg.watched[group]
	if w == nil {
		w = &watch{}
		n.pg.watched[group] = w
	}
	before, at := w.pushes, n.pg.watcher
	n.pg.mu.Unlock()

	m, err := Call[*suppb.PgMembership](ctx, n.proc.sup, &suppb.PgWatchReq{
		NodeName: n.name, GroupName: group, WatcherType: at.Type, WatcherInstance: at.Instance, Watch: true})
	if err != nil {
		return fmt.Errorf("watch %s (the supervisor keeps groups): %w", group, err)
	}
	n.pg.mu.Lock()
	if w.pushes == before { // else a push, which is newer, came before this reply
		w.members = members(m)
	}
	n.pg.mu.Unlock()
	return nil
}

func members(m *suppb.PgMembership) []Addr {
	out := make([]Addr, 0, len(m.Members))
	for _, x := range m.Members {
		out = append(out, Addr{x.TipcType, x.TipcInstance})
	}
	return out
}

var membershipID = serviceID(nameOf[*suppb.PgMembership]())

func (n *Node) readGroup(s *os.File) {
	buf := make([]byte, maxMessage)
	for {
		k, err := s.Read(buf)
		if err != nil {
			if !errors.Is(err, os.ErrClosed) {
				n.log.Error("group socket", "err", err)
			}
			return
		}
		f, err := decodeFrame(buf[:k])
		if err != nil {
			drops.note(n.log, "group frame", err.Error(), k)
			continue
		}
		if f.service != membershipID {
			n.dispatch(f, nil)
			continue
		}
		m := &suppb.PgMembership{}
		if err := proto.Unmarshal(f.payload, m); err != nil {
			drops.note(n.log, "PgMembership", "decode", k)
			continue
		}
		n.pg.mu.Lock()
		if w := n.pg.watched[m.GroupName]; w != nil {
			w.members, w.pushes = members(m), w.pushes+1
		}
		n.pg.mu.Unlock()
	}
}

// Broadcast sends m to every member of its type's group; Watch it first. It never
// waits: a member that cannot take the message misses it. The error tells what was
// not sent; a loss at the receiver is not reported.
func (n *Node) Broadcast(m proto.Message) error {
	name := typeName(m.ProtoReflect().Descriptor())
	n.pg.mu.Lock()
	w := n.pg.watched[name]
	var to []Addr
	if w != nil {
		to = w.members // replaced as a whole, never changed in place
	}
	n.pg.mu.Unlock()
	if w == nil {
		return fmt.Errorf("broadcast %s: %w", name, ErrNotWatched)
	}
	b, err := encodeFrame(kindCast, 0, m, maxGroupPayload)
	if err != nil {
		drops.note(n.log, name, "encode", 0)
		return fmt.Errorf("broadcast: %w", err)
	}
	n.pg.sendMu.Lock()
	defer n.pg.sendMu.Unlock()
	if n.pg.sendFD < 0 {
		if n.pg.sendFD, err = groupSender(); err != nil {
			return fmt.Errorf("broadcast: %w", err)
		}
	}
	var errs []error
	for _, a := range to {
		if err := unix.Sendto(n.pg.sendFD, b, unix.MSG_DONTWAIT|unix.MSG_NOSIGNAL, service(a)); err != nil {
			drops.note(n.log, name, "send", len(b))
			errs = append(errs, fmt.Errorf("to %v: %w", a, err))
		}
	}
	if errs != nil {
		return fmt.Errorf("broadcast %s: %w", name, errors.Join(errs...))
	}
	return nil
}

func groupSender() (int, error) {
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return -1, err
	}
	// Undeliverable messages are dropped, not returned into this socket, which nobody reads.
	if err := unix.SetsockoptInt(fd, unix.SOL_TIPC, unix.TIPC_DEST_DROPPABLE, 1); err != nil {
		unix.Close(fd)
		return -1, err
	}
	return fd, nil
}

func (g *groups) close() {
	g.mu.Lock()
	defer g.mu.Unlock()
	for _, m := range g.joined {
		m.sock.Close()
	}
	if g.recv != nil {
		g.recv.Close()
	}
	g.sendMu.Lock()
	defer g.sendMu.Unlock()
	if g.sendFD >= 0 {
		unix.Close(g.sendFD)
		g.sendFD = -1
	}
}

// dropCounter: messages this process lost. Never silent: the first of a type is
// logged, all are counted and reported with the heartbeat.
type dropCounter struct {
	total atomic.Uint64
	seen  sync.Map
}

var drops dropCounter

func (d *dropCounter) note(l *slog.Logger, what, why string, size int) {
	d.total.Add(1)
	if _, seen := d.seen.LoadOrStore(what, true); !seen {
		l.Warn("message dropped (more of this type are counted, not logged)",
			"type", what, "why", why, "bytes", size)
	}
}
