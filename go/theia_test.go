package theia

import (
	"bytes"
	"context"
	"encoding/hex"
	"errors"
	"log/slog"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
	"unsafe"

	"golang.org/x/sys/unix"

	"google.golang.org/protobuf/proto"

	"github.com/perotheia/theia/go/internal/tipctest"
	"github.com/perotheia/theia/go/limits"
	runtimepb "github.com/perotheia/theia/go/msgs/platform_runtime"
	smpb "github.com/perotheia/theia/go/msgs/system/services/sm"
	suppb "github.com/perotheia/theia/go/msgs/system/supervisor"
)

func TestMain(m *testing.M) { os.Exit(tipctest.Main(m)) }

func TestEndWithSupervisor(t *testing.T) {
	runtime.LockOSThread() // the signal is the thread's
	defer runtime.UnlockOSThread()
	signal := func() (n int32) {
		if err := unix.Prctl(unix.PR_GET_PDEATHSIG, uintptr(unsafe.Pointer(&n)), 0, 0, 0); err != nil {
			t.Fatal(err)
		}
		return n
	}
	before := signal()
	defer unix.Prctl(unix.PR_SET_PDEATHSIG, uintptr(before), 0, 0, 0)
	for _, c := range []struct {
		name, pid, how string
		want           int32
	}{
		{"no supervisor", "", "", 0},
		{"another's child", strconv.Itoa(os.Getppid() + 1), "term", 0},
		{"the supervisor's child", strconv.Itoa(os.Getppid()), "", int32(unix.SIGKILL)},
		{"a child that asks for SIGTERM", strconv.Itoa(os.Getppid()), "term", int32(unix.SIGTERM)},
	} {
		unix.Prctl(unix.PR_SET_PDEATHSIG, 0, 0, 0, 0)
		t.Setenv("THEIA_SUPERVISOR_PID", c.pid)
		t.Setenv("THEIA_SUPERVISOR_DEATH", c.how)
		NewProcess("test")
		if got := signal(); got != c.want {
			t.Errorf("%s: parent-death signal %d, not %d", c.name, got, c.want)
		}
	}
}

func TestFrame(t *testing.T) {
	b, err := encodeFrame(kindCall, 0x01020304, &smpb.SmStateMsg{State: 8, TsNs: 300}, maxPayload)
	if err != nil {
		t.Fatal(err)
	}
	// 02 bus, 21 call, 5 bytes; service id, correlation id; {1: 8, 2: 300}
	id := serviceID("system_services_sm_SmStateMsg")
	want := "0221" + "0500" + "0000000000000000" + hex.EncodeToString([]byte{byte(id), byte(id >> 8)}) +
		"0000" + "04030201" + "00000000" + "080810ac02"
	if got := hex.EncodeToString(b); got != want {
		t.Errorf("frame\n got %s\nwant %s", got, want)
	}
	f, err := decodeFrame(b)
	if err != nil || f.kind != kindCall || f.corr != 0x01020304 || f.service != id || len(f.payload) != 5 {
		t.Errorf("decoded %+v, %v", f, err)
	}
	if _, err := decodeFrame(b[:len(b)-1]); err == nil {
		t.Error("a truncated frame was accepted")
	}
}

func TestLimits(t *testing.T) {
	try := func(m proto.Message) error {
		_, err := encodeFrame(kindCast, 0, m, maxPayload)
		return err
	}
	x := func(n int) string { return strings.Repeat("x", n) } // group_name max_size:64, with the NUL
	for _, m := range []proto.Message{
		&suppb.PgMembership{GroupName: x(63), Members: make([]*suppb.PgMember, 64)},
	} {
		if err := try(m); err != nil {
			t.Error("at the limit:", err)
		}
	}
	for _, m := range []proto.Message{
		&suppb.PgMembership{GroupName: x(64)},
		&suppb.PgMembership{Members: make([]*suppb.PgMember, 65)},
		&suppb.ChildState{Sockets: make([]*suppb.SocketInfo, 1)}, // max_count:0
	} {
		if err := try(m); !errors.Is(err, limits.Err) {
			t.Errorf("%T: %v, want limits.Err", m, err)
		}
	}
}

