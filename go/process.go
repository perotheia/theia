// Package theia is the Go runtime for Theia: supervised processes made of nodes that
// exchange protobuf messages over TIPC, on the same wire as the C++ runtime. A Go node
// and a C++ node cannot tell each other apart. No cgo.
//
//	p := theia.NewProcess("nina")
//	n := p.Node("nina_gate", theia.Addr{Type: 0xD0010001})
//	theia.OnCast(n, func(m *smpb.SmStateMsg) { … })
//	n.OnInit(func() error { return theia.Join[*smpb.SmStateMsg](n.Context(), n) })
//	os.Exit(p.Run())
//
// `artheia gen-go` writes all of this from the .art model.
package theia

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"os"
	"os/signal"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"

	suppb "github.com/perotheia/theia/go/msgs/system/supervisor"
)

const (
	supervisorType = 0x80020001
	beatPeriod     = time.Second
)

// Process is one supervised child.
type Process struct {
	// StopTime limits an orderly stop: after half of it the nodes' Contexts end, after
	// all of it the process exits with 1. Keep it below the child's `shutdown` time in
	// the manifest, after which the supervisor kills. Default 1.5 s.
	StopTime time.Duration

	name   string
	log    *slog.Logger
	addrs  map[string]tipcArg
	config map[string]params
	sup    *Ref
	nodes  []*Node
	tasks  []task
	quit   chan struct{}
	once   sync.Once
	failed error
	mu     sync.Mutex
}

type task struct {
	name string
	fn   func(context.Context) error
}

// NewProcess reads what the supervisor passes: --tipc, THEIA_LOGGER, THEIA_LOG_LEVEL
// and the process's config file (config/<name>.json).
func NewProcess(name string) *Process {
	if v := os.Getenv("THEIA_PROCESS_NAME"); v != "" {
		name = v
	}
	endWithSupervisor()
	p := &Process{StopTime: 1500 * time.Millisecond, name: name, addrs: parseTipc(os.Args[1:]), quit: make(chan struct{})}
	p.log, _ = newLogger(name)
	cfg, err := loadConfig(name)
	if err != nil {
		p.log.Error("config not used", "err", err)
	}
	p.config = cfg
	p.sup = Peer("supervisor", Addr{supervisorType, 0})
	return p
}

// endWithSupervisor makes the kernel end this process with the supervisor that started it.
// The supervisor asks for that itself, but the exec of a program with file capabilities,
// set-uid or set-gid forgets it. What a child of the supervisor starts has the variable
// too, and another parent: it is left alone.
func endWithSupervisor() {
	sup, err := strconv.Atoi(os.Getenv("THEIA_SUPERVISOR_PID"))
	if err != nil || os.Getppid() != sup {
		return
	}
	sig := unix.SIGKILL
	if os.Getenv("THEIA_SUPERVISOR_DEATH") == "term" {
		sig = unix.SIGTERM
	}
	_ = unix.Prctl(unix.PR_SET_PDEATHSIG, uintptr(sig), 0, 0, 0)
	if os.Getppid() != sup { // it went just before
		os.Exit(128)
	}
}

// Node adds a node. The supervisor's --tipc overrides the model's address.
func (p *Process) Node(name string, a Addr) *Node {
	if v, ok := p.addrs[name]; ok {
		a.Instance = v.instance
		if v.hasType {
			a.Type = v.typ
		}
	}
	n := &Node{name: name, addr: a, proc: p, mb: newMailbox(),
		casts: map[uint16]handler{}, calls: map[uint16]handler{}}
	n.pg = groups{joined: map[string]membership{}, watched: map[string]*watch{}, sendFD: -1}
	n.log, n.lvl = newLogger(name)
	n.ctx, n.cancel = context.WithCancel(context.Background())
	n.control()
	p.nodes = append(p.nodes, n)
	return n
}

// Go runs fn beside the nodes (`node runnable` in the .art). Its context ends on
// SIGTERM. An error ends the process. With a node's name it is that node's: it does not
// run when the config disables the node.
func (p *Process) Go(name string, fn func(context.Context) error) {
	p.tasks = append(p.tasks, task{name, fn})
}

// Fail ends the process with an error; the supervisor's restart policy takes over.
func (p *Process) Fail(err error) {
	p.once.Do(func() {
		p.mu.Lock()
		p.failed = err
		p.mu.Unlock()
		close(p.quit)
	})
}

// Stop ends the process as SIGTERM does.
func (p *Process) Stop() { p.Fail(nil) }

