package relay

import (
	"context"
	"errors"
	"io"
	"log"
	"net"
	"strings"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestNewRelayRequiresFreshPairingAndRoute(t *testing.T) {
	pair := func(address, token string) (protocol.Message, dataplane.Offer) {
		serverConnection := dialTestEndpoint(t, address)
		t.Cleanup(func() { serverConnection.Close() })
		clientConnection := dialTestEndpoint(t, address)
		t.Cleanup(func() { clientConnection.Close() })
		sendTokenMessage(t, serverConnection, protocol.TypeRegister, 1, token, 60, 1)
		if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
			t.Fatalf("registration response = %d, want TypeRegisterOK", result.Type)
		}
		sendTokenMessage(t, clientConnection, protocol.TypeConnect, 2, token, 0, 0)
		serverOffer := readTestMessage(t, serverConnection)
		clientOffer := readTestMessage(t, clientConnection)
		serverPair := readTestMessage(t, serverConnection)
		clientPair := readTestMessage(t, clientConnection)
		if serverOffer.Type != protocol.TypeDataOffer || clientOffer.Type != protocol.TypeDataOffer ||
			serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
			serverPair.SessionID != clientPair.SessionID || serverOffer.SessionID != serverPair.SessionID {
			t.Fatal("both endpoints must pair with matching session IDs and data offers")
		}
		return serverPair, decodeDataOffer(t, serverOffer)
	}

	previousToken := strings.Repeat("a1", 32)
	previousPair, previousOffer := func() (protocol.Message, dataplane.Offer) {
		address, _, _, stop := startDataOfferTestServer(t)
		defer stop()
		return pair(address, previousToken)
	}()

	address, _, registry, stop := startDataOfferTestServer(t)
	defer stop()
	previousClient := dialTestEndpoint(t, address)
	defer previousClient.Close()
	sendTokenMessage(t, previousClient, protocol.TypeConnect, 1, previousToken, 0, 0)
	if result := readTestMessage(t, previousClient); result.Type != protocol.TypePairFailed ||
		decodeErrorResponse(t, result).Code != "SERVER_UNAVAILABLE" {
		t.Fatal("replacement relay accepted a previous token")
	}

	freshPair, freshOffer := pair(address, strings.Repeat("b2", 32))
	if freshPair.SessionID == previousPair.SessionID || freshOffer.RouteID == previousOffer.RouteID ||
		freshOffer.BindingKey == previousOffer.BindingKey {
		t.Fatal("replacement relay reused a session or route credential")
	}
	credential := dataOfferCredential(t, previousOffer, dataplane.ServerEndpointRole)
	staleHello, err := dataplane.Decode(mustRelayTestHello(t, credential, 1))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := registry.Bind(staleHello, &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 50033}); !errors.Is(err, dataplane.ErrRouteNotFound) {
		t.Fatalf("previous route bind = %v, want ErrRouteNotFound", err)
	}
}

