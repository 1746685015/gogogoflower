package dataplane

import (
	"context"
	"errors"
	"net"
	"testing"
	"time"
)

func TestUDPServerForwardsOnlyActiveRoute(t *testing.T) {
	registry := NewRegistry()
	serverCredential, clientCredential, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create returned an error: %v", err)
	}
	dataServer, err := NewServerWithConfig(registry, nil, ServerConfig{
		MaximumPacketsPerSecond: 1,
		MaximumBytesPerSecond:   1024 * 1024,
		PacketBurst:             4,
		ByteBurst:               1024 * 1024,
	})
	if err != nil {
		t.Fatalf("NewServer returned an error: %v", err)
	}
	dataServer.rateLimiter.now = func() time.Time { return time.Unix(1000, 0) }
	relayConnection := listenUDP(t)
	serverConnection := listenUDP(t)
	clientConnection := listenUDP(t)
	attackerConnection := listenUDP(t)
	relayAddress := relayConnection.LocalAddr().(*net.UDPAddr)

	ctx, cancel := context.WithCancel(context.Background())
	serveDone := make(chan error, 1)
	go func() {
		serveDone <- dataServer.Serve(ctx, relayConnection)
	}()
	t.Cleanup(func() {
		cancel()
		_ = serverConnection.Close()
		_ = clientConnection.Close()
		_ = attackerConnection.Close()
		select {
		case err := <-serveDone:
			if err != nil {
				t.Errorf("Serve returned an error: %v", err)
			}
		case <-time.After(time.Second):
			t.Error("Serve did not stop after cancellation")
		}
	})

	writeUDP(t, serverConnection, relayAddress, mustHello(t, serverCredential, 1))
	writeUDP(t, clientConnection, relayAddress, mustHello(t, clientCredential, 1))
	waitForRouteState(t, registry, serverCredential.RouteID, ActiveRouteState)
	verifyReadyPacket(t, readUDP(t, serverConnection), serverCredential)
	verifyReadyPacket(t, readUDP(t, clientConnection), clientCredential)

	payload := []byte("opaque-kcp-payload")
	dataPacket, err := Encode(Envelope{
		Type:       TypeData,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   2,
		Payload:    payload,
	})
	if err != nil {
		t.Fatalf("Encode returned an error: %v", err)
	}
	writeUDP(t, attackerConnection, relayAddress, dataPacket)
	expectUDPTimeout(t, clientConnection)

	writeUDP(t, serverConnection, relayAddress, dataPacket)
	received := readUDP(t, clientConnection)
	if string(received) != string(dataPacket) {
		t.Fatalf("forwarded packet mismatch: %x", received)
	}

	replyPacket, err := Encode(Envelope{
		Type:       TypeData,
		RouteID:    clientCredential.RouteID,
		Generation: clientCredential.Generation,
		Sequence:   2,
		Payload:    []byte("reply"),
	})
	if err != nil {
		t.Fatalf("Encode returned an error: %v", err)
	}
	writeUDP(t, clientConnection, relayAddress, replyPacket)
	if received := readUDP(t, serverConnection); string(received) != string(replyPacket) {
		t.Fatalf("reply packet mismatch: %x", received)
	}
	writeUDP(t, serverConnection, relayAddress, dataPacket)
	expectUDPTimeout(t, clientConnection)

	statistics := dataServer.Statistics()
	if statistics.Forwarded != 2 || statistics.Dropped < 2 || statistics.Bound != 2 ||
		statistics.RateLimited != 1 {
		t.Fatalf("unexpected statistics: %#v", statistics)
	}
}

