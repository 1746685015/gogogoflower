package relay

import (
	"bytes"
	"encoding/binary"
	"net"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestOnlyOwnerHeartbeatRenewsActiveDataLease(t *testing.T) {
	address, _, registry, stop := startDataOfferTestServerWithTTL(t, 4*time.Second)
	defer stop()
	serverConnection := dialTestEndpoint(t, address)
	defer serverConnection.Close()
	clientConnection := dialTestEndpoint(t, address)
	defer clientConnection.Close()
	sendKeyMessage(t, serverConnection, protocol.TypeRegister, 1, "data-lease-test-key")
	_ = readTestMessage(t, serverConnection)
	sendKeyMessage(t, clientConnection, protocol.TypeConnect, 2, "data-lease-test-key")
	serverOffer := decodeDataOffer(t, readTestMessage(t, serverConnection))
	clientOffer := decodeDataOffer(t, readTestMessage(t, clientConnection))
	serverPair := readTestMessage(t, serverConnection)
	_ = readTestMessage(t, clientConnection)
	serverUDP := listenRelayTestUDP(t)
	defer serverUDP.Close()
	clientUDP := listenRelayTestUDP(t)
	defer clientUDP.Close()
	for index, offer := range []dataplane.Offer{serverOffer, clientOffer} {
		credential := dataOfferCredential(t, offer, offer.Role)
		connection := serverUDP
		if index == 1 {
			connection = clientUDP
		}
		envelope, err := dataplane.Decode(mustRelayTestHello(t, credential, 1))
		if err != nil {
			t.Fatal(err)
		}
		if _, err := registry.Bind(envelope,
			connection.LocalAddr().(*net.UDPAddr)); err != nil {
			t.Fatal(err)
		}
	}
	time.Sleep(2100 * time.Millisecond)
	_ = serverConnection.SetDeadline(time.Now().Add(2 * time.Second))
	_ = clientConnection.SetDeadline(time.Now().Add(2 * time.Second))
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypePing, RequestID: 51, SessionID: [16]byte{99},
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypePong {
		t.Fatal("heartbeat reply missing")
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypePing, RequestID: 52, SessionID: serverPair.SessionID,
	})
	if result := readTestMessage(t, clientConnection); result.Type != protocol.TypePong {
		t.Fatal("forged session heartbeat renewed a lease")
	}
	serverLease := readTestMessage(t, serverConnection)
	clientLease := readTestMessage(t, clientConnection)
	if serverLease.Type != protocol.TypeDataLease || clientLease.Type != protocol.TypeDataLease ||
		serverLease.SessionID != serverPair.SessionID || !bytes.Equal(serverLease.Payload, clientLease.Payload) ||
		len(clientLease.Payload) != 32 || !bytes.Equal(clientLease.Payload[:16], clientOffer.RouteID[:]) ||
		binary.BigEndian.Uint64(clientLease.Payload[16:24]) != clientOffer.Generation ||
		int64(binary.BigEndian.Uint64(clientLease.Payload[24:])) <= clientOffer.ExpiresAtUnix {
		t.Fatal("lease renewal context did not match its route")
	}
	writeTestMessage(t, clientConnection, protocol.Message{
		Type: protocol.TypeDataLease, RequestID: 53, SessionID: serverPair.SessionID, Payload: clientLease.Payload,
	})
	if result := readTestMessage(t, clientConnection); decodeErrorResponse(t, result).Code != "UNEXPECTED_MESSAGE" {
		t.Fatal("endpoint could impersonate relay lease renewal")
	}
	_ = clientConnection.Close()
	waitForRouteRemoval(t, registry, clientOffer.RouteID)
}