func TestPairOffersIsolatedDataPlaneCredentials(t *testing.T) {
	address, dataAddress, registry, stopServer := startDataOfferTestServer(t)
	defer stopServer()

	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()

	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "data-offer-key")
	if result := readTestMessage(t, serverConnection); result.Type != protocol.TypeRegisterOK {
		t.Fatalf("register response type = %d, want TypeRegisterOK", result.Type)
	}
	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "data-offer-key")
	serverOfferMessage := readTestMessage(t, serverConnection)
	clientOfferMessage := readTestMessage(t, clientConnection)
	if serverOfferMessage.Type != protocol.TypeDataOffer || clientOfferMessage.Type != protocol.TypeDataOffer {
		t.Fatalf("offer response types = (%d, %d), want TypeDataOffer",
			serverOfferMessage.Type, clientOfferMessage.Type)
	}
	serverPair := readTestMessage(t, serverConnection)
	clientPair := readTestMessage(t, clientConnection)
	if serverPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK {
		t.Fatalf("pair response types = (%d, %d), want TypePairOK", serverPair.Type, clientPair.Type)
	}
	if serverOfferMessage.SessionID != serverPair.SessionID || clientOfferMessage.SessionID != clientPair.SessionID {
		t.Fatal("data offer session ID does not match the paired session")
	}

	serverOffer := decodeDataOffer(t, serverOfferMessage)
	clientOffer := decodeDataOffer(t, clientOfferMessage)
	if !serverOffer.KeyRotation || !clientOffer.KeyRotation {
		t.Fatal("mutually supported traffic key rotation was not negotiated")
	}
	if serverOffer.Role != dataplane.ServerEndpointRole || clientOffer.Role != dataplane.ClientEndpointRole {
		t.Fatalf("data offer roles = (%d, %d), want (server, client)", serverOffer.Role, clientOffer.Role)
	}
	if serverOffer.RouteID != clientOffer.RouteID || serverOffer.Generation != clientOffer.Generation ||
		serverOffer.ConversationID != clientOffer.ConversationID || serverOffer.ConversationID == 0 {
		t.Fatal("paired endpoints received different data route identifiers")
	}
	if serverOffer.BindingKey == clientOffer.BindingKey {
		t.Fatal("paired endpoints received the same binding key")
	}
	if serverOffer.Address != dataAddress.String() || clientOffer.Address != dataAddress.String() {
		t.Fatalf("data offer addresses = (%q, %q), want %q",
			serverOffer.Address, clientOffer.Address, dataAddress.String())
	}
	routeID := serverOffer.RouteID
	if state, exists := registry.State(routeID); !exists || state != dataplane.PendingRouteState {
		t.Fatalf("data route state = (%v, %t), want pending active record", state, exists)
	}
	serverUDP := listenRelayTestUDP(t)
	defer serverUDP.Close()
	clientUDP := listenRelayTestUDP(t)
	defer clientUDP.Close()
	serverCredential := dataOfferCredential(t, serverOffer, dataplane.ServerEndpointRole)
	clientCredential := dataOfferCredential(t, clientOffer, dataplane.ClientEndpointRole)
	writeRelayTestUDP(t, serverUDP, dataAddress, mustRelayTestHello(t, serverCredential, 1))
	writeRelayTestUDP(t, clientUDP, dataAddress, mustRelayTestHello(t, clientCredential, 1))
	waitForDataRouteState(t, registry, routeID, dataplane.ActiveRouteState)
	verifyRelayReady(t, readRelayTestUDP(t, serverUDP), serverCredential)
	verifyRelayReady(t, readRelayTestUDP(t, clientUDP), clientCredential)

	dataPacket, err := dataplane.Encode(dataplane.Envelope{
		Type:       dataplane.TypeData,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   2,
		Payload:    []byte("control-issued-route"),
	})
	if err != nil {
		t.Fatalf("dataplane.Encode returned an error: %v", err)
	}
	writeRelayTestUDP(t, serverUDP, dataAddress, dataPacket)
	if received := readRelayTestUDP(t, clientUDP); string(received) != string(dataPacket) {
		t.Fatalf("forwarded data packet mismatch: %x", received)
	}

	if err := clientConnection.Close(); err != nil {
		t.Fatalf("client Close returned an error: %v", err)
	}
	waitForRouteRemoval(t, registry, routeID)
}

func TestOldPeerReceivesOfferWithoutKeyRotation(t *testing.T) {
	address, _, _, stop := startDataOfferTestServer(t)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendTestHelloWithCapabilities(t, clientConnection, "client", relayCapabilities & ^capabilityKeyRotation)
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "rotation-compatibility-key")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "rotation-compatibility-key")
	serverOffer := decodeDataOffer(t, readTestMessage(t, serverConnection))
	clientOffer := decodeDataOffer(t, readTestMessage(t, clientConnection))
	if serverOffer.KeyRotation || clientOffer.KeyRotation {
		t.Fatal("rotation enabled without mutual capability support")
	}
}

func verifyRelayReady(
	t *testing.T,
	packet []byte,
	credential dataplane.BindingCredential,
) {
	t.Helper()
	envelope, err := dataplane.Decode(packet)
	if err != nil {
		t.Fatalf("dataplane.Decode ready returned an error: %v", err)
	}
	if err := dataplane.VerifyReady(credential, envelope); err != nil {
		t.Fatalf("dataplane.VerifyReady returned an error: %v", err)
	}
}

func startDataOfferTestServer(t *testing.T) (string, *net.UDPAddr, *dataplane.Registry, func()) {
	t.Helper()
	return startDataOfferTestServerWithTTL(t, time.Minute)
}

