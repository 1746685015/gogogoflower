package relay

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

const testMaximumPayload = 64 * 1024

var testHelloConnections sync.Map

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

func TestOneTimePairingTokenCanRotateWithoutDroppingSessions(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload: testMaximumPayload,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	})
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	firstClient := dialTestEndpoint(t, address)
	defer firstClient.Close()
	secondClient := dialTestEndpoint(t, address)
	defer secondClient.Close()
	firstToken := "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
	secondToken := "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100"

	rejectRegister := func(requestID uint64, token string) {
		t.Helper()
		sendTokenMessage(t, serverConnection, protocol.TypeRegister, requestID, token, 60, 1)
		frame := readTestMessage(t, serverConnection)
		if frame.RequestID != requestID || decodeErrorResponse(t, frame).Code != "INVALID_REGISTER_REQUEST" {
			t.Fatalf("register request %d was not rejected with INVALID_REGISTER_REQUEST", requestID)
		}
	}
	rejectRegister(0, firstToken)
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, firstToken, 60, 1)
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
		t.Fatalf("register response type = %d, want TypeRegisterOK", result.Type)
	}
	sendTokenMessage(t, firstClient, protocol.TypeConnect, 2, firstToken, 0, 0)
	firstServerPair := readTestMessage(t, serverConnection)
	firstClientPair := readTestMessage(t, firstClient)
	if firstServerPair.Type != protocol.TypePairOK || firstClientPair.Type != protocol.TypePairOK {
		t.Fatal("first one-time token did not pair")
	}

	// A duplicate request must not make its consumed token usable again.
	rejectRegister(1, firstToken)
	sendTokenMessage(t, secondClient, protocol.TypeConnect, 3, firstToken, 0, 0)
	if response := decodeErrorResponse(t, readTestMessage(t, secondClient)); response.Code != "SERVER_UNAVAILABLE" {
		t.Fatalf("reused token error code = %q, want SERVER_UNAVAILABLE", response.Code)
	}
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 4, secondToken, 60, 1)
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
		t.Fatalf("rotation response type = %d, want TypeRegisterOK", result.Type)
	}
	// Neither an older request nor different data with the same ID may replace the new token.
	rejectRegister(1, firstToken)
	rejectRegister(4, firstToken)
	sendTokenMessage(t, secondClient, protocol.TypeConnect, 5, secondToken, 0, 0)
	secondServerPair := readTestMessage(t, serverConnection)
	secondClientPair := readTestMessage(t, secondClient)
	if secondServerPair.Type != protocol.TypePairOK || secondClientPair.Type != protocol.TypePairOK {
		t.Fatal("rotated one-time token did not pair")
	}
	if firstServerPair.SessionID == secondServerPair.SessionID {
		t.Fatal("token rotation reused an existing session ID")
	}

	firstSessionPayload := []byte("first-session-remains-active")
	writeTestMessage(t, firstClient, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 6,
		SessionID: firstClientPair.SessionID,
		Payload:   firstSessionPayload,
	})
	forwarded := readTestMessage(t, serverConnection)
	if forwarded.Type != protocol.TypeTunnelData || forwarded.SessionID != firstClientPair.SessionID ||
		!bytes.Equal(forwarded.Payload, firstSessionPayload) {
		t.Fatalf("first session was not preserved after token rotation: %#v", forwarded)
	}
}

func TestKeyExchangeMessagesAreOpaqueAndBidirectional(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "key-exchange-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	tests := []struct {
		name        string
		messageType protocol.MessageType
		source      net.Conn
		destination net.Conn
	}{
		{name: "server commit", messageType: protocol.TypeKeyCommit, source: serverConnection, destination: clientConnection},
		{name: "client reveal", messageType: protocol.TypeKeyReveal, source: clientConnection, destination: serverConnection},
		{name: "server confirmation", messageType: protocol.TypeKeyConfirmation, source: serverConnection, destination: clientConnection},
		{name: "client reject", messageType: protocol.TypeKeyReject, source: clientConnection, destination: serverConnection},
		{name: "server ready", messageType: protocol.TypeTransportReady, source: serverConnection, destination: clientConnection},
		{name: "client ready", messageType: protocol.TypeTransportReady, source: clientConnection, destination: serverConnection},
	}
	for index, test := range tests {
		payload := []byte{byte(index + 1), 0xA5}
		writeTestMessage(t, test.source, protocol.Message{
			Type:      test.messageType,
			RequestID: uint64(index + 10),
			SessionID: sessionID,
			Payload:   payload,
		})
		forwarded := readTestMessage(t, test.destination)
		if forwarded.Type != test.messageType || forwarded.RequestID != uint64(index+10) ||
			forwarded.SessionID != sessionID || !bytes.Equal(forwarded.Payload, payload) {
			t.Fatalf("%s forwarded message = %#v", test.name, forwarded)
		}
	}
}

func TestStreamStartupMessagesEnforceDirection(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()
	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "startup-direction-key")
	defer serverConnection.Close()
	defer clientConnection.Close()
	for _, messageType := range []protocol.MessageType{protocol.TypeViewerReady, protocol.TypeStreaming} {
		source, destination := clientConnection, serverConnection
		if messageType == protocol.TypeStreaming {
			source, destination = serverConnection, clientConnection
		}
		message := protocol.Message{Type: messageType, RequestID: 2, SessionID: sessionID, Payload: []byte("opaque")}
		writeTestMessage(t, source, message)
		if forwarded := readTestMessage(t, destination); forwarded.Type != messageType ||
			!bytes.Equal(forwarded.Payload, message.Payload) {
			t.Fatal("startup message was not forwarded to its session peer")
		}
		writeTestMessage(t, destination, message)
		if response := decodeErrorResponse(t, readTestMessage(t, destination)); response.Code != "NOT_AUTHORIZED" {
			t.Fatalf("reverse startup message response = %q, want NOT_AUTHORIZED", response.Code)
		}
	}
}

