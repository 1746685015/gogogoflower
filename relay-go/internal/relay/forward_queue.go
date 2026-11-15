package relay

import (
	"errors"
	"sync"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

const (
	maximumForwardBytes        = 8 * 1024 * 1024
	maximumForwardMessages     = 256
	maximumSessionForwardBytes = 1024 * 1024
	maximumSessionForwardCount = 32
)

var errForwardCapacity = errors.New("endpoint forwarding queue capacity reached")

type forwardMessage struct {
	message protocol.Message
	client  *endpoint
	source  *endpoint
}

type sessionForwardQueue struct {
	messages []forwardMessage
	bytes    int
}

type forwardQueue struct {
	mutex    sync.Mutex
	sessions map[[16]byte]*sessionForwardQueue
	ready    [][16]byte
	bytes    int
	count    int
	wake     chan struct{}
	stopped  chan struct{}
	closed   bool
}

func newForwardQueue() *forwardQueue {
	return &forwardQueue{sessions: make(map[[16]byte]*sessionForwardQueue),
		wake: make(chan struct{}, 1), stopped: make(chan struct{})}
}

func (queue *forwardQueue) enqueue(message protocol.Message, source *endpoint, client *endpoint) error {
	queue.mutex.Lock()
	defer queue.mutex.Unlock()
	if queue.closed {
		return errCloseRequested
	}
	current := queue.sessions[message.SessionID]
	size := len(message.Payload) + protocol.HeaderSize
	if size > maximumForwardBytes-queue.bytes || queue.count >= maximumForwardMessages ||
		size > maximumSessionForwardBytes ||
		(current != nil && (len(current.messages) >= maximumSessionForwardCount ||
			size > maximumSessionForwardBytes-current.bytes)) {
		return errForwardCapacity
	}
	if current == nil {
		current = &sessionForwardQueue{}
		queue.sessions[message.SessionID] = current
		queue.ready = append(queue.ready, message.SessionID)
	}
	message.Payload = append([]byte(nil), message.Payload...)
	source.addPending()
	current.messages = append(current.messages, forwardMessage{message: message, client: client, source: source})
	current.bytes += size
	queue.bytes += size
	queue.count++
	select {
	case queue.wake <- struct{}{}:
	default:
	}
	return nil
}

func (queue *forwardQueue) take() (forwardMessage, bool) {
	queue.mutex.Lock()
	defer queue.mutex.Unlock()
	if queue.closed || len(queue.ready) == 0 {
		return forwardMessage{}, false
	}
	id := queue.ready[0]
	queue.ready = queue.ready[1:]
	current := queue.sessions[id]
	message := current.messages[0]
	current.messages[0] = forwardMessage{}
	current.messages = current.messages[1:]
	size := len(message.message.Payload) + protocol.HeaderSize
	current.bytes -= size
	queue.bytes -= size
	queue.count--
	if len(current.messages) != 0 {
		queue.ready = append(queue.ready, id)
	} else {
		delete(queue.sessions, id)
	}
	return message, true
}

func (queue *forwardQueue) close() {
	queue.mutex.Lock()
	defer queue.mutex.Unlock()
	if queue.closed {
		return
	}
	queue.closed = true
	for _, session := range queue.sessions {
		for _, message := range session.messages {
			message.source.completePending()
		}
	}
	queue.sessions = nil
	queue.ready = nil
	queue.count = 0
	queue.bytes = 0
	close(queue.stopped)
}

func (server *Server) enqueueForward(destination *endpoint, source *endpoint, client *endpoint, message protocol.Message) error {
	destination.forwardMutex.Lock()
	defer destination.forwardMutex.Unlock()
	if destination.forwardClosed {
		return errCloseRequested
	}
	if destination.forwardQueue == nil {
		destination.forwardQueue = newForwardQueue()
		queue := destination.forwardQueue
		server.waitGroup.Add(1)
		go func() {
			defer server.waitGroup.Done()
			server.runForwardQueue(destination, queue)
		}()
	}
	return destination.forwardQueue.enqueue(message, source, client)
}

func (server *Server) runForwardQueue(destination *endpoint, queue *forwardQueue) {
	for {
		select {
		case <-queue.stopped:
			return
		case <-queue.wake:
		}
		for {
			queued, ok := queue.take()
			if !ok {
				break
			}
			// Serialize writes with session replacement. The sender read loop only enqueues.
			queued.client.routeMutex.Lock()
			_, active := server.sessions.Peer(destination.id, queued.message.SessionID)
			var err error
			if active {
				err = destination.send(server.config, queued.message)
			}
			queued.client.routeMutex.Unlock()
			queued.source.completePending()
			if err != nil {
				destination.close()
				return
			}
		}
	}
}

func (current *endpoint) addPending() {
	current.pendingMutex.Lock()
	defer current.pendingMutex.Unlock()
	if current.pendingCount == 0 {
		current.pendingIdle = make(chan struct{})
	}
	current.pendingCount++
}

func (current *endpoint) completePending() {
	current.pendingMutex.Lock()
	defer current.pendingMutex.Unlock()
	current.pendingCount--
	if current.pendingCount == 0 {
		close(current.pendingIdle)
	}
}

// No new messages originate from the read loop once its deferred cleanup starts.
// Finish accepted forwards before EOF removes their routes and closes peers.
func (current *endpoint) waitForPending(timeout time.Duration) {
	current.pendingMutex.Lock()
	idle := current.pendingIdle
	count := current.pendingCount
	current.pendingMutex.Unlock()
	if count == 0 {
		return
	}
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case <-idle:
	case <-timer.C:
	}
}
