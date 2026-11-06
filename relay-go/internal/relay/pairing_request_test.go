package relay

import (
	"strings"
	"testing"
	"time"
)

const testPairingToken = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

func TestDecodeRegisterCredentialRequiresBoundedTokenPolicy(t *testing.T) {
	config := Config{
		MinimumPairingTokenLifetime: 30 * time.Second,
		MaximumPairingTokenLifetime: 15 * time.Minute,
		MaximumPairingTokenUses:     8,
	}
	now := time.Unix(1000, 0)
	credential, err := decodeRegisterCredential(
		[]byte(`{"Token":"`+testPairingToken+`","ExpiresInSeconds":300,"MaximumUses":1}`),
		config,
		now,
	)
	if err != nil {
		t.Fatalf("decodeRegisterCredential() error = %v", err)
	}
	if credential.value != testPairingToken || credential.maximumUses != 1 ||
		!credential.expiresAt.Equal(now.Add(5*time.Minute)) || credential.legacy {
		t.Fatalf("decoded credential = %#v", credential)
	}

	invalidRequests := []string{
		`{"Token":"` + testPairingToken + `","ExpiresInSeconds":29,"MaximumUses":1}`,
		`{"Token":"` + testPairingToken + `","ExpiresInSeconds":300,"MaximumUses":0}`,
		`{"Token":"` + testPairingToken + `","ExpiresInSeconds":300,"MaximumUses":9}`,
		`{"Token":"short","ExpiresInSeconds":300,"MaximumUses":1}`,
		`{"Token":"` + testPairingToken + `","ExpiresInSeconds":300,"MaximumUses":1,"Unknown":1}`,
	}
	for _, request := range invalidRequests {
		if _, err := decodeRegisterCredential([]byte(request), config, now); err == nil {
			t.Fatalf("invalid register request was accepted: %s", request)
		}
	}
}

func TestDecodeConnectCredentialNormalizesTokenAndRejectsPolicy(t *testing.T) {
	config := Config{}
	credential, err := decodeConnectCredential(
		[]byte(`{"Token":"`+strings.ToUpper(testPairingToken)+`"}`),
		config,
	)
	if err != nil {
		t.Fatalf("decodeConnectCredential() error = %v", err)
	}
	if credential.value != testPairingToken {
		t.Fatalf("normalized token = %q, want %q", credential.value, testPairingToken)
	}
	if _, err := decodeConnectCredential(
		[]byte(`{"Token":"`+testPairingToken+`","MaximumUses":1}`),
		config,
	); err == nil {
		t.Fatal("CONNECT token policy was accepted")
	}
}

func TestLegacyPairingRequiresExplicitLoopbackMode(t *testing.T) {
	config := Config{}
	if _, err := decodeConnectCredential([]byte(`{"Key":"legacy-key"}`), config); err == nil {
		t.Fatal("legacy pairing was accepted without explicit compatibility mode")
	}
	config.AllowLegacyPairing = true
	credential, err := decodeConnectCredential([]byte(`{"Key":"legacy-key"}`), config)
	if err != nil || !credential.legacy {
		t.Fatalf("explicit legacy credential = (%#v, %v)", credential, err)
	}

	_, err = NewServer(Config{
		Address:            "0.0.0.0:39090",
		MaximumPayload:     testMaximumPayload,
		PairTimeout:        time.Minute,
		IdleTimeout:        time.Minute,
		WriteTimeout:       time.Second,
		AllowLegacyPairing: true,
	}, nil)
	if err == nil {
		t.Fatal("legacy pairing was accepted on a public listener")
	}
}