func TestScopedServerClosePreservesOtherViewer(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()
	serverConnection, firstClient, firstSession := pairTestEndpoints(t, address, "scoped-close-key")
	defer serverConnection.Close()
	defer firstClient.Close()
	secondClient := dialTestEndpoint(t, address)
	defer secondClient.Close()
	sendKeyMessage(t, secondClient, protocol.TypeConnect, 3, "scoped-close-key")
	secondPair := readTestMessage(t, secondClient)
	if secondPair.Type != protocol.TypePairOK || readTestMessage(t, serverConnection).Type != protocol.TypePairOK {
		t.Fatal("second viewer was not paired")
	}

	writeTestMessage(t, serverConnection, protocol.Message{
		Type: protocol.TypeClose, RequestID: 4, SessionID: firstSession,
	})
	if readTestMessage(t, firstClient).Type != protocol.TypeClose ||
		readTestMessage(t, serverConnection).SessionID != firstSession {
		t.Fatal("scoped close did not acknowledge both endpoints")
	}
	writeTestMessage(t, serverConnection, protocol.Message{
		Type: protocol.TypeTunnelData, RequestID: 5, SessionID: firstSession, Payload: []byte("stale"),
	})
	if response := decodeErrorResponse(t, readTestMessage(t, serverConnection)); response.Code != "SESSION_MISMATCH" {
		t.Fatalf("closed session response = %q, want SESSION_MISMATCH", response.Code)
	}
	writeTestMessage(t, secondClient, protocol.Message{
		Type: protocol.TypeTransportReady, RequestID: 6, SessionID: firstSession, Payload: []byte("wrong-session"),
	})
	if response := decodeErrorResponse(t, readTestMessage(t, secondClient)); response.Code != "SESSION_MISMATCH" {
		t.Fatalf("cross-session ready response = %q, want SESSION_MISMATCH", response.Code)
	}
	writeTestMessage(t, secondClient, protocol.Message{
		Type: protocol.TypeTunnelData, RequestID: 7, SessionID: secondPair.SessionID, Payload: []byte("still-active"),
	})
	if forwarded := readTestMessage(t, serverConnection); string(forwarded.Payload) != "still-active" ||
		forwarded.SessionID != secondPair.SessionID {
		t.Fatal("remaining viewer stopped forwarding after scoped close")
	}
}

func TestServerInvitationIsForwardedAndClientInvitationIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "invitation-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	invitation := []byte("opaque-invitation")
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeInvitation,
		RequestID: 3,
		SessionID: sessionID,
		Payload:   invitation,
	})
	forwarded := readTestMessage(t, clientConnection)
	if forwarded.Type != protocol.TypeInvitation || !bytes.Equal(forwarded.Payload, invitation) {
		t.Fatalf("forwarded invitation = (%d, %q), want (%d, %q)",
			forwarded.Type, forwarded.Payload, protocol.TypeInvitation, invitation)
	}

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeInvitation,
		RequestID: 4,
		SessionID: sessionID,
		Payload:   invitation,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeError {
		t.Fatalf("client invitation response type = %d, want TypeError", result.Type)
	}
}

func TestControlMessagesEnforceDirection(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "control-direction-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeControlRequest,
		RequestID: 3,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeControlRequest {
		t.Fatalf("client request forward type = %d, want TypeControlRequest", result.Type)
	}

	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeControlGranted,
		RequestID: 4,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeControlGranted {
		t.Fatalf("server grant forward type = %d, want TypeControlGranted", result.Type)
	}

	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeControlRequest,
		RequestID: 5,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeError {
		t.Fatalf("server request response type = %d, want TypeError", result.Type)
	}

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeControlGranted,
		RequestID: 6,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeError {
		t.Fatalf("client grant response type = %d, want TypeError", result.Type)
	}
}

func TestTaskMessagesEnforceDirectionAndAllowBidirectionalFiles(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "task-direction-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeCommandOffer,
		RequestID: 10,
		SessionID: sessionID,
		Payload:   []byte("command-offer"),
	})
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeCommandOffer {
		t.Fatalf("command offer forward type = %d, want TypeCommandOffer", result.Type)
	}

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeCommandResult,
		RequestID: 10,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeError {
		t.Fatalf("client command result response = %d, want TypeError", result.Type)
	}

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTerminalOpen,
		RequestID: 11,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeTerminalOpen {
		t.Fatalf("terminal open forward type = %d, want TypeTerminalOpen", result.Type)
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTerminalOutput,
		RequestID: 11,
		SessionID: sessionID,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeError {
		t.Fatalf("client terminal output response = %d, want TypeError", result.Type)
	}

	for _, endpoint := range []struct {
		connection net.Conn
		peer       net.Conn
		requestID  uint64
	}{
		{clientConnection, serverConnection, 12},
		{serverConnection, clientConnection, 13},
	} {
		writeTestMessage(t, endpoint.connection, protocol.Message{
			Type:      protocol.TypeFileOffer,
			RequestID: endpoint.requestID,
			SessionID: sessionID,
			Payload:   []byte("file-offer"),
		})
		if result := readTestMessage(t, endpoint.peer); result.Type != protocol.TypeFileOffer {
			t.Fatalf("file offer forward type = %d, want TypeFileOffer", result.Type)
		}
	}
}

func TestMultipleClientsRemainIsolatedWhenOneDisconnects(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	firstClient := dialTestEndpoint(t, address)
	secondClient := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	defer firstClient.Close()
	defer secondClient.Close()

	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "multi-client-key")
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
		t.Fatalf("register response type = %d, want TypeRegisterOK", result.Type)
	}

	sendKeyMessage(t, firstClient, protocol.TypeConnect, 2, "multi-client-key")
	firstServerPair := readTestMessage(t, serverConnection)
	firstClientPair := readTestMessage(t, firstClient)
	sendKeyMessage(t, secondClient, protocol.TypeConnect, 3, "multi-client-key")
	secondServerPair := readTestMessage(t, serverConnection)
	secondClientPair := readTestMessage(t, secondClient)
	if firstServerPair.SessionID != firstClientPair.SessionID ||
		secondServerPair.SessionID != secondClientPair.SessionID ||
		firstServerPair.SessionID == secondServerPair.SessionID {
		t.Fatal("multi-client pairing did not return two distinct shared session IDs")
	}

	firstPayload := []byte("first-client")
	secondPayload := []byte("second-client")
	writeTestMessage(t, firstClient, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 4,
		SessionID: firstClientPair.SessionID,
		Payload:   firstPayload,
	})
	firstForward := readTestMessage(t, serverConnection)
	if firstForward.SessionID != firstClientPair.SessionID || !bytes.Equal(firstForward.Payload, firstPayload) {
		t.Fatalf("first forwarded payload = (%x, %q)", firstForward.SessionID, firstForward.Payload)
	}

	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 5,
		SessionID: secondClientPair.SessionID,
		Payload:   secondPayload,
	})
	secondForward := readTestMessage(t, secondClient)
	if secondForward.SessionID != secondClientPair.SessionID || !bytes.Equal(secondForward.Payload, secondPayload) {
		t.Fatalf("second forwarded payload = (%x, %q)", secondForward.SessionID, secondForward.Payload)
	}

	writeTestMessage(t, firstClient, protocol.Message{
		Type:      protocol.TypeClose,
		RequestID: 6,
		SessionID: firstClientPair.SessionID,
	})
	closed := readTestMessage(t, serverConnection)
	if closed.Type != protocol.TypeClose || closed.SessionID != firstClientPair.SessionID {
		t.Fatalf("close notification = (%d, %x), want first session", closed.Type, closed.SessionID)
	}

	writeTestMessage(t, secondClient, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 7,
		SessionID: secondClientPair.SessionID,
		Payload:   secondPayload,
	})
	remainingForward := readTestMessage(t, serverConnection)
	if remainingForward.SessionID != secondClientPair.SessionID ||
		!bytes.Equal(remainingForward.Payload, secondPayload) {
		t.Fatal("remaining client stopped forwarding after the first client disconnected")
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

func TestAuthenticationFailuresTriggerBackoff(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload:              testMaximumPayload,
		PairTimeout:                 5 * time.Second,
		IdleTimeout:                 5 * time.Second,
		WriteTimeout:                2 * time.Second,
		AuthenticationFailureLimit:  2,
		AuthenticationFailureWindow: time.Minute,
		AuthenticationBackoff:       time.Minute,
	})
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()
	for requestID := uint64(1); requestID <= 2; requestID++ {
		sendKeyMessage(t, connection, protocol.TypeConnect, requestID, "missing-key")
		result := readTestMessage(t, connection)
		if result.Type != protocol.TypePairFailed {
			t.Fatalf("failure %d response type = %d, want TypePairFailed", requestID, result.Type)
		}
		if response := decodeErrorResponse(t, result); response.Code != "SERVER_UNAVAILABLE" {
			t.Fatalf("failure %d code = %q, want SERVER_UNAVAILABLE", requestID, response.Code)
		}
	}

	sendKeyMessage(t, connection, protocol.TypeConnect, 3, "missing-key")
	result := readTestMessage(t, connection)
	if result.Type != protocol.TypePairFailed {
		t.Fatalf("limited response type = %d, want TypePairFailed", result.Type)
	}
	if response := decodeErrorResponse(t, result); response.Code != "RATE_LIMITED" {
		t.Fatalf("limited response code = %q, want RATE_LIMITED", response.Code)
	}
}

