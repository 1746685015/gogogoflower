package relay

import (
	"bytes"
	"net"
	"strings"
	"testing"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestKturnNegotiatesTCPForTCPOnlyPeer(t *testing.T) {
	address, _, _, stop := startDataOfferTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendTestHelloWithCapabilities(t, clientConnection, "client",
		relayCapabilities & ^(capabilityKCPData|capabilityBackendAgreement|backendModeCapabilities))
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, strings.Repeat("a1", 32), 60, 1)
	_ = readTestMessage(t, serverConnection)
	sendTokenMessage(t, clientConnection, protocol.TypeConnect, 2, strings.Repeat("a1", 32), 0, 0)
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clientConnection)
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
		serverPair.SessionID != clientPair.SessionID || len(serverPair.Payload) != 0 || len(clientPair.Payload) != 0 {
		t.Fatalf("TCP pair = %v, %v", serverPair.Type, clientPair.Type)
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypeTunnelData, SessionID: clientPair.SessionID, Payload: []byte("TLS stream"),
	})
	if result := readTestMessage(t, serverConnection); string(result.Payload) != "TLS stream" {
		t.Fatal("negotiated TCP payload was not forwarded")
	}
}

func TestTransportMismatchPreservesOneTimeToken(t *testing.T) {
	address, _, _, stop := startDataOfferTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	sendTestHelloWithCapabilities(t, serverConnection, "server", relayCapabilities & ^capabilityTLSTCPFallback)
	token := strings.Repeat("a2", 32)
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, token, 60, 1)
	_ = readTestMessage(t, serverConnection)
	badClient := dialTestEndpoint(t, address)
	defer badClient.Close()
	sendTestHelloWithCapabilities(t, badClient, "client", relayCapabilities & ^capabilityKCPData)
	sendTokenMessage(t, badClient, protocol.TypeConnect, 2, token, 0, 0)
	if result := readTestMessage(t, badClient); result.Type != protocol.TypePairFailed ||
		decodeErrorResponse(t, result).Code != "INCOMPATIBLE_CAPABILITY" {
		t.Fatalf("incompatible pair = %v %s", result.Type, result.Payload)
	}
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendTokenMessage(t, clientConnection, protocol.TypeConnect, 3, token, 0, 0)
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypeDataOffer {
		t.Fatalf("one-time token consumed on negotiation failure: %v %s", result.Type, result.Payload)
	}
	_ = readTestMessage(t, serverConnection)
	_ = readTestMessage(t, serverConnection)
	_ = readTestMessage(t, clientConnection)
}

func TestBackendMismatchPreservesOneTimeToken(t *testing.T) {
	address, stop := startTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	sendTestHelloWithCapabilities(t, serverConnection, "server", relayCapabilities & ^capabilityBackendDirect)
	token := strings.Repeat("a3", 32)
	sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, token, 60, 1)
	_ = readTestMessage(t, serverConnection)

	badClient := dialTestEndpoint(t, address)
	defer badClient.Close()
	sendTestHelloWithCapabilities(t, badClient, "client", relayCapabilities & ^capabilityBackendLoopback)
	sendTokenMessage(t, badClient, protocol.TypeConnect, 2, token, 0, 0)
	if result := readTestMessage(t, badClient); result.Type != protocol.TypePairFailed ||
		decodeErrorResponse(t, result).Code != "INCOMPATIBLE_BACKEND" {
		t.Fatalf("backend mismatch pair = %v %s", result.Type, result.Payload)
	}

	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendTokenMessage(t, clientConnection, protocol.TypeConnect, 3, token, 0, 0)
	clientPair := readTestMessage(t, clientConnection)
	if clientPair.Type != protocol.TypePairOK || !bytes.Equal(clientPair.Payload, []byte{rdpBackendLoopback}) {
		t.Fatalf("compatible pair = %v %x", clientPair.Type, clientPair.Payload)
	}
	serverPair := readTestMessage(t, serverConnection)
	if serverPair.Type != protocol.TypePairOK || serverPair.SessionID != clientPair.SessionID ||
		!bytes.Equal(serverPair.Payload, clientPair.Payload) {
		t.Fatal("the paired endpoints did not agree on Loopback")
	}
}