// Run serves until SIGTERM, SIGINT or Fail and returns the exit code: 0, 1, or
// ExitAddressTaken. On a
// signal every node finishes its mailbox first, within StopTime. A second signal ends
// the process at once.
func (p *Process) Run() int {
	sig := make(chan os.Signal, 2)
	signal.Notify(sig, syscall.SIGTERM, syscall.SIGINT)
	defer signal.Stop(sig)

	ctx, stopTasks := context.WithCancel(context.Background())
	defer stopTasks()
	var running, tasks sync.WaitGroup
	off := map[string]bool{}
	for _, n := range p.nodes {
		if !n.enabled() {
			n.log.Info("disabled (enabled=false in the config): not started, its address is free")
			off[n.name] = true
			continue
		}
		if err := p.start(ctx, n, &running); err != nil {
			p.Fail(fmt.Errorf("node %s: %w", n.name, err))
			break
		}
	}
	for _, t := range p.tasks {
		if off[t.name] {
			continue
		}
		tasks.Go(func() {
			if err := t.fn(ctx); err != nil && ctx.Err() == nil {
				p.Fail(fmt.Errorf("%s: %w", t.name, err))
			}
		})
	}

	select {
	case s := <-sig:
		p.log.Info("stopping", "signal", s.String())
		p.Stop()
	case <-p.quit:
	}
	go func() {
		<-sig
		os.Exit(1)
	}()

	stopTasks()
	for _, n := range p.nodes {
		n.stopTaking()
	}
	hurry := time.AfterFunc(p.StopTime/2, func() {
		for _, n := range p.nodes {
			n.cancel()
		}
	})
	force := time.AfterFunc(p.StopTime, func() {
		// A handler or a task hangs. Show where, and make room for a new process.
		b := make([]byte, 1<<20)
		p.log.Error("not stopped in time, exiting; all goroutines follow", "after", p.StopTime)
		os.Stderr.Write(b[:runtime.Stack(b, true)])
		os.Exit(1)
	})
	running.Wait()
	tasks.Wait()
	hurry.Stop()
	force.Stop()
	p.mu.Lock()
	err := p.failed
	p.mu.Unlock()
	if err != nil {
		p.log.Error("failed", "err", err)
		if errors.Is(err, ErrAddressTaken) {
			return ExitAddressTaken
		}
		return 1
	}
	return 0
}

func (p *Process) start(ctx context.Context, n *Node, running *sync.WaitGroup) error {
	if ms, _ := strconv.Atoi(n.param("start_delay_ms")); ms > 0 {
		time.Sleep(time.Duration(ms) * time.Millisecond)
	}
	l, err := listen(n.addr)
	if err != nil {
		return err
	}
	n.listener, n.started = l, true
	n.mb.put(func() {
		for _, fn := range n.inits {
			if err := fn(); err != nil {
				p.Fail(fmt.Errorf("node %s: init: %w", n.name, err))
				return
			}
		}
	}, 0)
	running.Go(func() {
		n.mb.run()
		for _, fn := range n.stops {
			fn()
		}
		n.cancel()
		n.conns.Range(func(c, _ any) bool { c.(*os.File).Close(); return true })
		n.pg.close()
	})
	go n.serve()
	if !n.Silent {
		go p.beat(ctx, n)
	}
	n.log.Info("up", "tipc", n.addr.String())
	return nil
}

func (n *Node) stopTaking() {
	n.mb.close()
	if n.listener != nil {
		n.listener.Close()
	}
}

// beat reports the node alive once a second, unless one handler has been running for
// a whole period: then the node is stuck, and the supervisor should see it. It
// terminates a node after 3 s without a beat, so do long work outside the handler.
func (p *Process) beat(ctx context.Context, n *Node) {
	sup := NewRef("supervisor", p.sup.addr)
	defer sup.Close()
	t := time.NewTicker(beatPeriod)
	defer t.Stop()
	start := time.Now()
	var last, seq uint64
	var wasBusy bool
	for {
		done, busy := n.mb.progress()
		if !(busy && wasBusy && done == last) {
			seq++
			c, cancel := context.WithTimeout(ctx, beatPeriod/2)
			err := sup.Cast(c, &suppb.HeartbeatReport{NodeName: n.name, Pid: int32(os.Getpid()),
				Seq: seq, MonotonicNs: uint64(time.Since(start)), PgDrops: drops.total.Load()})
			cancel()
			if err != nil && seq == 1 && !errors.Is(err, context.Canceled) {
				n.log.Warn("no supervisor: running alone", "err", err)
			}
		}
		last, wasBusy = done, busy
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}

type tipcArg struct {
	hasType       bool
	typ, instance uint32
}

// parseTipc reads --tipc=node=TYPE:INST|node=:INST (MachineInstance.cc).
func parseTipc(args []string) map[string]tipcArg {
	out := map[string]tipcArg{}
	for i, a := range args {
		v, ok := strings.CutPrefix(a, "--tipc=")
		if !ok && a == "--tipc" && i+1 < len(args) {
			v, ok = args[i+1], true
		}
		if !ok {
			continue
		}
		for _, e := range strings.Split(v, "|") {
			node, at, ok := strings.Cut(e, "=")
			t, in, ok2 := strings.Cut(at, ":")
			if !ok || !ok2 {
				continue
			}
			typ, err := strconv.ParseUint(t, 0, 32)
			inst, _ := strconv.ParseUint(in, 10, 32)
			out[node] = tipcArg{t != "" && err == nil, uint32(typ), uint32(inst)}
		}
	}
	return out
}