func TestPerServerSessionLimitReturnsCapacityError(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload:           testMaximumPayload,
		PairTimeout:              5 * time.Second,
		IdleTimeout:              5 * time.Second,
		WriteTimeout:             2 * time.Second,
		MaximumSessions:          2,
		MaximumSessionsPerServer: 1,
	})
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	firstClient := dialTestEndpoint(t, address)
	defer firstClient.Close()
	secondClient := dialTestEndpoint(t, address)
	defer secondClient.Close()
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "capacity-key")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, firstClient, protocol.TypeConnect, 2, "capacity-key")
	_ = readTestMessage(t, serverConnection)
	_ = readTestMessage(t, firstClient)

	sendKeyMessage(t, secondClient, protocol.TypeConnect, 3, "capacity-key")
	result := readTestMessage(t, secondClient)
	if result.Type != protocol.TypePairFailed {
		t.Fatalf("capacity response type = %d, want TypePairFailed", result.Type)
	}
	if response := decodeErrorResponse(t, result); response.Code != "CAPACITY_LIMIT" {
		t.Fatalf("capacity response code = %q, want CAPACITY_LIMIT", response.Code)
	}
}

func TestPerIPSessionLimitReturnsCapacityAndRecovers(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload:           testMaximumPayload,
		PairTimeout:              5 * time.Second,
		IdleTimeout:              5 * time.Second,
		WriteTimeout:             2 * time.Second,
		MaximumSessions:          2,
		MaximumSessionsPerServer: 2,
		MaximumSessionsPerIP:     1,
	})
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	firstClient := dialTestEndpoint(t, address)
	secondClient := dialTestEndpoint(t, address)
	defer secondClient.Close()
	defer firstClient.Close()

	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "per-ip-capacity-key")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, firstClient, protocol.TypeConnect, 2, "per-ip-capacity-key")
	_ = readTestMessage(t, serverConnection)
	_ = readTestMessage(t, firstClient)

	sendKeyMessage(t, secondClient, protocol.TypeConnect, 3, "per-ip-capacity-key")
	result := readTestMessage(t, secondClient)
	if result.Type != protocol.TypePairFailed {
		t.Fatalf("capacity response type = %d, want TypePairFailed", result.Type)
	}
	if response := decodeErrorResponse(t, result); response.Code != "CAPACITY_LIMIT" {
		t.Fatalf("capacity response code = %q, want CAPACITY_LIMIT", response.Code)
	}

	if err := firstClient.Close(); err != nil {
		t.Fatalf("close first client: %v", err)
	}
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeClose {
		t.Fatalf("disconnect response type = %d, want TypeClose", result.Type)
	}
	sendKeyMessage(t, secondClient, protocol.TypeConnect, 4, "per-ip-capacity-key")
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypePairOK {
		t.Fatalf("recovered server response type = %d, want TypePairOK", result.Type)
	}
	if result := readTestMessage(t, secondClient); result.Type != protocol.TypePairOK {
		t.Fatalf("recovered client response type = %d, want TypePairOK", result.Type)
	}
}

func TestPingBeforeRegistrationIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()
	sendTestHello(t, connection, "client")

	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypePing,
		RequestID: 1,
	})
	if result := readTestMessage(t, connection); result.Type != protocol.TypeError {
		t.Fatalf("response type = %d, want TypeError", result.Type)
	}
}

func TestRegisterBeforeHelloIsRejected(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()
	payload, err := json.Marshal(KeyRequest{Key: "missing-hello-key"})
	if err != nil {
		t.Fatalf("json.Marshal() error = %v", err)
	}
	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   payload,
	})
	result := readTestMessage(t, connection)
	if result.Type != protocol.TypeError || decodeErrorResponse(t, result).Code != "HELLO_REQUIRED" {
		t.Fatalf("missing HELLO response = %d %s", result.Type, result.Payload)
	}
}

func TestHelloRoleMustMatchPairingOperation(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()
	sendTestHello(t, connection, "client")
	sendKeyMessage(t, connection, protocol.TypeRegister, 2, "role-mismatch-key")
	result := readTestMessage(t, connection)
	if result.Type != protocol.TypeError || decodeErrorResponse(t, result).Code != "ROLE_MISMATCH" {
		t.Fatalf("role mismatch response = %d %s", result.Type, result.Payload)
	}
}

func TestHelloLowersMaximumPayloadToRelayPolicy(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload: 1024,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	})
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()
	payload, err := json.Marshal(helloRequest{
		ProtocolVersion: applicationProtocolVersion,
		BuildVersion:    "test-0.1.0",
		Role:            "client",
		Capabilities:    relayCapabilities,
		Nonce:           strings.Repeat("03", 32),
		MaximumPayload:  testMaximumPayload,
	})
	if err != nil {
		t.Fatalf("json.Marshal(HELLO) error = %v", err)
	}
	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypeHello,
		RequestID: 3,
		Payload:   payload,
	})
	result := readTestMessage(t, connection)
	var response helloResponse
	if result.Type != protocol.TypeHelloOK || json.Unmarshal(result.Payload, &response) != nil {
		t.Fatalf("HELLO response = %d %s", result.Type, result.Payload)
	}
	if response.MaximumPayload != 1024 {
		t.Fatalf("negotiated maximum payload = %d, want 1024", response.MaximumPayload)
	}
}

