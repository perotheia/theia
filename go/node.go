package theia

import (
	"context"
	"fmt"
	"log/slog"
	"os"
	"sync"
	"time"

	"google.golang.org/protobuf/proto"

	runtimepb "github.com/perotheia/theia/go/msgs/platform_runtime"
)

// Node is one addressable actor: a goroutine that handles one message at a time, in
// the order they arrive. Its handlers, timers and posted functions all run there, so
// a node's state needs no lock.
//
// Register the handlers before Process.Run.
type Node struct {
	// Silent: no beat (`reporting = false` in the .art). The supervisor then watches
	// the process only.
	Silent bool

	name string
	addr Addr
	log  *slog.Logger
	lvl  *slog.LevelVar
	proc *Process
	mb   *mailbox

	ctx    context.Context // ends when the node must stop now
	cancel context.CancelFunc

	started  bool
	inits    []func() error
	stops    []func()
	casts    map[uint16]handler
	calls    map[uint16]handler
	listener *os.File
	conns    sync.Map // *os.File
	unknown  sync.Map // kind<<16 | service id, already reported
	pg       groups
}

type handler struct {
	name   string
	handle func(payload []byte, conn *os.File, corr uint32)
}

// Name is the node's name, as in the .art and the manifest.
func (n *Node) Name() string { return n.name }

// Addr is the address the node listens on (after --tipc).
func (n *Node) Addr() Addr { return n.addr }

// Log is the node's logger; the supervisor can change its level at run time.
func (n *Node) Log() *slog.Logger { return n.log }

// Context ends when the process stops: once the mailbox is finished, at the latest after
// half of Process.StopTime. Pass it to calls, so that they cannot hold up the stop.
func (n *Node) Context() context.Context { return n.ctx }

// OnInit adds a function that runs in the node before any message. An error ends the
// process, and the supervisor's restart policy decides what follows.
func (n *Node) OnInit(fn func() error) { n.mustNotRun(); n.inits = append(n.inits, fn) }

// OnStop adds a function that runs in the node after its last message.
func (n *Node) OnStop(fn func()) { n.mustNotRun(); n.stops = append(n.stops, fn) }

// Post runs fn in the node, after the messages already waiting. False: it is stopping.
func (n *Node) Post(fn func()) bool { return n.mb.put(fn, 0) }

// After runs fn in the node once, d from now. Stop the timer to cancel it.
func (n *Node) After(d time.Duration, fn func()) *time.Timer {
	return time.AfterFunc(d, func() { n.Post(fn) })
}

// Every runs fn in the node every d until the returned function is called or the node
// stops. While one run still waits in the mailbox, no second one is added.
func (n *Node) Every(d time.Duration, fn func()) (stop func()) {
	ctx, cancel := context.WithCancel(n.ctx)
	go func() {
		t := time.NewTicker(d)
		defer t.Stop()
		waiting := make(chan struct{}, 1)
		for {
			select {
			case <-ctx.Done():
				return
			case <-t.C:
			}
			select {
			case waiting <- struct{}{}:
				n.Post(func() {
					<-waiting
					if ctx.Err() == nil {
						fn()
					}
				})
			default:
			}
		}
	}()
	return cancel
}

// OnCast registers the handler for casts and group messages of type T.
func OnCast[T proto.Message](n *Node, fn func(T)) { onCast(n, fn, false) }

// OnLatest is OnCast for a feed where only the newest value matters (`[conflate]` in
// the .art): a value that still waits in the mailbox is replaced by the next one.
func OnLatest[T proto.Message](n *Node, fn func(T)) { onCast(n, fn, true) }

func onCast[T proto.Message](n *Node, fn func(T), latest bool) {
	name := nameOf[T]()
	var key uint16
	if latest {
		key = serviceID(name)
	}
	n.register(n.casts, name, func(b []byte, _ *os.File, _ uint32) {
		m := newOf[T]()
		if err := proto.Unmarshal(b, m); err != nil {
			drops.note(n.log, name, "decode", len(b))
			return
		}
		n.mb.put(func() { fn(m) }, key)
	})
}

// OnCall registers the handler for calls with a request of type Req. When it returns
// an error the error is logged and no reply is sent: the wire has none for errors, so
// the caller times out. Put errors the caller must see into the reply.
func OnCall[Req, Rep proto.Message](n *Node, fn func(Req) (Rep, error)) {
	name := nameOf[Req]()
	n.register(n.calls, name, func(b []byte, conn *os.File, corr uint32) {
		req := newOf[Req]()
		if err := proto.Unmarshal(b, req); err != nil {
			drops.note(n.log, name, "decode", len(b))
			return
		}
		n.mb.put(func() {
			rep, err := fn(req)
			var f []byte
			if err == nil {
				f, err = encodeFrame(kindReply, corr, rep, maxPayload)
			}
			if err == nil {
				conn.SetWriteDeadline(time.Now().Add(replyTimeout))
				_, err = conn.Write(f)
			}
			if err != nil {
				n.log.Error("no reply sent", "call", name, "err", err)
			}
		}, 0)
	})
}

func (n *Node) mustNotRun() {
	if n.started {
		panic("theia: node " + n.name + ": register before Process.Run")
	}
}

func (n *Node) register(t map[uint16]handler, name string, fn func([]byte, *os.File, uint32)) {
	n.mustNotRun()
	id := serviceID(name)
	if old, ok := t[id]; ok {
		panic(fmt.Sprintf("theia: node %s: %s and %s have the same service id 0x%04X", n.name, old.name, name, id))
	}
	t[id] = handler{name, fn}
}

// control registers what every Theia node accepts from the supervisor and PER.
func (n *Node) control() {
	OnCast(n, func(m *runtimepb.LogLevelPush) {
		l := pushedLevel(m.Level)
		n.lvl.Set(l)
		n.log.Info("log level -> " + levelName(l) + " (supervisor push)")
	})
	var once sync.Once
	OnCast(n, func(*runtimepb.TraceControlPush) {
		once.Do(func() { n.log.Warn("tracing is not available in the Go runtime yet") })
	})
}

func (n *Node) dispatch(f frame, conn *os.File) {
	var h handler
	var ok bool
	switch f.kind {
	case kindCast:
		h, ok = n.casts[f.service]
	case kindCall:
		h, ok = n.calls[f.service]
	}
	if !ok {
		if _, seen := n.unknown.LoadOrStore(uint32(f.kind)<<16|uint32(f.service), true); !seen {
			n.log.Error("unrouted message dropped: no handler (reported once)",
				"kind", fmt.Sprintf("0x%02X", f.kind), "service_id", fmt.Sprintf("0x%04X", f.service))
		}
		return
	}
	h.handle(f.payload, conn, f.corr)
}

func (n *Node) serve() {
	for {
		c, err := accept(n.listener)
		if err != nil {
			if n.stopping() {
				return
			}
			n.log.Error("accept", "err", err)
			time.Sleep(connectRetry)
			continue
		}
		n.conns.Store(c, true)
		go func() {
			defer n.conns.Delete(c)
			defer c.Close()
			buf := make([]byte, maxMessage)
			for {
				k, err := c.Read(buf)
				if err != nil {
					return
				}
				f, err := decodeFrame(buf[:k])
				if err != nil {
					n.log.Error("bad frame dropped", "err", err)
					continue
				}
				n.dispatch(f, c)
			}
		}()
	}
}

func (n *Node) stopping() bool {
	n.mb.mu.Lock()
	defer n.mb.mu.Unlock()
	return n.mb.closed
}
