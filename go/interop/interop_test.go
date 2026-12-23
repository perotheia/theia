// The Go runtime against the C++ runtime, under the real supervisor: peer/peer.cc and a Go
// child are supervised processes, this test is a third Theia process beside them.
//
// Bazel passes the two binaries. By hand:
//
//	INTEROP_PEER=… INTEROP_SUPERVISOR=… go test ./interop
package interop

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync/atomic"
	"syscall"
	"testing"
	"time"

	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protodesc"
	"google.golang.org/protobuf/reflect/protoreflect"
	"google.golang.org/protobuf/types/dynamicpb"

	theia "github.com/perotheia/theia/go"
	"github.com/perotheia/theia/go/internal/tipctest"
)

var (
	peerAt  = theia.Addr{Type: 0xD0020001}
	hereAt  = theia.Addr{Type: 0xD0020002}
	childAt = theia.Addr{Type: 0xD0020003}
)

func TestMain(m *testing.M) {
	if os.Getenv("INTEROP_CHILD") != "" {
		os.Exit(child())
	}
	os.Exit(tipctest.Main(m))
}

// child is the supervised Go process.
func child() int {
	p := theia.NewProcess("go_child")
	n := p.Node("go_child", childAt)
	theia.OnCall(n, func(a *Ask) (*Told, error) {
		switch a.What {
		case 5:
			select {} // stuck for good
		case 6:
			os.Exit(3)
		}
		return &Told{Count: uint32(os.Getpid())}, nil
	})
	return p.Run()
}

func binary(t *testing.T, env string) string {
	p := os.Getenv(env)
	if p == "" {
		if os.Getenv("THEIA_REQUIRE_TIPC") != "" {
			t.Fatal(env + " is not set")
		}
		t.Skip(env + " is not set")
	}
	if !filepath.IsAbs(p) {
		p = filepath.Join(os.Getenv("TEST_SRCDIR"), os.Getenv("TEST_WORKSPACE"), p)
	}
	return p
}

func within(t *testing.T, d time.Duration) context.Context {
	c, cancel := context.WithTimeout(context.Background(), d)
	t.Cleanup(cancel)
	return c
}

func ask(t *testing.T, r *theia.Ref, what uint32, d time.Duration) (*Told, error) {
	return theia.Call[*Told](within(t, d), r, &Ask{What: what})
}

func samples() []*All {
	full := &All{B: true, U32: math.MaxUint32, I32: math.MinInt32, S32: math.MinInt32,
		U64: math.MaxUint64, I64: math.MinInt64, S64: math.MinInt64, F: -1.5e38, D: math.SmallestNonzeroFloat64,
		Text: strings.Repeat("ä", 15), Raw: make([]byte, 64), Col: Colour_Colour_BLUE,
		Part:  &Part{Label: strings.Repeat("p", 15), N: -1},
		Nums:  []uint32{0, 1, 127, 128, 16383, 16384, 1 << 31, math.MaxUint32},
		Parts: []*Part{{Label: "a", N: 1}, {}, {N: math.MaxInt32}, {Label: "d"}},
		Words: []string{"one", "", strings.Repeat("w", 15)}}
	for i := range full.Raw {
		full.Raw[i] = byte(i * 5)
	}
	out := []*All{{}, full, {F: float32(math.Inf(1)), D: math.Inf(-1), S32: math.MaxInt32, S64: math.MaxInt64}}
	r := rand.New(rand.NewPCG(1, 2))
	for range 200 {
		m := &All{B: r.IntN(2) == 0, U32: r.Uint32(), I32: int32(r.Uint32()), S32: int32(r.Uint32()),
			U64: r.Uint64(), I64: int64(r.Uint64()), S64: int64(r.Uint64() >> r.IntN(64)), F: r.Float32(), D: r.NormFloat64(),
			Text: strings.Repeat("t", r.IntN(32)), Col: Colour_Colour_RED}
		for range r.IntN(9) {
			m.Nums = append(m.Nums, r.Uint32()>>r.IntN(32))
		}
		for range r.IntN(5) {
			m.Parts = append(m.Parts, &Part{Label: strings.Repeat("l", r.IntN(16)), N: int32(r.Uint32())})
		}
		out = append(out, m)
	}
	return out
}