func TestPairRejectsMissingTransportCapability(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	token := strings.Repeat("ab", 32)
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, token, 60, 1)
	_ = readTestMessage(t, serverConnection)

	helloPayload, err := json.Marshal(helloRequest{
		ProtocolVersion: applicationProtocolVersion,
		BuildVersion:    "test-0.1.0",
		Role:            "client",
		Capabilities:    requiredEndpointCapabilities,
		Nonce:           strings.Repeat("04", 32),
		MaximumPayload:  testMaximumPayload,
	})
	if err != nil {
		t.Fatalf("json.Marshal(HELLO) error = %v", err)
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeHello,
		RequestID: 2,
		Payload:   helloPayload,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeHelloOK {
		t.Fatalf("HELLO response type = %d, want TypeHelloOK", result.Type)
	}
	connectPayload, err := json.Marshal(pairingRequest{Token: token})
	if err != nil {
		t.Fatalf("json.Marshal(CONNECT) error = %v", err)
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 3,
		Payload:   connectPayload,
	})
	result := readTestMessage(t, clientConnection)
	if result.Type != protocol.TypePairFailed ||
		decodeErrorResponse(t, result).Code != "INCOMPATIBLE_CAPABILITY" {
		t.Fatalf("capability response = %d %s", result.Type, result.Payload)
	}

	compatibleClient := dialTestEndpoint(t, address)
	defer compatibleClient.Close()
	sendTokenMessage(t, compatibleClient, protocol.TypeConnect, 4, token, 0, 0)
	if result := readTestMessage(t, compatibleClient); result.Type != protocol.TypePairOK {
		t.Fatalf("compatible client response = %d %s", result.Type, result.Payload)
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
	clientPair := readTestMessage(t, clientConnection)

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
	if err := serverConnection.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
		t.Fatalf("SetReadDeadline() reset error = %v", err)
	}
	validPayload := []byte("valid-after-session-error")
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 4,
		SessionID: clientPair.SessionID,
		Payload:   validPayload,
	})
	if result := readTestMessage(t, serverConnection); !bytes.Equal(result.Payload, validPayload) {
		t.Fatalf("valid payload after error = %q, want %q", result.Payload, validPayload)
	}
}

func TestRegisteredEndpointHeartbeat(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()

	sendKeyMessage(t, connection, protocol.TypeRegister, 1, "heartbeat-key")
	_ = readTestMessage(t, connection)
	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypePing,
		RequestID: 2,
	})
	result := readTestMessage(t, connection)
	if result.Type != protocol.TypePong || result.RequestID != 2 {
		t.Fatalf("heartbeat response = (%d, %d), want (TypePong, 2)", result.Type, result.RequestID)
	}
}

func TestPairTimeoutIsReported(t *testing.T) {
	address, stopServer := startTestServerWithTimeouts(t, 150*time.Millisecond, 2*time.Second)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()

	sendKeyMessage(t, connection, protocol.TypeRegister, 1, "timeout-key")
	_ = readTestMessage(t, connection)
	result := readTestMessage(t, connection)
	if result.Type != protocol.TypeError {
		t.Fatalf("timeout response type = %d, want TypeError", result.Type)
	}
	if response := decodeErrorResponse(t, result); response.Code != "PAIR_TIMEOUT" {
		t.Fatalf("timeout response code = %q, want PAIR_TIMEOUT", response.Code)
	}
}

func TestIdleTimeoutIsReported(t *testing.T) {
	address, stopServer := startTestServerWithTimeouts(t, 2*time.Second, 150*time.Millisecond)
	defer stopServer()

	connection := dialTestEndpoint(t, address)
	defer connection.Close()

	result := readTestMessage(t, connection)
	if result.Type != protocol.TypeError {
		t.Fatalf("timeout response type = %d, want TypeError", result.Type)
	}
	if response := decodeErrorResponse(t, result); response.Code != "IDLE_TIMEOUT" {
		t.Fatalf("timeout response code = %q, want IDLE_TIMEOUT", response.Code)
	}
}

func TestMaximumPayloadIsForwarded(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, "large-payload-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	payload := bytes.Repeat([]byte{0xA5}, testMaximumPayload)
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 3,
		SessionID: sessionID,
		Payload:   payload,
	})
	result := readTestMessage(t, serverConnection)
	if !bytes.Equal(result.Payload, payload) {
		t.Fatalf("forwarded payload length = %d, want %d identical bytes", len(result.Payload), len(payload))
	}
}

func TestConcurrentSessionsAreIsolated(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverA, clientA, sessionA := pairTestEndpoints(t, address, "isolation-key-a")
	defer serverA.Close()
	defer clientA.Close()
	serverB, clientB, _ := pairTestEndpoints(t, address, "isolation-key-b")
	defer serverB.Close()
	defer clientB.Close()

	payload := []byte("session-a-only")
	writeTestMessage(t, clientA, protocol.Message{
		Type:      protocol.TypeTunnelData,
		RequestID: 3,
		SessionID: sessionA,
		Payload:   payload,
	})
	if result := readTestMessage(t, serverA); !bytes.Equal(result.Payload, payload) {
		t.Fatalf("session A payload = %q, want %q", result.Payload, payload)
	}

	if err := serverB.SetReadDeadline(time.Now().Add(100 * time.Millisecond)); err != nil {
		t.Fatalf("SetReadDeadline() error = %v", err)
	}
	if _, err := protocol.Read(serverB, testMaximumPayload); err == nil {
		t.Fatal("session B received session A data")
	}
}

func TestHalfCloseNotifiesPeer(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	serverConnection, clientConnection, _ := pairTestEndpoints(t, address, "half-close-key")
	defer serverConnection.Close()
	defer clientConnection.Close()

	tcpConnection, ok := clientConnection.(*net.TCPConn)
	if !ok {
		t.Fatalf("client connection type = %T, want *net.TCPConn", clientConnection)
	}
	if err := tcpConnection.CloseWrite(); err != nil {
		t.Fatalf("CloseWrite() error = %v", err)
	}
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeClose {
		t.Fatalf("peer notification type = %d, want TypeClose", result.Type)
	}
}

func TestRepeatedPairAndClose(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	const iterationCount = 20
	for iteration := 0; iteration < iterationCount; iteration++ {
		key := fmt.Sprintf("repeat-key-%02d", iteration)
		serverConnection, clientConnection, sessionID := pairTestEndpoints(t, address, key)
		writeTestMessage(t, clientConnection, protocol.Message{
			Type:      protocol.TypeClose,
			RequestID: uint64(iteration + 1),
			SessionID: sessionID,
		})
		if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeClose {
			t.Fatalf("iteration %d close type = %d, want TypeClose", iteration, result.Type)
		}
		clientConnection.Close()
		serverConnection.Close()
	}
}