func TestPeerInAnIsolatedStack(t *testing.T) {
	a := Addr{Type: 1, Instance: 2}
	if got := Peer("p", a).Addr(); got != a {
		t.Error("no isolated stack:", got)
	}
	t.Setenv("THEIA_PG_SUPERVISOR_INSTANCE", "5")
	if got := Peer("p", a).Addr().Instance; got != 7 {
		t.Error("declared address: instance", got)
	}
	if got := NewRef("p", a).Addr(); got != a {
		t.Error("exact address:", got)
	}
}

func TestParseTipc(t *testing.T) {
	got := parseTipc([]string{"-x", "--tipc=a=0x8001000D:2|b=:3|bad", "--tipc", "c=7:0"})
	want := map[string]tipcArg{"a": {true, 0x8001000D, 2}, "b": {false, 0, 3}, "c": {true, 7, 0}}
	if len(got) != len(want) {
		t.Errorf("got %v", got)
	}
	for k, v := range want {
		if got[k] != v {
			t.Errorf("%s = %v, want %v", k, got[k], v)
		}
	}
}

func TestMailbox(t *testing.T) {
	m := newMailbox()
	var got []int
	add := func(i int) func() { return func() { got = append(got, i) } }
	m.put(add(1), 0)
	m.put(add(2), 9) // replaced by 4, in place
	m.put(add(3), 0)
	m.put(add(4), 9)
	m.close()
	if m.put(add(5), 0) {
		t.Error("a closed mailbox took a message")
	}
	m.run()
	if len(got) != 3 || got[0] != 1 || got[1] != 4 || got[2] != 3 {
		t.Errorf("handled %v, want [1 4 3]", got)
	}
}

func TestLogLine(t *testing.T) {
	var b bytes.Buffer
	l := slog.New(&logHandler{tag: "gate", level: new(slog.LevelVar), out: lineSink(&b, false)})
	l.With("a", 1).WithGroup("g").Warn("hello", "why", "two words")
	l.Debug("hidden")
	if want := "[WARN ] [#gate] hello a=1 g.why=\"two words\"\n"; b.String() != want {
		t.Errorf("got %q, want %q", b.String(), want)
	}
}

func TestParams(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.json")
	os.WriteFile(path, []byte(`{"nodes":{"gate":{"rate":5}}}`), 0o600)
	t.Setenv("THEIA_CONFIG", path)
	p := NewProcess("x")
	v := struct {
		Rate int
		Name string
	}{1, "default"}
	if err := p.Node("gate", Addr{}).Params(&v); err != nil || v.Rate != 5 || v.Name != "default" {
		t.Errorf("%+v, %v", v, err)
	}
}

func TestEnabled(t *testing.T) {
	path := filepath.Join(t.TempDir(), "x.json")
	os.WriteFile(path, []byte(`{"nodes":{"no":{"enabled":false},"no2":{"enabled":"false"},"yes":{"enabled":"true"},"one":{"enabled":1},"other":{"rate":1}}}`), 0o600)
	t.Setenv("THEIA_CONFIG", path)
	p := NewProcess("x")
	for name, want := range map[string]bool{"no": false, "no2": false, "yes": true, "one": true, "other": true, "absent": true} {
		if got := p.Node(name, Addr{}).enabled(); got != want {
			t.Errorf("%s: %v", name, got)
		}
	}
	// The process runs on without them: no node is started, and no task of theirs.
	p = NewProcess("x")
	p.Node("no", Addr{Type: 1}).OnInit(func() error { t.Error("started"); return nil })
	p.Go("no", func(context.Context) error { t.Error("task ran"); return nil })
	p.Go("other", func(context.Context) error { p.Stop(); return nil })
	if rc := p.Run(); rc != 0 {
		t.Error("exit", rc)
	}
}

// ---- live, over TIPC -------------------------------------------------------------

// serve runs a node until the returned stop is called.
func serve(t *testing.T, a Addr, setup func(*Node)) (stop func()) {
	t.Helper()
	p := NewProcess("test")
	n := p.Node("node", a)
	setup(n)
	up := make(chan bool)
	n.OnInit(func() error { close(up); return nil })
	done := make(chan int)
	go func() { done <- p.Run() }()
	select {
	case <-up:
	case rc := <-done:
		t.Fatalf("the node did not start: %d", rc)
	}
	var once sync.Once
	stop = func() { once.Do(func() { p.Stop(); <-done }) }
	t.Cleanup(stop)
	return stop
}

func soon(t *testing.T, d time.Duration) context.Context {
	c, cancel := context.WithTimeout(context.Background(), d)
	t.Cleanup(cancel)
	return c
}