func TestGlobalUDPBudgetLimitsPeerPacketsAndPreservesBinding(t *testing.T) {
	registry := NewRegistry()
	dataServer, err := NewServerWithConfig(registry, nil, ServerConfig{GlobalPacketBurst: 2})
	if err != nil {
		t.Fatal(err)
	}
	dataServer.globalLimiter.now = func() time.Time { return time.Unix(3000, 0) }
	relayConnection := listenUDP(t)
	defer relayConnection.Close()
	bindRoute := func() (BindingCredential, *net.UDPConn, *net.UDPConn) {
		t.Helper()
		serverCredential, clientCredential, err := registry.Create(time.Minute)
		if err != nil {
			t.Fatal(err)
		}
		source, destination := listenUDP(t), listenUDP(t)
		t.Cleanup(func() {
			source.Close()
			destination.Close()
		})
		dataServer.handlePacket(relayConnection, source.LocalAddr().(*net.UDPAddr), mustHello(t, serverCredential, 1))
		dataServer.handlePacket(relayConnection, destination.LocalAddr().(*net.UDPAddr), mustHello(t, clientCredential, 1))
		verifyReadyPacket(t, readUDP(t, source), serverCredential)
		verifyReadyPacket(t, readUDP(t, destination), clientCredential)
		return serverCredential, source, destination
	}
	makePacket := func(credential BindingCredential, kind PacketType, sequence uint64) []byte {
		t.Helper()
		packet, err := Encode(Envelope{
			Type:       kind,
			RouteID:    credential.RouteID,
			Generation: credential.Generation,
			Sequence:   sequence,
			Payload:    []byte("opaque"),
		})
		if err != nil {
			t.Fatal(err)
		}
		return packet
	}
	first, source, destination := bindRoute()
	dataServer.handlePacket(relayConnection, relayConnection.LocalAddr().(*net.UDPAddr), makePacket(first, TypeData, 2))
	for index, kind := range []PacketType{TypeData, TypeKeyUpdate} {
		packet := makePacket(first, kind, uint64(index)+2)
		dataServer.handlePacket(relayConnection, destination.LocalAddr().(*net.UDPAddr), packet)
		if received := readUDP(t, source); string(received) != string(packet) {
			t.Fatalf("available aggregate budget did not forward packet type %v", kind)
		}
	}

	second, source, _ := bindRoute()
	for index, kind := range []PacketType{TypeData, TypeKeyUpdate, TypeKeyUpdateAck} {
		packet := makePacket(second, kind, uint64(index)+2)
		dataServer.handlePacket(relayConnection, source.LocalAddr().(*net.UDPAddr), packet)
	}

	statistics := dataServer.Statistics()
	if statistics.GlobalRateLimited != 3 || statistics.RateLimited != 0 ||
		statistics.Dropped != 4 || statistics.Forwarded != 2 || statistics.Bound != 4 {
		t.Fatalf("unexpected aggregate UDP statistics: %#v", statistics)
	}
}

func TestUDPServerSurvivesOversizedDatagramAndCleansRevokedRouteBuckets(t *testing.T) {
	registry := NewRegistry()
	dataServer, err := NewServer(registry, nil)
	if err != nil {
		t.Fatal(err)
	}
	relayConnection := listenUDP(t)
	defer relayConnection.Close()
	relayAddress := relayConnection.LocalAddr().(*net.UDPAddr)

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- dataServer.Serve(ctx, relayConnection) }()
	defer func() {
		cancel()
		if serveErr := <-done; serveErr != nil {
			t.Errorf("Serve() returned error: %v", serveErr)
		}
	}()

	serverCredential, clientCredential, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	serverConn := listenUDP(t)
	defer serverConn.Close()
	clientConn := listenUDP(t)
	defer clientConn.Close()

	// Send an oversized 2048-byte datagram first; Serve must drop it without exiting.
	writeUDP(t, serverConn, relayAddress, make([]byte, 2048))

	writeUDP(t, serverConn, relayAddress, mustHello(t, serverCredential, 1))
	writeUDP(t, clientConn, relayAddress, mustHello(t, clientCredential, 1))
	verifyReadyPacket(t, readUDP(t, serverConn), serverCredential)
	verifyReadyPacket(t, readUDP(t, clientConn), clientCredential)

	packet, err := Encode(Envelope{
		Type:       TypeData,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   2,
		Payload:    []byte("survived-oversized"),
	})
	if err != nil {
		t.Fatal(err)
	}
	writeUDP(t, serverConn, relayAddress, packet)
	if got := readUDP(t, clientConn); string(got) != string(packet) {
		t.Fatalf("UDP forward after oversized datagram mismatch: %x", got)
	}

	registry.Revoke(serverCredential.RouteID)
	dataServer.rateLimiter.mutex.Lock()
	_, stillTracked := dataServer.rateLimiter.buckets[serverCredential.RouteID]
	dataServer.rateLimiter.mutex.Unlock()
	if stillTracked {
		t.Fatal("revoked route bucket was not removed from rateLimiter")
	}
}

