package relay

import (
	"errors"
	"sync"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

const (
	maximumForwardBytes           = 8 * 1024 * 1024
	maximumForwardMessages        = 1024
	maximumSessionForwardBytes    = 1024 * 1024
	maximumSessionForwardCount    = 128
	maximumBulkForwardBytes       = 6 * 1024 * 1024
	maximumBulkForwardCount       = 768
	maximumSessionBulkBytes       = 768 * 1024
	maximumSessionBulkCount       = 96
	interactiveBurst              = 4
	maximumTunnelQueueWait        = 500 * time.Millisecond
	maximumServerForwardQueueWait = 250 * time.Millisecond
	maximumServerBulkQueueWait    = 150 * time.Millisecond
)

var errForwardCapacity = errors.New("endpoint forwarding queue capacity reached")

type forwardMessage struct {
	message protocol.Message
	client  *endpoint
	source  *endpoint
}

type sessionForwardQueue struct {
	interactive []forwardMessage
	bulk        []forwardMessage
	bytes       int
	bulkBytes   int
	burst       int
}

type forwardQueue struct {
	mutex     sync.Mutex
	sessions  map[[16]byte]*sessionForwardQueue
	ready     [][16]byte
	bytes     int
	count     int
	bulkBytes int
	bulkCount int
	wake      chan struct{}
	space     chan struct{}
	stopped   chan struct{}
	closed    bool
}

func newForwardQueue() *forwardQueue {
	return &forwardQueue{
		sessions: make(map[[16]byte]*sessionForwardQueue),
		wake:     make(chan struct{}, 1),
		space:    make(chan struct{}),
		stopped:  make(chan struct{}),
	}
}

func isBulkForward(messageType protocol.MessageType) bool {
	switch messageType {
	case protocol.TypeFileOffer, protocol.TypeFileAccept, protocol.TypeFileChunk,
		protocol.TypeFileAck, protocol.TypeFileFinish, protocol.TypeFileVerify, protocol.TypeFileCancel,
		protocol.TypeFileListRequest, protocol.TypeFileListResult, protocol.TypeFilePullRequest,
		protocol.TypeTaskError, protocol.TypeDiagnosticRequest, protocol.TypeDiagnosticResult:
		return true
	default:
		return false
	}
}

func (queue *forwardQueue) enqueue(message protocol.Message, source *endpoint, client *endpoint) error {
	err, _ := queue.enqueueOrWaitChannel(message, source, client)
	return err
}

func (queue *forwardQueue) enqueueOrWaitChannel(message protocol.Message, source *endpoint, client *endpoint) (error, <-chan struct{}) {
	queue.mutex.Lock()
	defer queue.mutex.Unlock()
	if queue.closed {
		return errCloseRequested, nil
	}
	current := queue.sessions[message.SessionID]
	size := len(message.Payload) + protocol.HeaderSize
	bulk := isBulkForward(message.Type)
	if size > maximumForwardBytes-queue.bytes || queue.count >= maximumForwardMessages ||
		size > maximumSessionForwardBytes ||
		(current != nil && (len(current.interactive)+len(current.bulk) >= maximumSessionForwardCount ||
			size > maximumSessionForwardBytes-current.bytes)) {
		return errForwardCapacity, queue.space
	}
	if bulk && (size > maximumBulkForwardBytes-queue.bulkBytes || queue.bulkCount >= maximumBulkForwardCount ||
		size > maximumSessionBulkBytes ||
		(current != nil && (len(current.bulk) >= maximumSessionBulkCount || size > maximumSessionBulkBytes-current.bulkBytes))) {
		return errForwardCapacity, queue.space
	}
	if current == nil {
		current = &sessionForwardQueue{}
		queue.sessions[message.SessionID] = current
		queue.ready = append(queue.ready, message.SessionID)
	}
	message.Payload = append([]byte(nil), message.Payload...)
	source.addPending()
	queued := forwardMessage{message: message, client: client, source: source}
	if bulk {
		current.bulk = append(current.bulk, queued)
		current.bulkBytes += size
		queue.bulkBytes += size
		queue.bulkCount++
	} else {
		current.interactive = append(current.interactive, queued)
	}
	current.bytes += size
	queue.bytes += size
	queue.count++
	select {
	case queue.wake <- struct{}{}:
	default:
	}
	return nil, nil
}

// Give the receiver a bounded interval to drain a burst without growing the queue.
func (queue *forwardQueue) enqueueTunnel(message protocol.Message, source *endpoint, client *endpoint, wait time.Duration) error {
	err, space := queue.enqueueOrWaitChannel(message, source, client)
	if err != errForwardCapacity {
		return err
	}
	timer := time.NewTimer(wait)
	defer timer.Stop()
	for err == errForwardCapacity {
		select {
		case <-queue.stopped:
			return errCloseRequested
		case <-timer.C:
			return errForwardCapacity
		case <-space:
			err, space = queue.enqueueOrWaitChannel(message, source, client)
		}
	}
	return err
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
	// Preserve order within each lane and leave room for file progress under sustained RDP traffic.
	bulk := len(current.bulk) != 0 && (len(current.interactive) == 0 || current.burst >= interactiveBurst)
	lane := &current.interactive
	if bulk {
		lane = &current.bulk
		current.burst = 0
	} else if len(current.bulk) != 0 {
		current.burst++
	}
	message := (*lane)[0]
	(*lane)[0] = forwardMessage{}
	*lane = (*lane)[1:]
	size := len(message.message.Payload) + protocol.HeaderSize
	if bulk {
		current.bulkBytes -= size
		queue.bulkBytes -= size
		queue.bulkCount--
	}
	current.bytes -= size
	queue.bytes -= size
	queue.count--
	if len(current.interactive) != 0 || len(current.bulk) != 0 {
		queue.ready = append(queue.ready, id)
	} else {
		delete(queue.sessions, id)
	}
	close(queue.space)
	queue.space = make(chan struct{})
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
		for _, lane := range [2][]forwardMessage{session.interactive, session.bulk} {
			for _, message := range lane {
				message.source.completePending()
			}
		}
	}
	queue.sessions = nil
	queue.ready = nil
	queue.count = 0
	queue.bytes = 0
	queue.bulkCount = 0
	queue.bulkBytes = 0
	close(queue.stopped)
}

func (server *Server) enqueueForward(destination *endpoint, source *endpoint, client *endpoint, message protocol.Message) error {
	destination.forwardMutex.Lock()
	if destination.forwardClosed {
		destination.forwardMutex.Unlock()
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
	queue := destination.forwardQueue
	destination.forwardMutex.Unlock()
	if !source.serverRole {
		return queue.enqueueTunnel(message, source, client, maximumTunnelQueueWait)
	}
	if message.Type == protocol.TypeTunnelData {
		return queue.enqueueTunnel(message, source, client, maximumServerForwardQueueWait)
	}
	return queue.enqueueTunnel(message, source, client, maximumServerBulkQueueWait)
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