func TestCastOrderAndCall(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030001, 0}
	const N = 5000
	var next, late, count uint64 // only touched in the node
	see := func(i uint64) {
		count++
		if i < next {
			late++
		}
		next = i + 1
	}
	serve(t, at, func(n *Node) {
		OnCast(n, func(m *smpb.SmStateMsg) { see(m.TsNs) })
		OnCast(n, func(m *suppb.HeartbeatReport) { see(m.Seq) })
		OnCall(n, func(*smpb.SmEmpty) (*smpb.SmStateMsg, error) {
			return &smpb.SmStateMsg{State: smpb.SmState(late), TsNs: count}, nil
		})
	})
	r := NewRef("node", at)
	defer r.Close()
	ctx := soon(t, 20*time.Second)
	for i := range uint64(N) {
		var err error
		if i%2 == 0 {
			err = r.Cast(ctx, &smpb.SmStateMsg{TsNs: i})
		} else {
			err = r.Cast(ctx, &suppb.HeartbeatReport{Seq: i})
		}
		if err != nil {
			t.Fatal(i, err)
		}
	}
	got, err := Call[*smpb.SmStateMsg](ctx, r, &smpb.SmEmpty{})
	if err != nil || got.TsNs != N || got.State != 0 {
		t.Errorf("received %d of %d, %d late, %v", got.GetTsNs(), N, got.GetState(), err)
	}
}

func TestCallsInParallel(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030002, 0}
	serve(t, at, func(n *Node) {
		OnCall(n, func(m *smpb.SmStateMsg) (*smpb.SmStateMsg, error) { return m, nil })
	})
	r := NewRef("node", at)
	defer r.Close()
	var wg sync.WaitGroup
	for g := range uint64(20) {
		wg.Go(func() {
			for i := range uint64(100) {
				want := g*1000 + i
				got, err := Call[*smpb.SmStateMsg](soon(t, 5*time.Second), r, &smpb.SmStateMsg{TsNs: want})
				if err != nil || got.TsNs != want {
					t.Errorf("got %v, %v, want %d", got, err, want)
					return
				}
			}
		})
	}
	wg.Wait()
}

func TestPeerRestart(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030003, 0}
	echo := func(n *Node) {
		OnCall(n, func(m *smpb.SmStateMsg) (*smpb.SmStateMsg, error) { return m, nil })
	}
	r := NewRef("node", at)
	defer r.Close()
	call := func(d time.Duration) error {
		_, err := Call[*smpb.SmStateMsg](soon(t, d), r, &smpb.SmStateMsg{})
		return err
	}
	stop := serve(t, at, echo)
	if err := call(time.Second); err != nil {
		t.Fatal(err)
	}
	stop()
	if err := call(300 * time.Millisecond); err == nil {
		t.Error("a call to a dead node succeeded")
	}
	serve(t, at, echo)
	if err := call(time.Second); err != nil {
		t.Error("the Ref did not recover after the restart:", err)
	}
}

func TestSlowAndFailingPeer(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030004, 0}
	serve(t, at, func(n *Node) {
		OnCall(n, func(*smpb.SmEmpty) (*smpb.SmEmpty, error) { return nil, errors.New("no") })
		OnCall(n, func(m *smpb.SmStateMsg) (*smpb.SmStateMsg, error) {
			time.Sleep(200 * time.Millisecond)
			return m, nil
		})
	})
	r := NewRef("node", at)
	defer r.Close()
	if _, err := Call[*smpb.SmEmpty](soon(t, 200*time.Millisecond), r, &smpb.SmEmpty{}); !errors.Is(err, context.DeadlineExceeded) {
		t.Error("failing handler:", err)
	}
	if _, err := Call[*smpb.SmStateMsg](soon(t, 50*time.Millisecond), r, &smpb.SmStateMsg{TsNs: 1}); !errors.Is(err, context.DeadlineExceeded) {
		t.Error("slow handler:", err)
	}
	// The late reply to call 1 must not answer call 2.
	if got, err := Call[*smpb.SmStateMsg](soon(t, time.Second), r, &smpb.SmStateMsg{TsNs: 2}); err != nil || got.TsNs != 2 {
		t.Error("after a timeout:", got, err)
	}
}

