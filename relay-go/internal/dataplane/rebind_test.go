package dataplane

import (
	"encoding/hex"
	"net"
	"testing"
	"time"
)

func TestRebindGoldenVectors(t *testing.T) {
	credential := BindingCredential{Generation: 0x0102030405060708, Role: ClientEndpointRole}
	for index := range credential.RouteID {
		credential.RouteID[index] = byte(index)
	}
	for index := range credential.BindingKey {
		credential.BindingKey[index] = byte(0x20 + index)
	}
	var nonce [helloNonceSize]byte
	for index := range nonce {
		nonce[index] = byte(index + 1)
	}
	for _, test := range []struct {
		kind PacketType
		hex  string
	}{
		{TypeRebindChallenge, "5244553201040000002c0031000102030405060708090a0b0c0d0e0f01020304050607080000000000000009020102030405060708090a0b0c0d0e0f108b93400acbec45504ff8b8512302ab6aed3a74ba4f0b77b152de2af1d559f018"},
		{TypeRebindProof, "5244553201050000002c0031000102030405060708090a0b0c0d0e0f01020304050607080000000000000009020102030405060708090a0b0c0d0e0f10f575cc96bbce9affc9489b51d30a237cb91dff554414a62d8e4ca1f9e17c7533"},
	} {
		packet, err := buildRebindPacket(credential, test.kind, nonce, 9)
		if err != nil || hex.EncodeToString(packet) != test.hex {
			t.Fatalf("rebind vector = %x, error %v", packet, err)
		}
	}
}

func TestRebindRequiresFreshProofFromChallengedAddress(t *testing.T) {
	now := time.Unix(1000, 0)
	registry := NewRegistry()
	registry.now = func() time.Time { return now }
	server, client, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	oldAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41001}
	newAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41002}
	peerAddress := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41003}
	_, _ = registry.Bind(mustDecode(t, mustHello(t, server, 1)), oldAddress)
	_, _ = registry.Bind(mustDecode(t, mustHello(t, client, 1)), peerAddress)
	hello := mustDecode(t, mustHello(t, server, 2))
	challenge, err := registry.BeginRebind(hello, newAddress)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := registry.BeginRebind(hello, peerAddress); err == nil {
		t.Fatal("challenge rate limit bypassed")
	}
	data := Envelope{Type: TypeData, RouteID: server.RouteID, Generation: server.Generation, Payload: []byte{1}}
	if _, err := registry.Peer(data, newAddress); err == nil {
		t.Fatal("HELLO alone changed binding")
	}
	envelope := mustDecode(t, challenge)
	nonce := [helloNonceSize]byte(envelope.Payload[1 : 1+helloNonceSize])
	proofBytes, _ := buildRebindPacket(server, TypeRebindProof, nonce, envelope.Sequence)
	proof := mustDecode(t, proofBytes)
	if registry.CompleteRebind(proof, peerAddress) == nil {
		t.Fatal("proof from unchallenged source accepted")
	}
	forged := mustDecode(t, proofBytes)
	forged.Payload[len(forged.Payload)-1] ^= 1
	if registry.CompleteRebind(forged, newAddress) == nil {
		t.Fatal("forged proof accepted")
	}
	if err := registry.CompleteRebind(proof, newAddress); err != nil {
		t.Fatal(err)
	}
	if _, err := registry.Peer(data, oldAddress); err == nil {
		t.Fatal("old source remains active")
	}
	if _, err := registry.Peer(data, newAddress); err != nil {
		t.Fatal(err)
	}
	if registry.CompleteRebind(proof, newAddress) == nil {
		t.Fatal("replayed proof accepted")
	}
	now = now.Add(time.Second)
	challenge, err = registry.BeginRebind(hello, oldAddress)
	if err != nil {
		t.Fatal(err)
	}
	envelope = mustDecode(t, challenge)
	nonce = [helloNonceSize]byte(envelope.Payload[1 : 1+helloNonceSize])
	proofBytes, _ = buildRebindPacket(server, TypeRebindProof, nonce, envelope.Sequence)
	now = now.Add(rebindWindow)
	if registry.CompleteRebind(mustDecode(t, proofBytes), oldAddress) == nil {
		t.Fatal("expired proof accepted")
	}
	registry.Revoke(server.RouteID)
	if registry.CompleteRebind(mustDecode(t, proofBytes), oldAddress) == nil {
		t.Fatal("revoked route accepted proof")
	}
}
