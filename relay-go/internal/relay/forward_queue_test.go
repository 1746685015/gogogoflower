package relay

import (
	"bytes"
	"fmt"
	"net"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestForwardQueueFairnessLimitsAndOwnership(t *testing.T) {
	queue := newForwardQueue()
	source := &endpoint{}
	firstID, secondID := [16]byte{1}, [16]byte{2}
	for index := 0; index < maximumSessionForwardCount; index++ {
		if err := queue.enqueue(protocol.Message{SessionID: firstID, RequestID: uint64(index)}, source, nil); err != nil {
			t.Fatal(err)
		}
	}
	if queue.enqueue(protocol.Message{SessionID: firstID}, source, nil) == nil {
		t.Fatal("session message limit bypassed")
	}
	payload := []byte{7}
	if err := queue.enqueue(protocol.Message{SessionID: secondID, Payload: payload}, source, nil); err != nil {
		t.Fatal(err)
	}
	payload[0] = 9
	first, _ := queue.take()
	second, _ := queue.take()
	first.source.completePending()
	second.source.completePending()
	if first.message.SessionID != firstID || second.message.SessionID != secondID || second.message.Payload[0] != 7 {
		t.Fatal("round-robin fairness or payload ownership failed")
	}
	if queue.enqueue(protocol.Message{SessionID: secondID, Payload: make([]byte, maximumSessionForwardBytes)}, source, nil) == nil {
		t.Fatal("session byte limit bypassed")
	}
	queue.close()
	queue.close()
	if _, ok := queue.take(); ok || queue.enqueue(protocol.Message{}, source, nil) == nil || queue.bytes != 0 || queue.count != 0 {
		t.Fatal("closed queue retained work")
	}
}

func TestBulkForwardingReservesInteractiveCapacity(t *testing.T) {
	queue := newForwardQueue()
	defer queue.close()
	source := &endpoint{}
	sessionID := [16]byte{1}
	for index := 0; index < maximumSessionBulkCount; index++ {
		messageType := protocol.TypeFileChunk
		if index == 0 {
			messageType = protocol.TypeFileOffer
		}
		if err := queue.enqueue(protocol.Message{Type: messageType, SessionID: sessionID,
			RequestID: uint64(index + 1)}, source, nil); err != nil {
			t.Fatal(err)
		}
	}
	if queue.enqueue(protocol.Message{Type: protocol.TypeFileFinish, SessionID: sessionID}, source, nil) == nil {
		t.Fatal("file queue consumed the interactive reserve")
	}
	for index := 0; index <= interactiveBurst; index++ {
		if err := queue.enqueue(protocol.Message{Type: protocol.TypeTunnelData, SessionID: sessionID,
			RequestID: uint64(100 + index)}, source, nil); err != nil {
			t.Fatalf("full file queue rejected RDP traffic: %v", err)
		}
	}
	for _, expected := range []uint64{100, 101, 102, 103, 1, 104, 2} {
		item, ok := queue.take()
		if !ok || item.message.RequestID != expected {
			t.Fatalf("next frame should be %d, got %d", expected, item.message.RequestID)
		}
		item.source.completePending()
	}
}

func TestTunnelWaitsForQueueProgressWithinCapacity(t *testing.T) {
	queue := newForwardQueue()
	defer queue.close()
	source := &endpoint{}
	message := protocol.Message{Type: protocol.TypeTunnelData, SessionID: [16]byte{1}}
	for index := 1; index <= maximumSessionForwardCount; index++ {
		message.RequestID = uint64(index)
		if err := queue.enqueue(message, source, nil); err != nil {
			t.Fatal(err)
		}
	}
	message.RequestID++
	if err := queue.enqueueTunnel(message, source, nil, 10*time.Millisecond); err != errForwardCapacity {
		t.Fatalf("a full queue without progress must time out, got %v", err)
	}
	accepted := make(chan error, 1)
	go func() { accepted <- queue.enqueueTunnel(message, source, nil, time.Second) }()
	select {
	case err := <-accepted:
		t.Fatalf("tunnel write completed before space was available: %v", err)
	case <-time.After(10 * time.Millisecond):
	}
	first, ok := queue.take()
	if !ok || first.message.RequestID != 1 {
		t.Fatal("missing first frame")
	}
	first.source.completePending()
	select {
	case err := <-accepted:
		if err != nil {
			t.Fatalf("tunnel write failed after the queue drained: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("tunnel enqueue did not resume")
	}
	for expected := uint64(2); expected <= message.RequestID; expected++ {
		item, ok := queue.take()
		if !ok || item.message.RequestID != expected {
			t.Fatalf("frame order: expected %d, got %d", expected, item.message.RequestID)
		}
		item.source.completePending()
	}
}

func TestSlowViewerDoesNotBlockAnotherViewer(t *testing.T) {
	server, err := NewServer(Config{Address: "127.0.0.1:0", MaximumPayload: testMaximumPayload,
		PairTimeout: time.Minute, IdleTimeout: time.Minute, WriteTimeout: 3 * time.Second}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := server.sessions.Register("forward-queue-key", 1); err != nil {
		t.Fatal(err)
	}
	slowSession, _, _ := server.sessions.Pair("forward-queue-key", 2)
	healthySession, _, _ := server.sessions.Pair("forward-queue-key", 3)
	sourcePipe, sourcePeer := net.Pipe()
	slowPipe, slowPeer := net.Pipe()
	healthyPipe, healthyPeer := net.Pipe()
	defer sourcePeer.Close()
	defer slowPeer.Close()
	defer healthyPeer.Close()
	source := &endpoint{id: 1, connection: sourcePipe, serverRole: true}
	slow := &endpoint{id: 2, connection: slowPipe}
	healthy := &endpoint{id: 3, connection: healthyPipe}
	for _, current := range []*endpoint{source, slow, healthy} {
		server.endpoints.Store(current.id, current)
	}
	defer func() {
		server.closeAllEndpoints()
		done := make(chan struct{})
		go func() { server.waitGroup.Wait(); close(done) }()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("forwarding workers did not stop")
		}
	}()
	started := time.Now()
	if err := server.handleTunnelData(source, protocol.Message{Type: protocol.TypeTunnelData,
		SessionID: slowSession, Payload: []byte("blocked")}); err != nil {
		t.Fatal(err)
	}
	if time.Since(started) >= time.Second {
		t.Fatal("slow viewer blocked the sender read loop")
	}
	if err := server.handleTunnelData(source, protocol.Message{Type: protocol.TypeTunnelData,
		SessionID: healthySession, Payload: []byte("healthy")}); err != nil {
		t.Fatal(err)
	}
	_ = healthyPeer.SetReadDeadline(time.Now().Add(time.Second))
	message, err := protocol.Read(healthyPeer, testMaximumPayload)
	if err != nil || !bytes.Equal(message.Payload, []byte("healthy")) {
		t.Fatalf("healthy viewer was blocked: %v", err)
	}

	// An old queued frame must disappear when the session is replaced before its write starts.
	healthy.routeMutex.Lock()
	if err := server.enqueueForward(healthy, source, healthy, protocol.Message{Type: protocol.TypeTunnelData,
		SessionID: healthySession, Payload: []byte("obsolete")}); err != nil {
		healthy.routeMutex.Unlock()
		t.Fatal(err)
	}
	replacement, err := server.sessions.ReplaceSession(source.id, healthySession)
	healthy.routeMutex.Unlock()
	if err != nil {
		t.Fatal(err)
	}
	if err := server.handleTunnelData(source, protocol.Message{Type: protocol.TypeTunnelData,
		SessionID: replacement, Payload: []byte("replacement")}); err != nil {
		t.Fatal(err)
	}
	message, err = protocol.Read(healthyPeer, testMaximumPayload)
	if err != nil || message.SessionID != replacement || !bytes.Equal(message.Payload, []byte("replacement")) {
		t.Fatalf("obsolete queued frame leaked across replacement: %v", err)
	}
}

func TestEOFDrainsFinalQueuedReply(t *testing.T) {
	address, stop := startTestServer(t)
	defer stop()
	for iteration := 0; iteration < 20; iteration++ {
		serverConnection := dialTestEndpoint(t, address)
		clientConnection := dialTestEndpoint(t, address)
		t.Cleanup(func() { _ = serverConnection.Close(); _ = clientConnection.Close() })
		key := fmt.Sprintf("eof-final-reply-key-%d", iteration)
		sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, key)
		_ = readTestMessage(t, serverConnection)
		sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, key)
		paired := readTestMessage(t, serverConnection)
		_ = readTestMessage(t, clientConnection)
		payload := bytes.Repeat([]byte{byte(iteration + 1)}, 4096)
		writeTestMessage(t, serverConnection, protocol.Message{Type: protocol.TypeTunnelData,
			SessionID: paired.SessionID, Payload: payload})
		_ = serverConnection.Close()
		forwarded := readTestMessage(t, clientConnection)
		if forwarded.Type != protocol.TypeTunnelData || !bytes.Equal(forwarded.Payload, payload) {
			t.Fatalf("iteration %d lost the final reply before EOF", iteration)
		}
		_ = clientConnection.Close()
	}
}

func TestTaskErrorPreservesFifoOrderWithEncryptedFileFrames(t *testing.T) {
	queue := newForwardQueue()
	defer queue.close()
	source := &endpoint{}
	sessionID := [16]byte{0x42}
	sequence := []struct {
		kind protocol.MessageType
		id   uint64
	}{
		{protocol.TypeFileChunk, 1},
		{protocol.TypeTaskError, 2},
		{protocol.TypeFileChunk, 3},
	}
	for _, entry := range sequence {
		if err := queue.enqueue(protocol.Message{
			Type:      entry.kind,
			SessionID: sessionID,
			RequestID: entry.id,
		}, source, nil); err != nil {
			t.Fatalf("enqueue(%d) failed: %v", entry.id, err)
		}
	}
	for _, expected := range sequence {
		item, ok := queue.take()
		if !ok || item.message.Type != expected.kind || item.message.RequestID != expected.id {
			t.Fatalf("dequeued (%v, %d), want (%v, %d)", item.message.Type, item.message.RequestID, expected.kind, expected.id)
		}
		item.source.completePending()
	}
}