func startTestServer(t *testing.T) (string, func()) {
	t.Helper()
	return startTestServerWithTimeouts(t, 5*time.Second, 5*time.Second)
}

func startTestServerWithTimeouts(t *testing.T, pairTimeout time.Duration, idleTimeout time.Duration) (string, func()) {
	t.Helper()
	return startTestServerWithConfig(t, Config{
		MaximumPayload: testMaximumPayload,
		PairTimeout:    pairTimeout,
		IdleTimeout:    idleTimeout,
		WriteTimeout:   2 * time.Second,
	})
}

func startTestServerWithConfig(t *testing.T, config Config) (string, func()) {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("net.Listen() error = %v", err)
	}
	config.Address = listener.Addr().String()
	config.AllowLegacyPairing = true
	relayServer, err := NewServer(config, log.New(io.Discard, "", 0))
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

func pairTestEndpoints(t *testing.T, address string, key string) (net.Conn, net.Conn, [16]byte) {
	t.Helper()

	serverConnection := dialTestEndpoint(t, address)
	clientConnection := dialTestEndpoint(t, address)
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, key)
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
		serverConnection.Close()
		clientConnection.Close()
		t.Fatalf("register response type = %d, want TypeRegisterOK", result.Type)
	}

	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, key)
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clientConnection)
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK {
		serverConnection.Close()
		clientConnection.Close()
		t.Fatalf("pair response types = (%d, %d), want TypePairOK", serverPair.Type, clientPair.Type)
	}
	if serverPair.SessionID != clientPair.SessionID {
		serverConnection.Close()
		clientConnection.Close()
		t.Fatal("paired endpoints received different session IDs")
	}
	return serverConnection, clientConnection, serverPair.SessionID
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
	role := "client"
	if messageType == protocol.TypeRegister {
		role = "server"
	}
	sendTestHello(t, connection, role)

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

func sendTokenMessage(
	t *testing.T,
	connection net.Conn,
	messageType protocol.MessageType,
	requestID uint64,
	token string,
	expiresInSeconds int,
	maximumUses int,
) {
	t.Helper()
	role := "client"
	if messageType == protocol.TypeRegister {
		role = "server"
	}
	sendTestHello(t, connection, role)
	payload, err := json.Marshal(pairingRequest{
		Token:            token,
		ExpiresInSeconds: expiresInSeconds,
		MaximumUses:      maximumUses,
	})
	if err != nil {
		t.Fatalf("json.Marshal() error = %v", err)
	}
	writeTestMessage(t, connection, protocol.Message{
		Type:      messageType,
		RequestID: requestID,
		Payload:   payload,
	})
}

func sendTestHello(t *testing.T, connection net.Conn, role string) {
	t.Helper()
	_ = sendTestHelloWithChallenge(t, connection, role, relayCapabilities)
}

func sendTestHelloWithCapabilities(t *testing.T, connection net.Conn, role string, capabilities uint64) {
	t.Helper()
	_ = sendTestHelloWithChallenge(t, connection, role, capabilities)
}

func sendTestHelloWithChallenge(t *testing.T, connection net.Conn, role string, capabilities uint64) string {
	t.Helper()
	if _, loaded := testHelloConnections.LoadOrStore(connection, struct{}{}); loaded {
		return ""
	}
	t.Cleanup(func() { testHelloConnections.Delete(connection) })
	payload, err := json.Marshal(helloRequest{
		ProtocolVersion: applicationProtocolVersion,
		BuildVersion:    "test-0.1.0",
		Role:            role,
		Capabilities:    capabilities,
		Nonce:           strings.Repeat("01", 32),
		MaximumPayload:  testMaximumPayload,
	})
	if err != nil {
		t.Fatalf("json.Marshal(HELLO) error = %v", err)
	}
	writeTestMessage(t, connection, protocol.Message{
		Type:      protocol.TypeHello,
		RequestID: 0x48454c4c4f,
		Payload:   payload,
	})
	response := readTestMessage(t, connection)
	if response.Type != protocol.TypeHelloOK {
		t.Fatalf("HELLO response type = %d, want TypeHelloOK", response.Type)
	}
	var negotiation helloResponse
	if err := json.Unmarshal(response.Payload, &negotiation); err != nil {
		t.Fatalf("json.Unmarshal(HELLO_OK) error = %v", err)
	}
	if negotiation.ProtocolVersion != applicationProtocolVersion ||
		negotiation.Capabilities&requiredEndpointCapabilities != requiredEndpointCapabilities ||
		negotiation.Nonce != strings.Repeat("01", 32) ||
		negotiation.MaximumPayload != testMaximumPayload {
		t.Fatalf("HELLO negotiation = %+v", negotiation)
	}
	return negotiation.RegisterChallenge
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

func TestDeviceCodeRegistrationAndPairing(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload: testMaximumPayload,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	})
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()

	challenge1 := sendTestHelloWithChallenge(t, serverConnection, "server", relayCapabilities)
	if len(challenge1) != 64 || challenge1 == strings.Repeat("01", 32) {
		t.Fatalf("server HELLO_OK RegisterChallenge = %q, want 64-hex verifier challenge distinct from client nonce", challenge1)
	}
	if clientChallenge := sendTestHelloWithChallenge(t, clientConnection, "client", relayCapabilities); clientChallenge != "" {
		t.Fatalf("client HELLO_OK unexpectedly carried RegisterChallenge = %q", clientChallenge)
	}

	privateKey, blob, code := makeTestDeviceKey(t)
	// Unsigned device-code registration must be rejected.
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   []byte(`{"DeviceCode":"` + code + `","ExpiresInSeconds":300,"MaximumUses":8}`),
	})
	if errResp := decodeErrorResponse(t, readTestMessage(t, serverConnection)); errResp.Code != "INVALID_TOKEN" {
		t.Fatalf("unsigned device-code REGISTER code = %q, want INVALID_TOKEN", errResp.Code)
	}

	capturedRegisterPayload := signTestDeviceRegister(t, privateKey, blob, code, challenge1, 2, 300, 8)
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 2,
		Payload:   capturedRegisterPayload,
	})
	registerResp := readTestMessage(t, serverConnection)
	if registerResp.Type != protocol.TypeRegisterOK {
		t.Fatalf("device-code REGISTER response = %d, want TypeRegisterOK", registerResp.Type)
	}
	var nextChallengeResp registerOkResponse
	if err := json.Unmarshal(registerResp.Payload, &nextChallengeResp); err != nil ||
		len(nextChallengeResp.NextChallenge) != 64 || nextChallengeResp.NextChallenge == challenge1 {
		t.Fatalf("REGISTER_OK NextChallenge = %q (err=%v), want fresh 64-hex challenge", nextChallengeResp.NextChallenge, err)
	}
	challenge2 := nextChallengeResp.NextChallenge

	// Reusing consumed challenge1 on the same connection with a new request ID must fail.
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 3,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge1, 3, 300, 8),
	})
	if errResp := decodeErrorResponse(t, readTestMessage(t, serverConnection)); errResp.Code != "INVALID_TOKEN" {
		t.Fatalf("consumed challenge REGISTER code = %q, want INVALID_TOKEN", errResp.Code)
	}

	// Renewal with the fresh NextChallenge and a new request ID must succeed and issue challenge3.
	writeTestMessage(t, serverConnection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 4,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge2, 4, 300, 8),
	})
	renewResp := readTestMessage(t, serverConnection)
	if renewResp.Type != protocol.TypeRegisterOK {
		t.Fatalf("device-code renewal REGISTER response = %d, want TypeRegisterOK", renewResp.Type)
	}
	var challenge3Resp registerOkResponse
	if err := json.Unmarshal(renewResp.Payload, &challenge3Resp); err != nil ||
		len(challenge3Resp.NextChallenge) != 64 || challenge3Resp.NextChallenge == challenge2 {
		t.Fatalf("renewal REGISTER_OK NextChallenge = %q (err=%v)", challenge3Resp.NextChallenge, err)
	}

	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 2,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clientConnection)
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
		serverPair.SessionID != clientPair.SessionID || serverPair.SessionID == [16]byte{} {
		t.Fatalf("device-code pairing failed: server=%#v client=%#v", serverPair, clientPair)
	}

	payload := []byte("pake-commit-bytes")
	writeTestMessage(t, clientConnection, protocol.Message{
		Type:      protocol.TypeKeyCommit,
		RequestID: 3,
		SessionID: clientPair.SessionID,
		Payload:   payload,
	})
	forwarded := readTestMessage(t, serverConnection)
	if forwarded.Type != protocol.TypeKeyCommit || !bytes.Equal(forwarded.Payload, payload) {
		t.Fatalf("forwarded PAKE commit = %#v", forwarded)
	}

	// Cross-connection replay: close server1, open server2 with the EXACT same client HELLO nonce,
	// verify relay issues a new RegisterChallenge and rejects the captured REGISTER payload from server1.
	_ = serverConnection.Close()
	replayConnection := dialTestEndpoint(t, address)
	defer replayConnection.Close()
	replayChallenge := sendTestHelloWithChallenge(t, replayConnection, "server", relayCapabilities)
	if len(replayChallenge) != 64 || replayChallenge == challenge1 {
		t.Fatalf("new connection RegisterChallenge = %q, want fresh challenge distinct from %q", replayChallenge, challenge1)
	}
	writeTestMessage(t, replayConnection, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 2,
		Payload:   capturedRegisterPayload,
	})
	if errResp := decodeErrorResponse(t, readTestMessage(t, replayConnection)); errResp.Code != "INVALID_TOKEN" {
		t.Fatalf("cross-connection replayed REGISTER code = %q, want INVALID_TOKEN", errResp.Code)
	}
}