func startDataOfferTestServerWithTTL(t *testing.T, ttl time.Duration) (string, *net.UDPAddr, *dataplane.Registry, func()) {
	t.Helper()

	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("net.Listen returned an error: %v", err)
	}
	registry := dataplane.NewRegistry()
	dataServer, err := dataplane.NewServer(registry, log.New(io.Discard, "", 0))
	if err != nil {
		listener.Close()
		t.Fatalf("dataplane.NewServer returned an error: %v", err)
	}
	dataConnection := listenRelayTestUDP(t)
	dataAddress := dataConnection.LocalAddr().(*net.UDPAddr)
	relayServer, err := NewServer(Config{
		Address:            listener.Addr().String(),
		MaximumPayload:     testMaximumPayload,
		PairTimeout:        5 * time.Second,
		IdleTimeout:        5 * time.Second,
		WriteTimeout:       2 * time.Second,
		DataAddress:        dataAddress.String(),
		DataRouteTTL:       ttl,
		DataRegistry:       registry,
		AllowLegacyPairing: true,
	}, log.New(io.Discard, "", 0))
	if err != nil {
		listener.Close()
		dataConnection.Close()
		t.Fatalf("NewServer returned an error: %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 2)
	go func() {
		done <- relayServer.Serve(ctx, listener)
	}()
	go func() {
		done <- dataServer.Serve(ctx, dataConnection)
	}()
	stop := func() {
		cancel()
		for service := 0; service < 2; service++ {
			select {
			case err := <-done:
				if err != nil {
					t.Errorf("Serve returned an error: %v", err)
				}
			case <-time.After(2 * time.Second):
				t.Error("kturn service did not stop within timeout")
			}
		}
	}
	return listener.Addr().String(), dataAddress, registry, stop
}

func decodeDataOffer(t *testing.T, message protocol.Message) dataplane.Offer {
	t.Helper()

	offer, err := dataplane.DecodeOffer(message.Payload)
	if err != nil {
		t.Fatalf("dataplane.DecodeOffer returned an error: %v", err)
	}
	return offer
}

func dataOfferCredential(
	t *testing.T,
	offer dataplane.Offer,
	role dataplane.EndpointRole,
) dataplane.BindingCredential {
	t.Helper()
	return dataplane.BindingCredential{
		RouteID:        offer.RouteID,
		Generation:     offer.Generation,
		ConversationID: offer.ConversationID,
		Role:           role,
		BindingKey:     offer.BindingKey,
	}
}

func mustRelayTestHello(
	t *testing.T,
	credential dataplane.BindingCredential,
	sequence uint64,
) []byte {
	t.Helper()
	nonce := [16]byte{1, 2, 3, byte(sequence)}
	packet, err := dataplane.BuildHello(credential, nonce, sequence)
	if err != nil {
		t.Fatalf("dataplane.BuildHello returned an error: %v", err)
	}
	return packet
}

func listenRelayTestUDP(t *testing.T) *net.UDPConn {
	t.Helper()
	connection, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 0})
	if err != nil {
		t.Fatalf("net.ListenUDP returned an error: %v", err)
	}
	return connection
}

func writeRelayTestUDP(
	t *testing.T,
	connection *net.UDPConn,
	address *net.UDPAddr,
	packet []byte,
) {
	t.Helper()
	if _, err := connection.WriteToUDP(packet, address); err != nil {
		t.Fatalf("WriteToUDP returned an error: %v", err)
	}
}

func readRelayTestUDP(t *testing.T, connection *net.UDPConn) []byte {
	t.Helper()
	if err := connection.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatalf("SetReadDeadline returned an error: %v", err)
	}
	buffer := make([]byte, dataplane.MaximumDatagramSize)
	read, _, err := connection.ReadFromUDP(buffer)
	if err != nil {
		t.Fatalf("ReadFromUDP returned an error: %v", err)
	}
	return append([]byte(nil), buffer[:read]...)
}

func waitForDataRouteState(
	t *testing.T,
	registry *dataplane.Registry,
	routeID [16]byte,
	expected dataplane.RouteState,
) {
	t.Helper()
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		state, exists := registry.State(routeID)
		if exists && state == expected {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("data route did not reach state %v", expected)
}

func waitForRouteRemoval(t *testing.T, registry *dataplane.Registry, routeID [16]byte) {
	t.Helper()
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		if _, exists := registry.State(routeID); !exists {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatal("data route was not removed after endpoint disconnect")
}
