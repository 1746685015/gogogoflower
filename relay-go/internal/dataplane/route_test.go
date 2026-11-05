package dataplane

import (
	"encoding/hex"
	"errors"
	"net"
	"testing"
	"time"
)

func TestReadyGoldenVector(t *testing.T) {
	credential := BindingCredential{
		Generation:     0x0102030405060708,
		ConversationID: 0x11223344,
		Role:           ClientEndpointRole,
	}
	for index := range credential.RouteID {
		credential.RouteID[index] = byte(index)
	}
	for index := range credential.BindingKey {
		credential.BindingKey[index] = byte(0x20 + index)
	}
	packet, err := BuildReady(credential, 12)
	if err != nil {
		t.Fatalf("BuildReady returned an error: %v", err)
	}
	const expected = "5244553201020000002c0021000102030405060708090a0b0c0d0e0f" +
		"0102030405060708000000000000000c02f796ec068557ff3092af1f6ec4" +
		"e1dda4c3b70c358c48e452e001705bd001e626"
	if actual := hex.EncodeToString(packet); actual != expected {
		t.Fatalf("ready packet = %s, want %s", actual, expected)
	}
}

func TestRouteRequiresBothAuthenticatedEndpoints(t *testing.T) {
	registry := NewRegistry()
	serverCredential, clientCredential, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create returned an error: %v", err)
	}
	serverAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41001}
	clientAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41002}

	serverHello := mustHello(t, serverCredential, 1)
	state, err := registry.Bind(mustDecode(t, serverHello), serverAddress)
	if err != nil {
		t.Fatalf("Bind server returned an error: %v", err)
	}
	if state != ServerAuthenticatedRouteState {
		t.Fatalf("server bind state = %v, want %v", state, ServerAuthenticatedRouteState)
	}

	data := Envelope{
		Type:       TypeData,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   2,
		Payload:    []byte("payload"),
	}
	if _, err := registry.Peer(data, serverAddress); !errors.Is(err, ErrRouteNotActive) {
		t.Fatalf("Peer error = %v, want %v", err, ErrRouteNotActive)
	}

	clientHello := mustHello(t, clientCredential, 1)
	state, err = registry.Bind(mustDecode(t, clientHello), clientAddress)
	if err != nil {
		t.Fatalf("Bind client returned an error: %v", err)
	}
	if state != ActiveRouteState {
		t.Fatalf("client bind state = %v, want %v", state, ActiveRouteState)
	}

	peer, err := registry.Peer(data, serverAddress)
	if err != nil {
		t.Fatalf("Peer server returned an error: %v", err)
	}
	if !sameUDPAddress(peer, clientAddress) {
		t.Fatalf("server peer = %v, want %v", peer, clientAddress)
	}
	peer, err = registry.Peer(data, clientAddress)
	if err != nil {
		t.Fatalf("Peer client returned an error: %v", err)
	}
	if !sameUDPAddress(peer, serverAddress) {
		t.Fatalf("client peer = %v, want %v", peer, serverAddress)
	}
}

func TestRouteRejectsInvalidBindingAndSource(t *testing.T) {
	registry := NewRegistry()
	serverCredential, clientCredential, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create returned an error: %v", err)
	}
	serverAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 42001}
	clientAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 42002}
	attackerAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 42003}

	invalidCredential := serverCredential
	invalidCredential.BindingKey[0] ^= 0xff
	invalidHello := mustDecode(t, mustHello(t, invalidCredential, 1))
	if _, err := registry.Bind(invalidHello, serverAddress); !errors.Is(err, ErrInvalidCredential) {
		t.Fatalf("Bind error = %v, want %v", err, ErrInvalidCredential)
	}

	if _, err := registry.Bind(mustDecode(t, mustHello(t, serverCredential, 1)), serverAddress); err != nil {
		t.Fatalf("Bind server returned an error: %v", err)
	}
	if _, err := registry.Bind(mustDecode(t, mustHello(t, clientCredential, 1)), clientAddress); err != nil {
		t.Fatalf("Bind client returned an error: %v", err)
	}
	if _, err := registry.Bind(mustDecode(t, mustHello(t, serverCredential, 2)), attackerAddress); !errors.Is(err, ErrAddressMismatch) {
		t.Fatalf("rebind error = %v, want %v", err, ErrAddressMismatch)
	}

	data := Envelope{
		Type:       TypeData,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   2,
		Payload:    []byte("payload"),
	}
	if _, err := registry.Peer(data, attackerAddress); !errors.Is(err, ErrSourceMismatch) {
		t.Fatalf("Peer error = %v, want %v", err, ErrSourceMismatch)
	}
}

func TestRouteExpirationAndRevocation(t *testing.T) {
	now := time.Unix(100, 0)
	registry := NewRegistry()
	registry.now = func() time.Time { return now }
	serverCredential, _, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create returned an error: %v", err)
	}
	if !registry.Revoke(serverCredential.RouteID) {
		t.Fatal("Revoke returned false for an active route")
	}
	if _, exists := registry.State(serverCredential.RouteID); exists {
		t.Fatal("revoked route still exists")
	}

	serverCredential, _, err = registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create returned an error: %v", err)
	}
	now = now.Add(time.Minute)
	if removed := registry.RemoveExpired(); removed != 1 {
		t.Fatalf("RemoveExpired = %d, want 1", removed)
	}
	if _, exists := registry.State(serverCredential.RouteID); exists {
		t.Fatal("expired route still exists")
	}
}

func mustHello(t *testing.T, credential BindingCredential, sequence uint64) []byte {
	t.Helper()
	nonce := [helloNonceSize]byte{1, 2, 3, byte(sequence)}
	packet, err := BuildHello(credential, nonce, sequence)
	if err != nil {
		t.Fatalf("BuildHello returned an error: %v", err)
	}
	return packet
}

func mustDecode(t *testing.T, packet []byte) Envelope {
	t.Helper()
	envelope, err := Decode(packet)
	if err != nil {
		t.Fatalf("Decode returned an error: %v", err)
	}
	return envelope
}