// A peer that accepts the connection and never reads must not hold the sender.
func TestHungReceiver(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030005, 0}
	l, err := listen(at)
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	go func() {
		c, err := accept(l)
		if err == nil {
			defer c.Close()
			time.Sleep(5 * time.Second)
		}
	}()
	r := NewRef("hung", at)
	defer r.Close()
	m := &runtimepb.ConfigUpdated{Config: make([]byte, 200)}
	start := time.Now()
	for i := range 100000 {
		if err = r.Cast(soon(t, 200*time.Millisecond), m); err != nil {
			t.Logf("message %d after %v: %v", i, time.Since(start).Round(time.Millisecond), err)
			break
		}
	}
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Errorf("err = %v, want a deadline", err)
	}
	if d := time.Since(start); d > 3*time.Second {
		t.Errorf("the sender was held for %v", d)
	}
}

func TestStopDrainsMailbox(t *testing.T) {
	tipctest.Need(t)
	at := Addr{0xD0030006, 0}
	handled, stopped := 0, false
	var node *Node
	stop := serve(t, at, func(n *Node) {
		node = n
		n.OnStop(func() { stopped = true })
	})
	for range 50 {
		node.Post(func() { time.Sleep(time.Millisecond); handled++ })
	}
	stop()
	if handled != 50 || !stopped {
		t.Errorf("handled %d of 50, OnStop ran: %v", handled, stopped)
	}
}

func TestTimers(t *testing.T) {
	tipctest.Need(t)
	ticks := make(chan int, 100)
	once := make(chan bool, 1)
	serve(t, Addr{0xD0030007, 0}, func(n *Node) {
		n.OnInit(func() error {
			i := 0
			var stop func()
			stop = n.Every(5*time.Millisecond, func() {
				if i++; i == 3 {
					stop()
				}
				ticks <- i
			})
			n.After(20*time.Millisecond, func() { once <- true })
			n.After(20*time.Millisecond, func() { once <- false }).Stop()
			return nil
		})
	})
	time.Sleep(150 * time.Millisecond)
	if len(ticks) != 3 || len(once) != 1 || !<-once {
		t.Errorf("%d ticks (want 3), %d one-shots left", len(ticks), len(once))
	}
}

// Many at once at one address: at most one gets it, and when all have ended it is free.
func TestOneListenerPerAddress(t *testing.T) {
	tipctest.Need(t)
	a := Addr{Type: 0xD0020077}
	for round := range 20 {
		var got atomic.Int32
		var all sync.WaitGroup
		files := make(chan *os.File, 8)
		for range 8 {
			all.Go(func() {
				f, err := listen(a)
				if err == nil {
					got.Add(1)
					files <- f
				} else if !errors.Is(err, ErrAddressTaken) {
					t.Error(err)
				}
			})
		}
		all.Wait()
		if got.Load() > 1 {
			t.Fatalf("round %d: %d listeners", round, got.Load())
		}
		close(files)
		for f := range files {
			f.Close()
		}
		if servedHere(a, 0) {
			t.Fatalf("round %d: still served", round)
		}
	}
	f, err := listen(a)
	if err != nil {
		t.Fatal("a free address:", err)
	}
	f.Close()
}

// A watcher's address is its own: WatcherType, and the socket's port number, another for each
// socket; a datagram to it arrives there. A pid-derived number met another process's in a pid
// namespace (both pid 1), and sat in a node's type, where Nina took it for a plugin.
func TestWatcherAddress(t *testing.T) {
	tipctest.Need(t)
	f1, a1, err := watcherSocket()
	if err != nil {
		t.Fatal(err)
	}
	defer f1.Close()
	f2, a2, err := watcherSocket()
	if err != nil {
		t.Fatal(err)
	}
	defer f2.Close()
	if a1.Type != WatcherType || a2.Type != WatcherType || a1.Instance == a2.Instance || a1.Instance == 0 {
		t.Fatalf("watcher addresses %v and %v", a1, a2)
	}
	fd, err := unix.Socket(unix.AF_TIPC, unix.SOCK_RDM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(fd)
	to := &unix.SockaddrTIPC{Scope: unix.TIPC_CLUSTER_SCOPE,
		Addr: &unix.TIPCServiceName{Type: a2.Type, Instance: a2.Instance}}
	if err := unix.Sendto(fd, []byte("x"), 0, to); err != nil {
		t.Fatal(err)
	}
	f2.SetReadDeadline(time.Now().Add(2 * time.Second))
	b := make([]byte, 8)
	if n, err := f2.Read(b); err != nil || string(b[:n]) != "x" {
		t.Fatalf("the datagram to %v: %q %v", a2, b[:n], err)
	}
}