func TestInterop(t *testing.T) {
	tipctest.Need(t)
	peerBin, supBin := binary(t, "INTEROP_PEER"), binary(t, "INTEROP_SUPERVISOR")
	self, _ := os.Executable()

	dir := t.TempDir()
	worker := func(name string, bin string, a theia.Addr, env map[string]string) map[string]any {
		return map[string]any{"name": name, "type": "worker", "restart": "permanent", "shutdown": 2000,
			"start_cmd": []string{bin}, "env": env,
			"nodes": []any{map[string]any{"name": name, "reporting": true, "tipc_instance": "0",
				"tipc_type": "0x" + strings.ToUpper(hex(a.Type))}}}
	}
	manifest, _ := json.Marshal(map[string]any{"name": "root", "machine": "m", "strategy": "one_for_one",
		"max_restarts": 5, "max_seconds": 5, "children": []any{
			worker("cxx_peer", peerBin, peerAt, nil),
			worker("go_child", self, childAt, map[string]string{"INTEROP_CHILD": "1"})}})
	file := filepath.Join(dir, "executor.json")
	os.WriteFile(file, manifest, 0o600)
	log, _ := os.Create(filepath.Join(dir, "sup.log"))
	sup := exec.Command(supBin)
	sup.Env = append(os.Environ(), "THEIA_SUPERVISOR_MANIFEST="+file, "THEIA_INSTALL_DIR="+dir, "THEIA_ROOT_DIR="+dir)
	sup.Dir, sup.Stdout, sup.Stderr = dir, log, log
	if err := sup.Start(); err != nil {
		t.Fatal(err)
	}
	supDone := make(chan error, 1)
	go func() { supDone <- sup.Wait() }()
	t.Cleanup(func() {
		sup.Process.Kill()
		if t.Failed() {
			b, _ := os.ReadFile(log.Name())
			t.Logf("supervisor log:\n%s", b[max(0, len(b)-6000):])
		}
	})

	// This process: go_node, a member of Seq's group and a sender to All's.
	p := theia.NewProcess("go_node")
	n := p.Node("go_node", hereAt)
	back := make(chan *All, 1000)
	var count, late, next atomic.Uint32
	seq := func(i uint32) {
		count.Add(1)
		if i < next.Load() {
			late.Add(1)
		}
		next.Store(i + 1)
	}
	reset := func() { count.Store(0); late.Store(0); next.Store(0) }
	theia.OnCast(n, func(m *All) { back <- m })
	theia.OnCast(n, func(m *Seq) { seq(m.N) })
	theia.OnCast(n, func(m *Seq2) { seq(m.N) })
	theia.OnCall(n, func(a *Ask) (*Told, error) { return &Told{Count: a.What + 1, Late: 7}, nil })
	up := make(chan error, 1)
	seen := make(chan string, 20) // the C++ node's address
	n.OnInit(func() error {
		err := errors.Join(n.WatchAddrs(peerAt.Type, 0, 9, func(a theia.Addr, up bool) { seen <- fmt.Sprint(a, up) }),
			theia.Join[*Seq](n.Context(), n), theia.Watch[*All](n.Context(), n))
		up <- err
		return err
	})
	// Two nodes of one process that watch one group: each is told of every change.
	n2 := p.Node("go_second", theia.Addr{Type: hereAt.Type, Instance: 1})
	ran := make(chan int, 1)
	go func() { ran <- p.Run() }()
	if err := <-up; err != nil {
		t.Fatal(err)
	}
	peer, goChild := theia.NewRef("cxx_peer", peerAt), theia.NewRef("go_child", childAt)

	same := func(t *testing.T, send func(*All) error) {
		t.Helper()
		for i, m := range samples() {
			if err := send(m); err != nil {
				t.Fatalf("sample %d: %v", i, err)
			}
			select {
			case got := <-back:
				if !proto.Equal(got, m) {
					t.Fatalf("sample %d\nsent %v\n got %v", i, m, got)
				}
			case <-time.After(2 * time.Second):
				t.Fatalf("sample %d did not come back: %v", i, m)
			}
		}
	}
	members := func(t *testing.T, want int) {
		t.Helper()
		for range 60 {
			if len(theia.Members[*All](n)) == want {
				return
			}
			time.Sleep(50 * time.Millisecond)
		}
		t.Fatalf("members of All: %v, want %d", theia.Members[*All](n), want)
	}

	t.Run("cast, every field kind", func(t *testing.T) {
		same(t, func(m *All) error { return peer.Cast(within(t, time.Second), m) })
	})
	t.Run("broadcast, every field kind", func(t *testing.T) {
		members(t, 1)
		for i := 0; len(back) == 0; i++ { // the supervisor lists a member just before it listens
			if i == 40 {
				t.Fatal("no broadcast came back")
			}
			n.Broadcast(&All{U32: 1})
			time.Sleep(50 * time.Millisecond)
		}
		for len(back) > 0 {
			<-back
		}
		same(t, func(m *All) error { return n.Broadcast(m) })
	})
	t.Run("call, 40,000 bytes each way", func(t *testing.T) {
		m := &Big{Data: []byte(strings.Repeat("0123456789", 4000))}
		got, err := theia.Call[*Big](within(t, 2*time.Second), peer, m)
		if err != nil || !proto.Equal(got, m) {
			t.Errorf("%d bytes back, %v", len(got.GetData()), err)
		}
	})
	t.Run("order of two types, Go to C++", func(t *testing.T) {
		ask(t, peer, 1, time.Second)
		for i := range uint32(2000) {
			var m proto.Message = &Seq{N: i}
			if i%2 == 1 {
				m = &Seq2{N: i}
			}
			if err := peer.Cast(within(t, time.Second), m); err != nil {
				t.Fatal(err)
			}
		}
		if got, err := ask(t, peer, 1, 2*time.Second); err != nil || got.Count != 2000 || got.Late != 0 {
			t.Errorf("%v, %v", got, err)
		}
	})
	t.Run("order of two types, C++ to Go", func(t *testing.T) {
		reset()
		if got, err := ask(t, peer, 2, 5*time.Second); err != nil || got.Count != 2000 {
			t.Fatalf("%v, %v", got, err)
		}
		time.Sleep(300 * time.Millisecond)
		if count.Load() != 2000 || late.Load() != 0 {
			t.Errorf("received %d of 2000, %d late", count.Load(), late.Load())
		}
	})
	t.Run("broadcast, C++ to Go", func(t *testing.T) {
		reset()
		if got, err := ask(t, peer, 3, 5*time.Second); err != nil || got.Count != 200 || got.Late != 1 {
			t.Fatalf("%v, %v; want 200 sent to 1 member", got, err)
		}
		time.Sleep(300 * time.Millisecond)
		if count.Load() != 200 || late.Load() != 0 {
			t.Errorf("received %d of 200, %d late", count.Load(), late.Load())
		}
	})
	t.Run("C++ calls Go", func(t *testing.T) {
		if got, err := ask(t, peer, 4, 2*time.Second); err != nil || got.Count != 41 || got.Late != 7 {
			t.Errorf("%v, %v", got, err)
		}
	})
	t.Run("a sleeping C++ node", func(t *testing.T) {
		start := time.Now()
		if _, err := ask(t, peer, 5, 300*time.Millisecond); !errors.Is(err, context.DeadlineExceeded) {
			t.Error(err)
		}
		if d := time.Since(start); d > time.Second {
			t.Errorf("held for %v", d)
		}
		if _, err := ask(t, peer, 1, 3*time.Second); err != nil {
			t.Error("afterwards:", err)
		}
	})
	// Nina calls a plugin she was not built with: only the descriptors are known.
	t.Run("call with messages made from descriptors", func(t *testing.T) {
		fd, err := protodesc.NewFile(protodesc.ToFileDescriptorProto(File_interop_proto), nil)
		if err != nil {
			t.Fatal(err)
		}
		make := func(name protoreflect.Name) *dynamicpb.Message {
			return dynamicpb.NewMessage(fd.Messages().ByName(name))
		}
		req, rep := make("Big"), make("Big")
		data := req.Descriptor().Fields().ByName("data")
		req.Set(data, protoreflect.ValueOfBytes([]byte("Radio Paradise")))
		if err := theia.CallInto(within(t, 2*time.Second), peer, req, rep); err != nil {
			t.Fatal(err)
		}
		if got := string(rep.Get(data).Bytes()); got != "Radio Paradise" {
			t.Errorf("reply %q", got)
		}
		if err := theia.CallInto(within(t, 100*time.Millisecond), theia.NewRef("nobody", theia.Addr{Type: 0xD0020009}),
			req, rep); !errors.Is(err, context.DeadlineExceeded) {
			t.Error("a peer that is not there:", err)
		}
	})
	t.Run("two watchers of one group", func(t *testing.T) {
		ctx := within(t, 5*time.Second)
		if err := errors.Join(theia.Watch[*Seq2](ctx, n), theia.Watch[*Seq2](ctx, n2)); err != nil {
			t.Fatal(err)
		}
		for _, want := range []int{1, 0} {
			change := theia.Join[*Seq2]
			if want == 0 {
				change = theia.Leave[*Seq2]
			}
			if err := change(ctx, n); err != nil {
				t.Fatal(err)
			}
			for i := 0; ; i++ {
				a, b := len(theia.Members[*Seq2](n)), len(theia.Members[*Seq2](n2))
				if a == want && b == want {
					break
				}
				if i == 40 {
					t.Fatalf("one node sees %d members, the other %d, want %d", a, b, want)
				}
				time.Sleep(25 * time.Millisecond)
			}
		}
	})
	t.Run("the C++ node is restarted", func(t *testing.T) {
		watch := func(want string) {
			t.Helper()
			select {
			case got := <-seen:
				if got != want {
					t.Errorf("the watch says %q, want %q", got, want)
				}
			case <-time.After(5 * time.Second):
				t.Errorf("the watch says nothing, want %q", want)
			}
		}
		watch(fmt.Sprint(peerAt, true))
		if len(seen) != 0 {
			t.Error("more than one event for one start:", <-seen)
		}
		ask(t, peer, 6, time.Second)
		watch(fmt.Sprint(peerAt, false))
		watch(fmt.Sprint(peerAt, true))
		if _, err := ask(t, peer, 1, 5*time.Second); err != nil {
			t.Fatal("the Ref did not recover:", err)
		}
		for i := 0; ; i++ { // it joins again; the supervisor drops the dead member after 3 s
			for len(back) > 0 {
				<-back
			}
			n.Broadcast(&All{U32: 5})
			time.Sleep(200 * time.Millisecond)
			if len(theia.Members[*All](n)) == 1 && len(back) == 1 {
				break
			}
			if i == 40 {
				t.Fatalf("members %v, %d came back", theia.Members[*All](n), len(back))
			}
		}
	})

	t.Run("a second process at a served address", func(t *testing.T) {
		for _, a := range []theia.Addr{peerAt, childAt} { // held by C++, held by Go
			q := theia.NewProcess("second")
			q.Node("second", a)
			if rc := q.Run(); rc != theia.ExitAddressTaken {
				t.Errorf("%v: exit code %d", a, rc)
			}
		}
		// And a C++ process at the address of this one.
		c := exec.Command(peerBin, fmt.Sprintf("--tipc=cxx_peer=0x%X:0", hereAt.Type))
		if err := c.Run(); c.ProcessState.ExitCode() != 1 { // peer.cc's own code when not bound
			t.Errorf("the C++ process: %v", err)
		}
		if _, err := ask(t, peer, 1, time.Second); err != nil {
			t.Error("the first one:", err)
		}
	})

	pid := func(t *testing.T, d time.Duration) uint32 {
		t.Helper()
		got, err := ask(t, goChild, 0, d)
		if err != nil {
			t.Fatal(err)
		}
		return got.Count
	}
	t.Run("the Go child is restarted after a crash", func(t *testing.T) {
		old := pid(t, 2*time.Second)
		ask(t, goChild, 6, time.Second)
		if now := pid(t, 5*time.Second); now == old {
			t.Error("same process")
		}
	})
	t.Run("the Go child is restarted when a handler hangs", func(t *testing.T) {
		old := pid(t, 2*time.Second)
		ask(t, goChild, 5, 100*time.Millisecond)
		for range 24 {
			if got, err := ask(t, goChild, 0, 500*time.Millisecond); err == nil && got.Count != old {
				return
			}
			time.Sleep(200 * time.Millisecond)
		}
		t.Error("still the stuck process")
	})
	t.Run("SIGTERM stops the Go child cleanly", func(t *testing.T) {
		start := time.Now()
		sup.Process.Signal(syscall.SIGTERM)
		select {
		case err := <-supDone:
			if err != nil {
				t.Error(err)
			}
		case <-time.After(8 * time.Second):
			t.Fatal("the supervisor did not stop")
		}
		b, _ := os.ReadFile(log.Name())
		if s := string(b); !strings.Contains(s, "[#go_child] stopping signal=terminated") || strings.Contains(s, "SIGKILL") {
			t.Error("the child did not stop by itself")
		}
		t.Logf("stopped in %v", time.Since(start).Round(time.Millisecond))
	})
	p.Stop()
	if rc := <-ran; rc != 0 {
		t.Errorf("this process: exit code %d", rc)
	}
}

func hex(v uint32) string {
	const d = "0123456789abcdef"
	b := make([]byte, 8)
	for i := range b {
		b[7-i] = d[v>>(4*i)&15]
	}
	return string(b)
}
