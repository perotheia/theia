package theia

import (
	"context"
	"errors"
	"fmt"
	"os"
	"strconv"
	"sync"
	"time"

	"google.golang.org/protobuf/proto"
)

// ErrDisconnected: the peer closed the connection. The next send connects again.
var ErrDisconnected = errors.New("peer disconnected")

// Ref is a connection to one node, made on first use.
//
// Everything sent through one Ref arrives in the order it was sent, whatever the
// message types. When a send fails the message is lost and the error says so; the
// next send connects again. Nothing is ever resent silently.
//
// A context without a deadline gets one of 3 s, so a hung peer cannot hold the
// sender. A Ref is safe for concurrent use.
type Ref struct {
	name string
	addr Addr
	turn chan struct{} // held while connecting or writing

	mu      sync.Mutex
	conn    *os.File
	corr    uint32
	pending map[uint32]chan result
}

type result struct {
	payload []byte
	err     error
}

// Peer is NewRef for an address as the .art declares it. In an isolated stack
// (`theia start --instance N`, a second stack on one host) every node is bound at its
// declared instance + N, and so is the peer. On machine N of a rig nothing is added: the
// peer may be on another machine.
func Peer(name string, a Addr) *Ref {
	a.Instance += stackInstance()
	return NewRef(name, a)
}

// stackInstance is N in an isolated stack, else 0.
func stackInstance() uint32 {
	n, _ := strconv.ParseUint(os.Getenv("THEIA_PG_SUPERVISOR_INSTANCE"), 10, 32)
	return uint32(n)
}

// NewRef names a peer at exactly this address; it does not connect yet.
func NewRef(name string, a Addr) *Ref {
	return &Ref{name: name, addr: a, turn: make(chan struct{}, 1), pending: map[uint32]chan result{}}
}

// Addr is the peer's address.
func (r *Ref) Addr() Addr { return r.addr }

// Cast sends m and does not wait for it to be handled.
func (r *Ref) Cast(ctx context.Context, m proto.Message) error {
	ctx, cancel := withDefault(ctx)
	defer cancel()
	b, err := encodeFrame(kindCast, 0, m, maxPayload)
	if err == nil {
		err = r.send(ctx, b)
	}
	if err != nil {
		return fmt.Errorf("cast to %s: %w", r.name, err)
	}
	return nil
}

// Call sends req and waits for the reply:
//
//	st, err := theia.Call[*smpb.SmStateMsg](ctx, sm, &smpb.SmEmpty{})
//
// The wire has no error reply: when the peer's handler fails, the call times out.
func Call[Rep proto.Message](ctx context.Context, r *Ref, req proto.Message) (Rep, error) {
	rep := newOf[Rep]()
	if err := CallInto(ctx, r, req, rep); err != nil {
		var none Rep
		return none, err
	}
	return rep, nil
}

// CallInto is Call for a message type that the program was not built with: the reply is
// decoded into rep, which may be a dynamicpb message made from a descriptor. The size limits
// of the C++ structs are checked for such a request only if limits.Set was given them.
func CallInto(ctx context.Context, r *Ref, req, rep proto.Message) error {
	b, err := r.call(ctx, req)
	if err != nil {
		return fmt.Errorf("call %s: %w", r.name, err)
	}
	if err := proto.Unmarshal(b, rep); err != nil {
		return fmt.Errorf("call %s: reply: %w", r.name, err)
	}
	return nil
}

func (r *Ref) call(ctx context.Context, req proto.Message) ([]byte, error) {
	ctx, cancel := withDefault(ctx)
	defer cancel()
	done := make(chan result, 1)
	r.mu.Lock()
	r.corr++
	corr := r.corr
	r.pending[corr] = done
	r.mu.Unlock()
	defer func() {
		r.mu.Lock()
		delete(r.pending, corr)
		r.mu.Unlock()
	}()
	b, err := encodeFrame(kindCall, corr, req, maxPayload)
	if err == nil {
		err = r.send(ctx, b)
	}
	if err != nil {
		return nil, err
	}
	select {
	case res := <-done:
		return res.payload, res.err
	case <-ctx.Done():
		return nil, ctx.Err()
	}
}

// Close ends the connection. Pending calls fail; a later send connects again.
func (r *Ref) Close() {
	r.mu.Lock()
	c := r.conn
	r.mu.Unlock()
	if c != nil {
		r.drop(c, ErrDisconnected)
	}
}

func (r *Ref) send(ctx context.Context, b []byte) error {
	select {
	case r.turn <- struct{}{}:
	case <-ctx.Done():
		return ctx.Err()
	}
	defer func() { <-r.turn }()

	r.mu.Lock()
	c := r.conn
	r.mu.Unlock()
	if c == nil {
		var err error
		if c, err = dial(ctx, r.addr); err != nil {
			return err
		}
		r.mu.Lock()
		r.conn = c
		r.mu.Unlock()
		go r.read(c)
	}
	end, _ := ctx.Deadline()
	c.SetWriteDeadline(end)
	_, err := c.Write(b)
	if err == nil {
		return nil
	}
	if errors.Is(err, os.ErrDeadlineExceeded) {
		return fmt.Errorf("the peer does not take messages: %w", context.DeadlineExceeded)
	}
	r.drop(c, ErrDisconnected)
	return fmt.Errorf("%w: %v", ErrDisconnected, err)
}

func (r *Ref) read(c *os.File) {
	buf := make([]byte, maxMessage)
	for {
		n, err := c.Read(buf)
		if err != nil {
			r.drop(c, ErrDisconnected)
			return
		}
		f, err := decodeFrame(buf[:n])
		if err != nil || f.kind != kindReply {
			continue
		}
		r.mu.Lock()
		done := r.pending[f.corr]
		delete(r.pending, f.corr)
		r.mu.Unlock()
		if done != nil { // nil: the caller gave up
			done <- result{payload: append([]byte(nil), f.payload...)}
		}
	}
}

func (r *Ref) drop(c *os.File, why error) {
	r.mu.Lock()
	if r.conn != c {
		r.mu.Unlock()
		return
	}
	r.conn = nil
	lost := r.pending
	r.pending = map[uint32]chan result{}
	r.mu.Unlock()
	c.Close()
	for _, done := range lost {
		done <- result{err: why}
	}
}

// replyTimeout: a caller that stopped reading must not hold the node.
const replyTimeout = time.Second