func TestDeviceCodeSameOwnerTakeoverReplacesStaleRegistration(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload: testMaximumPayload,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	})
	defer stopServer()

	staleServer := dialTestEndpoint(t, address)
	defer staleServer.Close()
	staleClient := dialTestEndpoint(t, address)
	defer staleClient.Close()

	challenge1 := sendTestHelloWithChallenge(t, staleServer, "server", relayCapabilities)
	privateKey, blob, code := makeTestDeviceKey(t)
	writeTestMessage(t, staleServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge1, 1, 300, 8),
	})
	if resp := readTestMessage(t, staleServer); resp.Type != protocol.TypeRegisterOK {
		t.Fatalf("initial REGISTER response = %d, want TypeRegisterOK", resp.Type)
	}

	_ = sendTestHelloWithChallenge(t, staleClient, "client", relayCapabilities)
	writeTestMessage(t, staleClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 2,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	if readTestMessage(t, staleServer).Type != protocol.TypePairOK ||
		readTestMessage(t, staleClient).Type != protocol.TypePairOK {
		t.Fatal("initial pairing failed")
	}

	// Simulate network handoff: same device reconnects on a new TCP socket before staleServer times out.
	freshServer := dialTestEndpoint(t, address)
	defer freshServer.Close()
	challenge2 := sendTestHelloWithChallenge(t, freshServer, "server", relayCapabilities)
	writeTestMessage(t, freshServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge2, 1, 300, 8),
	})
	takeoverResp := readTestMessage(t, freshServer)
	if takeoverResp.Type != protocol.TypeRegisterOK {
		t.Fatalf("same-owner takeover response = %d %s, want TypeRegisterOK", takeoverResp.Type, takeoverResp.Payload)
	}
	var freshChallengeResp registerOkResponse
	if err := json.Unmarshal(takeoverResp.Payload, &freshChallengeResp); err != nil || len(freshChallengeResp.NextChallenge) != 64 {
		t.Fatalf("takeover REGISTER_OK NextChallenge invalid: %q (err=%v)", freshChallengeResp.NextChallenge, err)
	}
	if closedNotice := readTestMessage(t, staleClient); closedNotice.Type != protocol.TypeClose {
		t.Fatalf("stale client did not receive TypeClose after takeover, got %d", closedNotice.Type)
	}

	// A different identity cannot claim the device code on a new connection (rejected before takeover).
	attackerServer := dialTestEndpoint(t, address)
	defer attackerServer.Close()
	attackerChallenge := sendTestHelloWithChallenge(t, attackerServer, "server", relayCapabilities)
	attackerKey, attackerBlob, attackerCode := makeTestDeviceKey(t)
	writeTestMessage(t, attackerServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, attackerKey, attackerBlob, code, attackerChallenge, 1, 300, 8),
	})
	if errResp := decodeErrorResponse(t, readTestMessage(t, attackerServer)); errResp.Code != "INVALID_TOKEN" {
		t.Fatalf("attacker takeover error code = %q, want INVALID_TOKEN", errResp.Code)
	}

	// Rotating an established server connection to a different device identity must be rejected with DEVICE_OWNERSHIP_MISMATCH.
	writeTestMessage(t, freshServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 2,
		Payload:   signTestDeviceRegister(t, attackerKey, attackerBlob, attackerCode, freshChallengeResp.NextChallenge, 2, 300, 8),
	})
	if errResp := decodeErrorResponse(t, readTestMessage(t, freshServer)); errResp.Code != "DEVICE_OWNERSHIP_MISMATCH" {
		t.Fatalf("same-connection identity switch error code = %q, want DEVICE_OWNERSHIP_MISMATCH", errResp.Code)
	}

	// A new client must pair cleanly with freshServer.
	freshClient := dialTestEndpoint(t, address)
	defer freshClient.Close()
	_ = sendTestHelloWithChallenge(t, freshClient, "client", relayCapabilities)
	writeTestMessage(t, freshClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 3,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	if readTestMessage(t, freshServer).Type != protocol.TypePairOK ||
		readTestMessage(t, freshClient).Type != protocol.TypePairOK {
		t.Fatal("fresh client failed to pair after same-owner takeover")
	}
}