func TestTLSRestartRevokesOldRouteAndIsolatesOtherViewer(t *testing.T) {
	address, _, registry, stop := startDataOfferTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "restart-isolation-key")
	_ = readTestMessage(t, serverConnection)
	clients := []net.Conn{dialTestEndpoint(t, address), dialTestEndpoint(t, address)}
	for _, connection := range clients {
		defer connection.Close()
	}
	sendTestHelloWithCapabilities(t, clients[1], "client", relayCapabilities & ^capabilityBackendLoopback)
	var sessions [][16]byte
	var routes [][16]byte
	for index, connection := range clients {
		sendKeyMessage(t, connection, protocol.TypeConnect, 2, "restart-isolation-key")
		serverOffer := readTestMessage(t, serverConnection)
		_ = readTestMessage(t, connection)
		serverPair := readTestMessage(t, serverConnection)
		clientPair := readTestMessage(t, connection)
		expectedBackend := rdpBackendDirect
		if index == 0 {
			expectedBackend = rdpBackendLoopback
		}
		if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
			!bytes.Equal(serverPair.Payload, []byte{expectedBackend}) || !bytes.Equal(clientPair.Payload, serverPair.Payload) {
			t.Fatal("Viewer did not receive its negotiated backend")
		}
		sessions = append(sessions, serverPair.SessionID)
		routes = append(routes, decodeDataOffer(t, serverOffer).RouteID)
	}
	writeTestMessage(t, clients[0], protocol.Message{
		Type: protocol.TypeTransportRestart, RequestID: 90, SessionID: sessions[0], Payload: []byte{1, 1, 2, 0},
	})
	serverReset := readTestMessage(t, serverConnection)
	clientReset := readTestMessage(t, clients[0])
	if serverReset.Type != protocol.TypeSessionReset || clientReset.Type != protocol.TypeSessionReset ||
		serverReset.SessionID != sessions[0] || !bytes.Equal(serverReset.Payload, clientReset.Payload) {
		t.Fatal("both endpoints did not receive the same reset context")
	}
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clients[0])
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
		serverPair.SessionID == sessions[0] || serverPair.SessionID != clientPair.SessionID ||
		!bytes.Equal(serverPair.Payload, []byte{rdpBackendLoopback}) || !bytes.Equal(clientPair.Payload, serverPair.Payload) ||
		len(serverReset.Payload) != 20 || !bytes.Equal(serverReset.Payload[4:], clientPair.SessionID[:]) {
		t.Fatal("restart did not create a new correlated session")
	}
	if _, exists := registry.State(routes[0]); exists {
		t.Fatal("old UDP route was not revoked")
	}
	if _, exists := registry.State(routes[1]); !exists {
		t.Fatal("another Viewer's UDP route was revoked")
	}
	writeTestMessage(t, clients[0], protocol.Message{Type: protocol.TypeTunnelData, SessionID: sessions[0]})
	if result := readTestMessage(t, clients[0]); decodeErrorResponse(t, result).Code != "SESSION_MISMATCH" {
		t.Fatal("old session ID still routes data")
	}
	writeTestMessage(t, clients[0], protocol.Message{Type: protocol.TypeClose, SessionID: sessions[0]})
	if result := readTestMessage(t, clients[0]); decodeErrorResponse(t, result).Code != "SESSION_MISMATCH" {
		t.Fatal("stale close was allowed to terminate the replacement session")
	}
	for index, connection := range clients {
		sessionID := clientPair.SessionID
		if index == 1 {
			sessionID = sessions[1]
		}
		writeTestMessage(t, connection, protocol.Message{Type: protocol.TypeTunnelData, SessionID: sessionID, Payload: []byte{byte(index)}})
		if result := readTestMessage(t, serverConnection); result.SessionID != sessionID || !bytes.Equal(result.Payload, []byte{byte(index)}) {
			t.Fatal("restart broke session routing/isolation")
		}
	}
	writeTestMessage(t, clients[0], protocol.Message{
		Type: protocol.TypeTransportRestart, RequestID: 91, SessionID: clientPair.SessionID, Payload: []byte{1, 1, 2, 0},
	})
	if result := readTestMessage(t, clients[0]); decodeErrorResponse(t, result).Code != "RESTART_LIMIT" {
		t.Fatal("TCP session allowed an unbounded restart")
	}
	writeTestMessage(t, clients[0], protocol.Message{
		Type: protocol.TypeSessionReset, RequestID: 92, SessionID: sessions[1], Payload: serverReset.Payload,
	})
	if result := readTestMessage(t, clients[0]); decodeErrorResponse(t, result).Code != "UNEXPECTED_MESSAGE" {
		t.Fatal("endpoint was allowed to impersonate a relay reset")
	}
}

func TestRestartRejectsMalformedCrossSessionAndForcedKCP(t *testing.T) {
	address, _, registry, stop := startDataOfferTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendTestHelloWithCapabilities(t, serverConnection, "server", relayCapabilities & ^capabilityTLSTCPFallback)
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "forced-kcp-restart")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "forced-kcp-restart")
	serverOffer := readTestMessage(t, serverConnection)
	_ = readTestMessage(t, clientConnection)
	pair := readTestMessage(t, clientConnection)
	_ = readTestMessage(t, serverConnection)
	for _, payload := range [][]byte{nil, {1, 1, 0, 0}, {1, 1, 2, 1}, {1, 2, 2, 0}, {1, 1, 2, 0, 0}} {
		writeTestMessage(t, clientConnection, protocol.Message{
			Type: protocol.TypeTransportRestart, RequestID: 3, SessionID: pair.SessionID, Payload: payload,
		})
		if result := readTestMessage(t, clientConnection); decodeErrorResponse(t, result).Code != "INVALID_RESTART" {
			t.Fatal("malformed restart was accepted")
		}
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypeTransportRestart, RequestID: 4, SessionID: [16]byte{99}, Payload: []byte{1, 1, 2, 0},
	})
	if result := readTestMessage(t, clientConnection); decodeErrorResponse(t, result).Code != "SESSION_MISMATCH" {
		t.Fatal("unrelated session could be restarted")
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypeTransportRestart, RequestID: 5, SessionID: pair.SessionID, Payload: []byte{1, 1, 2, 0},
	})
	if result := readTestMessage(t, clientConnection); decodeErrorResponse(t, result).Code != "INCOMPATIBLE_CAPABILITY" {
		t.Fatal("forced KCP policy was not respected")
	}
	if _, exists := registry.State(decodeDataOffer(t, serverOffer).RouteID); !exists {
		t.Fatal("refused restart revoked the live KCP route")
	}
}
