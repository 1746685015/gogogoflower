package relay

import (
	"fmt"
	"strings"
	"testing"
)

func TestDecodeHelloRequestNegotiatesRequiredCapabilities(t *testing.T) {
	payload := []byte(fmt.Sprintf(
		`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"SERVER",`+
			`"Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`,
		relayCapabilities,
		strings.Repeat("a5", 32),
	))
	request, err := decodeHelloRequest(payload, 64*1024)
	if err != nil {
		t.Fatalf("decodeHelloRequest() error = %v", err)
	}
	if request.Role != "server" || request.Capabilities != relayCapabilities ||
		request.MaximumPayload != 64*1024 {
		t.Fatalf("decoded HELLO = %+v", request)
	}
}

func TestDecodeHelloRequestAllowsRelayToLowerMaximumPayload(t *testing.T) {
	payload := []byte(fmt.Sprintf(
		`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client",`+
			`"Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`,
		relayCapabilities,
		strings.Repeat("02", 32),
	))
	request, err := decodeHelloRequest(payload, 32*1024)
	if err != nil {
		t.Fatalf("decodeHelloRequest() error = %v", err)
	}
	if request.MaximumPayload != 64*1024 {
		t.Fatalf("offered maximum payload = %d, want 65536", request.MaximumPayload)
	}
}

func TestDecodeHelloRequestRejectsIncompatibleOrMalformedValues(t *testing.T) {
	validNonce := strings.Repeat("01", 32)
	tests := []string{
		fmt.Sprintf(`{"ProtocolVersion":1,"BuildVersion":"0.1.0","Role":"client","Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`, relayCapabilities, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"bad version","Role":"client","Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`, relayCapabilities, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"peer","Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`, relayCapabilities, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client","Capabilities":0,"Nonce":"%s","MaximumPayload":65536}`, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client","Capabilities":%d,"Nonce":"invalid","MaximumPayload":65536}`, relayCapabilities),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client","Capabilities":%d,"Nonce":"%s","MaximumPayload":0}`, relayCapabilities, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client","Capabilities":%d,"Nonce":"%s","MaximumPayload":65536,"Unknown":1}`, relayCapabilities, validNonce),
		fmt.Sprintf(`{"ProtocolVersion":2,"ProtocolVersion":2,"BuildVersion":"0.1.0","Role":"client","Capabilities":%d,"Nonce":"%s","MaximumPayload":65536}`, relayCapabilities, validNonce),
	}
	for _, payload := range tests {
		if _, err := decodeHelloRequest([]byte(payload), 64*1024); err == nil {
			t.Fatalf("incompatible HELLO was accepted: %s", payload)
		}
	}
}