func TestUnauthenticatedRebindProofDoesNotConsumeRateLimiterSlots(t *testing.T) {
	registry := NewRegistry()
	dataServer, err := NewServer(registry, nil)
	if err != nil {
		t.Fatalf("NewServer() error = %v", err)
	}
	relayConnection := listenUDP(t)
	defer relayConnection.Close()
	serverAddress := relayConnection.LocalAddr().(*net.UDPAddr)

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- dataServer.Serve(ctx, relayConnection) }()
	defer func() {
		cancel()
		if serveErr := <-done; serveErr != nil {
			t.Errorf("Serve() returned error: %v", serveErr)
		}
	}()

	serverCredential, _, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatalf("Create() error = %v", err)
	}
	attacker := listenUDP(t)
	defer attacker.Close()

	// Flood bogus TypeRebindProof packets with random unknown RouteIDs and invalid HMACs
	// for the real RouteID. None of them may allocate slots in rebindLimiter.
	for i := 0; i < 64; i++ {
		var bogusRoute [16]byte
		bogusRoute[0] = byte(i + 1)
		bogusRoute[15] = 0xEE
		bogusPayload := make([]byte, helloPayloadSize)
		bogusPayload[0] = byte(ServerEndpointRole)
		bogusPayload[1] = 1
		packet, err := Encode(Envelope{
			Type:       TypeRebindProof,
			RouteID:    bogusRoute,
			Generation: 1,
			Sequence:   uint64(i + 1),
			Payload:    bogusPayload,
		})
		if err != nil {
			t.Fatalf("Encode() error = %v", err)
		}
		writeUDP(t, attacker, serverAddress, packet)
	}
	// Also send an unauthenticated TypeRebindProof targeting the real RouteID.
	badRealPayload := make([]byte, helloPayloadSize)
	badRealPayload[0] = byte(ServerEndpointRole)
	badRealPayload[1] = 9
	badRealPacket, err := Encode(Envelope{
		Type:       TypeRebindProof,
		RouteID:    serverCredential.RouteID,
		Generation: serverCredential.Generation,
		Sequence:   99,
		Payload:    badRealPayload,
	})
	if err != nil {
		t.Fatalf("Encode() error = %v", err)
	}
	writeUDP(t, attacker, serverAddress, badRealPacket)

	deadline := time.Now().Add(time.Second)
	for dataServer.Statistics().Dropped < 65 && time.Now().Before(deadline) {
		time.Sleep(2 * time.Millisecond)
	}
	if dataServer.Statistics().Dropped < 65 {
		t.Fatalf("Dropped = %d, want >= 65", dataServer.Statistics().Dropped)
	}
	dataServer.rebindLimiter.mutex.Lock()
	rebindTracked := len(dataServer.rebindLimiter.buckets)
	dataServer.rebindLimiter.mutex.Unlock()
	if rebindTracked != 0 {
		t.Fatalf("unauthenticated TypeRebindProof polluted rebindLimiter with %d tracked routes, want 0", rebindTracked)
	}
}

func verifyReadyPacket(t *testing.T, packet []byte, credential BindingCredential) {
	t.Helper()
	envelope, err := Decode(packet)
	if err != nil {
		t.Fatalf("Decode ready packet returned an error: %v", err)
	}
	if err := VerifyReady(credential, envelope); err != nil {
		t.Fatalf("VerifyReady returned an error: %v", err)
	}
}

func listenUDP(t *testing.T) *net.UDPConn {
	t.Helper()
	connection, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 0})
	if err != nil {
		t.Fatalf("ListenUDP returned an error: %v", err)
	}
	return connection
}

func writeUDP(t *testing.T, connection *net.UDPConn, address *net.UDPAddr, packet []byte) {
	t.Helper()
	if _, err := connection.WriteToUDP(packet, address); err != nil {
		t.Fatalf("WriteToUDP returned an error: %v", err)
	}
}

func readUDP(t *testing.T, connection *net.UDPConn) []byte {
	t.Helper()
	if err := connection.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatalf("SetReadDeadline returned an error: %v", err)
	}
	buffer := make([]byte, MaximumDatagramSize)
	read, _, err := connection.ReadFromUDP(buffer)
	if err != nil {
		t.Fatalf("ReadFromUDP returned an error: %v", err)
	}
	return append([]byte(nil), buffer[:read]...)
}

func expectUDPTimeout(t *testing.T, connection *net.UDPConn) {
	t.Helper()
	if err := connection.SetReadDeadline(time.Now().Add(50 * time.Millisecond)); err != nil {
		t.Fatalf("SetReadDeadline returned an error: %v", err)
	}
	buffer := make([]byte, MaximumDatagramSize)
	_, _, err := connection.ReadFromUDP(buffer)
	var networkError net.Error
	if !errors.As(err, &networkError) || !networkError.Timeout() {
		t.Fatalf("ReadFromUDP error = %v, want timeout", err)
	}
}

func waitForRouteState(t *testing.T, registry *Registry, routeID [16]byte, expected RouteState) {
	t.Helper()
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		state, exists := registry.State(routeID)
		if exists && state == expected {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("route did not reach state %v", expected)
}
