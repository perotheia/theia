package theia

import "sync"

// mailbox is a node's FIFO. It is not bounded, as in the C++ runtime: a sender never
// waits for a slow node.
type mailbox struct {
	mu     sync.Mutex
	q      []*item
	latest map[uint16]*item
	wake   chan struct{}
	closed bool
	done   uint64 // items handled
	busy   bool
}

type item struct {
	fn  func()
	key uint16 // of a keep-latest message, else 0
}

func newMailbox() *mailbox {
	return &mailbox{wake: make(chan struct{}, 1), latest: map[uint16]*item{}}
}

// put queues fn. With a key, a message of that key still waiting is replaced in place.
func (m *mailbox) put(fn func(), key uint16) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return false
	}
	if key != 0 {
		if old := m.latest[key]; old != nil {
			old.fn = fn
			return true
		}
	}
	it := &item{fn: fn, key: key}
	if key != 0 {
		m.latest[key] = it
	}
	m.q = append(m.q, it)
	m.signal()
	return true
}

func (m *mailbox) signal() {
	select {
	case m.wake <- struct{}{}:
	default:
	}
}

// close: what is queued is still handled, nothing new is taken.
func (m *mailbox) close() {
	m.mu.Lock()
	m.closed = true
	m.signal()
	m.mu.Unlock()
}

// run handles items until the mailbox is closed and empty.
func (m *mailbox) run() {
	for {
		m.mu.Lock()
		for len(m.q) == 0 {
			if m.closed {
				m.mu.Unlock()
				return
			}
			m.mu.Unlock()
			<-m.wake
			m.mu.Lock()
		}
		it := m.q[0]
		m.q[0] = nil
		m.q = m.q[1:]
		if it.key != 0 {
			delete(m.latest, it.key)
		}
		m.busy = true
		m.mu.Unlock()
		it.fn()
		m.mu.Lock()
		m.busy = false
		m.done++
		m.mu.Unlock()
	}
}

// progress says how many items were handled and whether one is being handled now.
func (m *mailbox) progress() (done uint64, busy bool) {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.done, m.busy
}