func TestHelloServerTimeNegotiation(t *testing.T) {
	address, stopServer := startTestServer(t)
	defer stopServer()

	// Modern client requesting capabilityServerTime receives ServerTimeUnix.
	modernConn := dialTestEndpoint(t, address)
	defer modernConn.Close()
	modernHello, _ := json.Marshal(helloRequest{
		ProtocolVersion: applicationProtocolVersion,
		BuildVersion:    "test-0.1.0",
		Role:            "client",
		Capabilities:    relayCapabilities,
		Nonce:           strings.Repeat("12", 32),
		MaximumPayload:  testMaximumPayload,
	})
	writeTestMessage(t, modernConn, protocol.Message{Type: protocol.TypeHello, RequestID: 1, Payload: modernHello})
	modernResp := readTestMessage(t, modernConn)
	var parsedModern helloResponse
	if modernResp.Type != protocol.TypeHelloOK || json.Unmarshal(modernResp.Payload, &parsedModern) != nil {
		t.Fatalf("modern HELLO_OK decode failed: %s", modernResp.Payload)
	}
	nowUnix := time.Now().Unix()
	if parsedModern.ServerTimeUnix < nowUnix-60 || parsedModern.ServerTimeUnix > nowUnix+60 {
		t.Fatalf("modern ServerTimeUnix = %d, want within 60s of %d", parsedModern.ServerTimeUnix, nowUnix)
	}

	// Older client without capabilityServerTime must NOT receive ServerTimeUnix.
	legacyConn := dialTestEndpoint(t, address)
	defer legacyConn.Close()
	legacyHello, _ := json.Marshal(helloRequest{
		ProtocolVersion: applicationProtocolVersion,
		BuildVersion:    "test-0.1.0",
		Role:            "client",
		Capabilities:    relayCapabilities &^ capabilityServerTime,
		Nonce:           strings.Repeat("34", 32),
		MaximumPayload:  testMaximumPayload,
	})
	writeTestMessage(t, legacyConn, protocol.Message{Type: protocol.TypeHello, RequestID: 2, Payload: legacyHello})
	legacyResp := readTestMessage(t, legacyConn)
	if legacyResp.Type != protocol.TypeHelloOK || bytes.Contains(legacyResp.Payload, []byte("ServerTimeUnix")) {
		t.Fatalf("legacy HELLO_OK unexpectedly included ServerTimeUnix: %s", legacyResp.Payload)
	}
}

func TestConnectSuccessDoesNotResetBruteForceBackoff(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload:              testMaximumPayload,
		PairTimeout:                 5 * time.Second,
		IdleTimeout:                 5 * time.Second,
		WriteTimeout:                2 * time.Second,
		AuthenticationFailureLimit:  2,
		AuthenticationFailureWindow: time.Minute,
		AuthenticationBackoff:       time.Minute,
	})
	defer stopServer()

	ownServer := dialTestEndpoint(t, address)
	defer ownServer.Close()
	sendKeyMessage(t, ownServer, protocol.TypeRegister, 1, "attacker-own-server")
	if readTestMessage(t, ownServer).Type != protocol.TypeRegisterOK {
		t.Fatal("register own server failed")
	}

	probe := dialTestEndpoint(t, address)
	defer probe.Close()
	sendKeyMessage(t, probe, protocol.TypeConnect, 1, "wrong-code-1")
	if decodeErrorResponse(t, readTestMessage(t, probe)).Code != "SERVER_UNAVAILABLE" {
		t.Fatal("first miss did not return SERVER_UNAVAILABLE")
	}

	// Interleave a successful connect to the attacker's own server; it must NOT clear failure count.
	ownClient := dialTestEndpoint(t, address)
	defer ownClient.Close()
	sendKeyMessage(t, ownClient, protocol.TypeConnect, 2, "attacker-own-server")
	if readTestMessage(t, ownClient).Type != protocol.TypePairOK {
		t.Fatal("own server connect failed")
	}

	sendKeyMessage(t, probe, protocol.TypeConnect, 2, "wrong-code-2")
	if decodeErrorResponse(t, readTestMessage(t, probe)).Code != "SERVER_UNAVAILABLE" {
		t.Fatal("second miss did not return SERVER_UNAVAILABLE")
	}
	sendKeyMessage(t, probe, protocol.TypeConnect, 3, "wrong-code-3")
	if code := decodeErrorResponse(t, readTestMessage(t, probe)).Code; code != "RATE_LIMITED" {
		t.Fatalf("third attempt code = %q, want RATE_LIMITED", code)
	}
}

func TestDeviceCodeTakeoverAfterTokenExhaustedCleansStaleSessions(t *testing.T) {
	address, stopServer := startTestServerWithConfig(t, Config{
		MaximumPayload: testMaximumPayload,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
	})
	defer stopServer()

	staleServer := dialTestEndpoint(t, address)
	defer staleServer.Close()
	staleClient := dialTestEndpoint(t, address)
	defer staleClient.Close()

	challenge1 := sendTestHelloWithChallenge(t, staleServer, "server", relayCapabilities)
	privateKey, blob, code := makeTestDeviceKey(t)
	// Register with MaximumUses = 1 so the pairing token is removed immediately when staleClient pairs.
	writeTestMessage(t, staleServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge1, 1, 300, 1),
	})
	if resp := readTestMessage(t, staleServer); resp.Type != protocol.TypeRegisterOK {
		t.Fatalf("initial REGISTER response = %d, want TypeRegisterOK", resp.Type)
	}

	_ = sendTestHelloWithChallenge(t, staleClient, "client", relayCapabilities)
	writeTestMessage(t, staleClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 2,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	if readTestMessage(t, staleServer).Type != protocol.TypePairOK ||
		readTestMessage(t, staleClient).Type != protocol.TypePairOK {
		t.Fatal("initial pairing failed")
	}

	// Token is now exhausted and deleted from servers map, yet staleServer + staleClient remain paired.
	// Same-owner reconnect must still locate staleServer via durable owner index and close staleClient.
	freshServer := dialTestEndpoint(t, address)
	defer freshServer.Close()
	challenge2 := sendTestHelloWithChallenge(t, freshServer, "server", relayCapabilities)
	writeTestMessage(t, freshServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge2, 1, 300, 8),
	})
	if resp := readTestMessage(t, freshServer); resp.Type != protocol.TypeRegisterOK {
		t.Fatalf("takeover REGISTER response = %d %s, want TypeRegisterOK", resp.Type, resp.Payload)
	}
	if closedNotice := readTestMessage(t, staleClient); closedNotice.Type != protocol.TypeClose {
		t.Fatalf("stale client did not receive TypeClose after exhausted-token takeover, got %d", closedNotice.Type)
	}

	freshClient := dialTestEndpoint(t, address)
	defer freshClient.Close()
	_ = sendTestHelloWithChallenge(t, freshClient, "client", relayCapabilities)
	writeTestMessage(t, freshClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 3,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	if readTestMessage(t, freshServer).Type != protocol.TypePairOK ||
		readTestMessage(t, freshClient).Type != protocol.TypePairOK {
		t.Fatal("fresh client failed to pair after exhausted-token takeover")
	}
}

