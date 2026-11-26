package relay

import (
	"bytes"
	"net"
	"strings"
	"testing"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestFileSessionNegotiationAndMessageIsolation(t *testing.T) {
	address, _, _, stop := startDataOfferTestServer(t)
	defer stop()
	host := dialTestEndpoint(t, address)
	defer host.Close()
	client := dialTestEndpoint(t, address)
	defer client.Close()

	// The Host can also offer a KCP desktop. The Viewer requests files without desktop capabilities.
	sendTestHelloWithCapabilities(t, host, "server", relayCapabilities&^capabilityTLSTCPFallback)
	sendTestHelloWithCapabilities(t, client, "client",
		relayCapabilities&^(desktopModeCapabilities|capabilityKCPData|capabilityTLSTCPFallback))
	token := strings.Repeat("b1", 32)
	sendTokenMessage(t, host, protocol.TypeRegister, 1, token, 60, 1)
	if reply := readTestMessage(t, host); reply.Type != protocol.TypeRegisterOK {
		t.Fatalf("register = %v %s", reply.Type, reply.Payload)
	}
	sendTokenMessage(t, client, protocol.TypeConnect, 2, token, 0, 0)
	hostPair := readTestMessage(t, host)
	clientPair := readTestMessage(t, client)
	// On a KCP desktop, the first reply would be a DATA_OFFER.
	if hostPair.Type != protocol.TypePairOK || clientPair.Type != protocol.TypePairOK ||
		hostPair.SessionID != clientPair.SessionID ||
		!bytes.Equal(hostPair.Payload, []byte{rdpBackendFiles}) ||
		!bytes.Equal(clientPair.Payload, hostPair.Payload) {
		t.Fatalf("files-only pair = (%v %x, %v %x)", hostPair.Type, hostPair.Payload, clientPair.Type, clientPair.Payload)
	}

	for _, item := range []struct {
		source      net.Conn
		messageType protocol.MessageType
		payload     []byte
	}{
		{host, protocol.TypeInvitation, nil},
		{host, protocol.TypeControlGranted, nil},
		{host, protocol.TypeDiagnosticResult, nil},
		{client, protocol.TypeTunnelData, []byte{0xAA}},
		{client, protocol.TypeControlRequest, nil},
		{client, protocol.TypeCommandOffer, nil},
		{client, protocol.TypeTerminalOpen, nil},
		{client, protocol.TypeDiagnosticRequest, nil},
		{client, protocol.TypeTransportReady, nil},
		{client, protocol.TypeViewerReady, nil},
		{client, protocol.TypeTransportRestart, []byte{1, 1, 2, 0}},
	} {
		writeTestMessage(t, item.source, protocol.Message{
			Type: item.messageType, RequestID: 3, SessionID: clientPair.SessionID, Payload: item.payload,
		})
		reply := readTestMessage(t, item.source)
		if reply.Type != protocol.TypeError || decodeErrorResponse(t, reply).Code != "NOT_AUTHORIZED" {
			t.Fatalf("files-only session did not deny frame %v: %v %s", item.messageType, reply.Type, reply.Payload)
		}
	}

	for _, item := range []struct {
		source      net.Conn
		destination net.Conn
		messageType protocol.MessageType
	}{
		{host, client, protocol.TypeKeyCommit},
		{client, host, protocol.TypeKeyReveal},
		{host, client, protocol.TypeKeyConfirmation},
		{host, client, protocol.TypeStreaming},
		{client, host, protocol.TypeFileListRequest},
		{host, client, protocol.TypeFileListResult},
		{client, host, protocol.TypeFilePullRequest},
		{host, client, protocol.TypeFileOffer},
		{client, host, protocol.TypeFileAccept},
		{host, client, protocol.TypeFileChunk},
		{client, host, protocol.TypeFileAck},
		{host, client, protocol.TypeFileFinish},
		{client, host, protocol.TypeFileVerify},
		{host, client, protocol.TypeFileCancel},
		{host, client, protocol.TypeTaskError},
	} {
		message := protocol.Message{
			Type: item.messageType, RequestID: 4, SessionID: clientPair.SessionID, Payload: []byte("file-session frame"),
		}
		writeTestMessage(t, item.source, message)
		reply := readTestMessage(t, item.destination)
		if reply.Type != message.Type || reply.RequestID != message.RequestID ||
			reply.SessionID != message.SessionID || !bytes.Equal(reply.Payload, message.Payload) {
			t.Fatalf("forwarded frame = %v %x, want %v %x", reply.Type, reply.Payload, message.Type, message.Payload)
		}
	}
}

func TestUnsupportedFileSessionDoesNotConsumeDesktopToken(t *testing.T) {
	address, stop := startTestServer(t)
	defer stop()
	host := dialTestEndpoint(t, address)
	defer host.Close()
	files := dialTestEndpoint(t, address)
	defer files.Close()

	sendTestHelloWithCapabilities(t, host, "server", relayCapabilities&^capabilityBackendFiles)
	sendTestHelloWithCapabilities(t, files, "client", relayCapabilities&^desktopModeCapabilities)
	token := strings.Repeat("b2", 32)
	sendTokenMessage(t, host, protocol.TypeRegister, 1, token, 60, 1)
	if reply := readTestMessage(t, host); reply.Type != protocol.TypeRegisterOK {
		t.Fatalf("register = %v %s", reply.Type, reply.Payload)
	}
	sendTokenMessage(t, files, protocol.TypeConnect, 2, token, 0, 0)
	if reply := readTestMessage(t, files); reply.Type != protocol.TypePairFailed ||
		decodeErrorResponse(t, reply).Code != "INCOMPATIBLE_BACKEND" {
		t.Fatalf("unsupported file pair = %v %s", reply.Type, reply.Payload)
	}

	desktop := dialTestEndpoint(t, address)
	defer desktop.Close()
	sendTokenMessage(t, desktop, protocol.TypeConnect, 3, token, 0, 0)
	if reply := readTestMessage(t, desktop); reply.Type != protocol.TypePairOK ||
		!bytes.Equal(reply.Payload, []byte{rdpBackendLoopback}) {
		t.Fatalf("desktop pair after incompatible file request = %v %x", reply.Type, reply.Payload)
	}
	if reply := readTestMessage(t, host); reply.Type != protocol.TypePairOK {
		t.Fatalf("desktop PairOK to host = %v %s", reply.Type, reply.Payload)
	}
}
