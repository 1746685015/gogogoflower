package relay

import (
	"context"
	"encoding/json"
	"io"
	"log"
	"net"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

const testMaximumPayload = 64 * 1024

func TestRegisterPairAndBidirectionalTunnel(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()

	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "server-key-01")
	registerResult := readTestMessage(t, serverConnection)
	if registerResult.Type != protocol.TypeRegisterOK {
		t.Fatalf("register response type = %d, want TypeRegisterOK", registerResult.Type)
	}

	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "server-key-01")
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clientConnection)
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK {
		t.Fatalf("pair response types = (%d, %d), want TypePairOK", serverPair.Type, clientPair.Type)
	}
	if serverPair.SessionID == [16]byte{} || serverPair.SessionID != clientPair.SessionID {
		t.Fatalf("pair session IDs = (%x, %x), want matching non-zero values", serverPair.SessionID, clientPair.SessionID)
	}

	clientPayload := []byte("client-to-server")
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 3,
		SessionID: clientPair.SessionID,
		Payload:   clientPayload,
	})
	forwardedToServer := readTestMessage(t, serverConnection)
	if string(forwardedToServer.Payload) != string(clientPayload) {
		t.Fatalf("server payload = %q, want %q", forwardedToServer.Payload, clientPayload)
	}

	serverPayload := []byte("server-to-client")
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 4,
		SessionID: serverPair.SessionID,
		Payload:   serverPayload,
	})
	forwardedToClient := readTestMessage(t, clientConnection)
	if string(forwardedToClient.Payload) != string(serverPayload) {
		t.Fatalf("client payload = %q, want %q", forwardedToClient.Payload, serverPayload)
	}
}

func TestDuplicateRegistrationIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	firstConnection := dialTestEndpoint(t, address)
	defer firstConnection.Close()
	secondConnection := dialTestEndpoint(t, address)
	defer secondConnection.Close()

	sendKeyMessage(t, firstConnection, protocol.TypeRegister, 1, "duplicate-key")
	if result := readTestMessage(t, firstConnection); result.Type != protocol.TypeRegisterOK {
		t.Fatalf("first response type = %d, want TypeRegisterOK", result.Type)
	}

	sendKeyMessage(t, secondConnection, protocol.TypeRegister, 2, "duplicate-key")
	if result := readTestMessage(t, secondConnection); result.Type != protocol.TypeError {
		t.Fatalf("second response type = %d, want TypeError", result.Type)
	}
}

func TestMissingServerReturnsPairFailed(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()

	sendKeyMessage(t, connection, protocol.TypeConnect, 1, "missing-key")
	if result := readTestMessage(t, connection); result.Type != protocol.TypePairFailed {
		t.Fatalf("response type = %d, want TypePairFailed", result.Type)
	}
}

func TestPingBeforeRegistrationIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()

	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypePing,
		RequestID: 1,
	})
	if result := readTestMessage(t, connection); result.Type != protocol.TypeError {
		t.Fatalf("response type = %d, want TypeError", result.Type)
	}
}

func TestSessionMismatchIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()

	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "session-key")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "session-key")
	_ = readTestMessage(t, serverConnection)
	_ = readTestMessage(t, clientConnection)

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 3,
		SessionID: [16]byte{9, 9, 9},
		Payload:   []byte("must not cross session"),
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeError {
		t.Fatalf("response type = %d, want TypeError", result.Type)
	}

	if err := serverConnection.SetReadDeadline(time.Now().Add(100 * time.Millisecond)); err != nil {
		t.Fatalf("SetReadDeadline() error = %v", err)
	}
	if _, err := protocol.Read(serverConnection, testMaximumPayload); err == nil {
		t.Fatal("server received data from a mismatched session")
	}
}

func startTestServer(t *testing.T) (string, func()) {
	t.Helper()

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("net.Listen() error = %v", err)
	}
	relayServer, err := NewServer(Config{
		Address:        listener.Addr().String(),
		MaximumPayload: testMaximumPayload,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	}, log.New(io.Discard, "", 0))
	if err != nil {
		listener.Close()
		t.Fatalf("NewServer() error = %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- relayServer.Serve(ctx, listener)
	}()

	stop := func() {
		cancel()
		select {
		case err := <-done:
			if err != nil {
				t.Errorf("Serve() error = %v", err)
			}
		case <-time.After(2 * time.Second):
			t.Error("relay server did not stop within timeout")
		}
	}
	return listener.Addr().String(), stop
}

func dialTestEndpoint(t *testing.T, address string) net.Conn {
	t.Helper()

	connection, err := net.DialTimeout("tcp", address, time.Second)
	if err != nil {
		t.Fatalf("net.DialTimeout() error = %v", err)
	}
	if err := connection.SetDeadline(time.Now().Add(2 * time.Second)); err != nil {
		connection.Close()
		t.Fatalf("SetDeadline() error = %v", err)
	}
	return connection
}

func sendKeyMessage(t *testing.T, connection net.Conn, messageType protocol.MessageType, requestID uint64, key string) {
	t.Helper()

	payload, err := json.Marshal(KeyRequest{Key: key})
	if err != nil {
		t.Fatalf("json.Marshal() error = %v", err)
	}
	writeTestMessage(t, connection, protocol.Message{
		Type:      messageType,
		RequestID: requestID,
		Payload:   payload,
	})
}

func writeTestMessage(t *testing.T, connection net.Conn, message protocol.Message) {
	t.Helper()
	if err := protocol.Write(connection, message, testMaximumPayload); err != nil {
		t.Fatalf("protocol.Write() error = %v", err)
	}
}

func readTestMessage(t *testing.T, connection net.Conn) protocol.Message {
	t.Helper()
	message, err := protocol.Read(connection, testMaximumPayload)
	if err != nil {
		t.Fatalf("protocol.Read() error = %v", err)
	}
	return message
}