func TestSendWithTimeoutBoundsLockWait(t *testing.T) {
	left, right := net.Pipe()
	defer left.Close()
	defer right.Close()

	ep := &endpoint{id: 1, connection: left}
	lock := ep.ensureWriterLock()
	lock <- struct{}{}
	defer func() { <-lock }()

	started := time.Now()
	err := ep.sendWithTimeout(Config{MaximumPayload: testMaximumPayload, WriteTimeout: time.Second}, 80*time.Millisecond, protocol.Message{
		Type: protocol.TypeClose,
	})
	elapsed := time.Since(started)
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("sendWithTimeout() error = %v, want context.DeadlineExceeded", err)
	}
	if elapsed > 400*time.Millisecond {
		t.Fatalf("sendWithTimeout() waited %v, expected <= 400ms", elapsed)
	}
}

func TestConcurrentTakeoverAndOfferDataRouteLeavesNoOrphanRoute(t *testing.T) {
	registry := dataplane.NewRegistry()
	server, err := NewServer(Config{
		Address:        "127.0.0.1:0",
		MaximumPayload: testMaximumPayload,
		PairTimeout:    5 * time.Second,
		IdleTimeout:    5 * time.Second,
		WriteTimeout:   2 * time.Second,
		DataAddress:    "127.0.0.1:50033",
		DataRouteTTL:   time.Minute,
		DataRegistry:   registry,
	}, log.New(io.Discard, "", 0))
	if err != nil {
		t.Fatalf("NewServer() error = %v", err)
	}

	enteredOffer := make(chan struct{})
	releaseOffer := make(chan struct{})
	var pauseOnce sync.Once
	server.beforeOfferPublish = func() {
		pauseOnce.Do(func() {
			close(enteredOffer)
			<-releaseOffer
		})
	}

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("net.Listen() error = %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	serveDone := make(chan error, 1)
	go func() { serveDone <- server.Serve(ctx, listener) }()
	defer func() {
		cancel()
		_ = listener.Close()
		<-serveDone
	}()
	for !server.Ready() {
		time.Sleep(time.Millisecond)
	}
	address := listener.Addr().String()

	staleServer := dialTestEndpoint(t, address)
	defer staleServer.Close()
	challenge1 := sendTestHelloWithChallenge(t, staleServer, "server", relayCapabilities)
	privateKey, blob, code := makeTestDeviceKey(t)
	writeTestMessage(t, staleServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge1, 1, 300, 8),
	})
	if resp := readTestMessage(t, staleServer); resp.Type != protocol.TypeRegisterOK {
		t.Fatalf("initial REGISTER response = %d, want TypeRegisterOK", resp.Type)
	}

	// Start a client CONNECT that pairs with staleServer and pauses inside offerDataRoute
	// right after DataRegistry.Create() but before publishing into server.dataRoutes.
	staleClient := dialTestEndpoint(t, address)
	defer staleClient.Close()
	_ = sendTestHelloWithChallenge(t, staleClient, "client", relayCapabilities)
	writeTestMessage(t, staleClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 2,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	select {
	case <-enteredOffer:
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for offerDataRoute to pause")
	}

	// While staleClient is mid-offerDataRoute, freshServer performs a same-owner takeover.
	freshServer := dialTestEndpoint(t, address)
	defer freshServer.Close()
	challenge2 := sendTestHelloWithChallenge(t, freshServer, "server", relayCapabilities)
	writeTestMessage(t, freshServer, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 1,
		Payload:   signTestDeviceRegister(t, privateKey, blob, code, challenge2, 1, 300, 8),
	})
	if resp := readTestMessage(t, freshServer); resp.Type != protocol.TypeRegisterOK {
		t.Fatalf("takeover REGISTER response = %d %s, want TypeRegisterOK", resp.Type, resp.Payload)
	}

	// Now release staleClient's offerDataRoute; it must observe the revoked session,
	// revoke its just-created UDP route immediately, and leave zero orphan routes.
	close(releaseOffer)

	// Wait for staleClient's connection to be closed cleanly.
	_ = staleClient.SetReadDeadline(time.Now().Add(2 * time.Second))
	for {
		msg, readErr := protocol.Read(staleClient, testMaximumPayload)
		if readErr != nil {
			break
		}
		if msg.Type == protocol.TypeDataOffer || msg.Type == protocol.TypePairOK {
			t.Fatalf("superseded staleClient unexpectedly received message type %d after takeover", msg.Type)
		}
	}

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		server.dataMutex.Lock()
		mapCount := len(server.dataRoutes)
		server.dataMutex.Unlock()
		if mapCount == 0 && registry.Count() == 0 {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	server.dataMutex.Lock()
	remainingMapped := len(server.dataRoutes)
	server.dataMutex.Unlock()
	if remainingMapped != 0 || registry.Count() != 0 {
		t.Fatalf("orphan UDP route leaked after concurrent takeover: dataRoutes=%d registry=%d",
			remainingMapped, registry.Count())
	}

	// Verify a fresh client pairs and gets a valid UDP data offer on freshServer.
	freshClient := dialTestEndpoint(t, address)
	defer freshClient.Close()
	_ = sendTestHelloWithChallenge(t, freshClient, "client", relayCapabilities)
	writeTestMessage(t, freshClient, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 3,
		Payload:   []byte(`{"DeviceCode":"` + code + `"}`),
	})
	if readTestMessage(t, freshClient).Type != protocol.TypeDataOffer ||
		readTestMessage(t, freshClient).Type != protocol.TypePairOK {
		t.Fatal("freshClient did not receive TypeDataOffer + TypePairOK after takeover")
	}
	if registry.Count() != 1 {
		t.Fatalf("registry.Count() = %d, want 1 active route for freshClient", registry.Count())
	}
}

func decodeErrorResponse(t *testing.T, message protocol.Message) ErrorResponse {
	t.Helper()

	var response ErrorResponse
	if err := json.Unmarshal(message.Payload, &response); err != nil {
		t.Fatalf("json.Unmarshal() error = %v", err)
	}
	return response
}
