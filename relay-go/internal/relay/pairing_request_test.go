package relay

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"strings"
	"testing"
	"time"
)

const testPairingToken = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
const testHelloNonce = "0101010101010101010101010101010101010101010101010101010101010101"

func makeTestDeviceKey(t *testing.T) (*ecdsa.PrivateKey, [devicePublicKeyBlobLength]byte, string) {
	t.Helper()
	privateKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("ecdsa.GenerateKey() error = %v", err)
	}
	var blob [devicePublicKeyBlobLength]byte
	copy(blob[:8], expectedEcdsaPublicKeyHeader)
	privateKey.PublicKey.X.FillBytes(blob[8:40])
	privateKey.PublicKey.Y.FillBytes(blob[40:72])
	return privateKey, blob, deviceCodeFromPublicKeyBlob(blob)
}

func signTestDeviceRegister(
	t *testing.T,
	privateKey *ecdsa.PrivateKey,
	blob [devicePublicKeyBlobLength]byte,
	deviceCode string,
	helloNonce string,
	requestID uint64,
	expires int,
	maxUses int,
) []byte {
	t.Helper()
	digest := sha256.Sum256(deviceRegisterProofMessage(helloNonce, deviceCode, requestID))
	r, s, err := ecdsa.Sign(rand.Reader, privateKey, digest[:])
	if err != nil {
		t.Fatalf("ecdsa.Sign() error = %v", err)
	}
	var rawSignature [deviceSignatureRawLength]byte
	r.FillBytes(rawSignature[:32])
	s.FillBytes(rawSignature[32:])
	payload, err := json.Marshal(pairingRequest{
		DeviceCode:       deviceCode,
		DevicePublicKey:  hex.EncodeToString(blob[:]),
		DeviceSignature:  hex.EncodeToString(rawSignature[:]),
		ExpiresInSeconds: expires,
		MaximumUses:      maxUses,
	})
	if err != nil {
		t.Fatalf("json.Marshal() error = %v", err)
	}
	return payload
}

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
		testHelloNonce,
		1,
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
		if _, err := decodeRegisterCredential([]byte(request), config, now, testHelloNonce, 1); err == nil {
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

func TestDeviceCodeRoutingValidationAndIsolation(t *testing.T) {
	config := Config{
		MinimumPairingTokenLifetime: 30 * time.Second,
		MaximumPairingTokenLifetime: 15 * time.Minute,
		MaximumPairingTokenUses:     8,
	}
	now := time.Unix(2000, 0)
	privateKey, blob, code := makeTestDeviceKey(t)
	validPayload := signTestDeviceRegister(t, privateKey, blob, code, testHelloNonce, 2, 300, 8)
	reg, err := decodeRegisterCredential(validPayload, config, now, testHelloNonce, 2)
	if err != nil {
		t.Fatalf("decodeRegisterCredential(DeviceCode) error = %v", err)
	}
	if reg.value != "device:"+code || reg.maximumUses != 8 || reg.legacy || !reg.hasDevicePublicKey || reg.devicePublicKey != blob {
		t.Fatalf("decoded device-code register credential = %#v", reg)
	}
	// Replaying the same signed payload with a different request ID or HELLO nonce must fail.
	if _, err := decodeRegisterCredential(validPayload, config, now, testHelloNonce, 3); err == nil {
		t.Fatal("device-code ownership proof accepted a different request ID")
	}
	if _, err := decodeRegisterCredential(validPayload, config, now, strings.Repeat("02", 32), 2); err == nil {
		t.Fatal("device-code ownership proof accepted a different HELLO nonce")
	}
	// Signing a different device code than the public key's derived code must fail.
	wrongCode := "311926255"
	if wrongCode == code {
		wrongCode = "311926256"
	}
	mismatchedCodePayload := signTestDeviceRegister(t, privateKey, blob, wrongCode, testHelloNonce, 2, 300, 8)
	if _, err := decodeRegisterCredential(mismatchedCodePayload, config, now, testHelloNonce, 2); err == nil {
		t.Fatal("device-code ownership proof accepted a mismatched device code")
	}

	conn, err := decodeConnectCredential([]byte(`{"DeviceCode":"`+code+`"}`), config)
	if err != nil || conn.value != "device:"+code {
		t.Fatalf("decoded device-code connect credential = (%#v, %v)", conn, err)
	}

	invalidRegister := []string{
		`{"DeviceCode":"` + code + `","ExpiresInSeconds":300,"MaximumUses":8}`,
		`{"DeviceCode":"011926255","ExpiresInSeconds":300,"MaximumUses":8}`,
		`{"DeviceCode":"31192625","ExpiresInSeconds":300,"MaximumUses":8}`,
		`{"DeviceCode":"31192625a","ExpiresInSeconds":300,"MaximumUses":8}`,
		`{"DeviceCode":"` + code + `","Token":"` + testPairingToken + `","ExpiresInSeconds":300,"MaximumUses":8}`,
	}
	for _, payload := range invalidRegister {
		if _, err := decodeRegisterCredential([]byte(payload), config, now, testHelloNonce, 2); err == nil {
			t.Fatalf("invalid device-code register payload accepted: %s", payload)
		}
	}
	invalidConnect := []string{
		`{"DeviceCode":"011926255"}`,
		`{"DeviceCode":"` + code + `","MaximumUses":1}`,
		`{"DeviceCode":"` + code + `","DevicePublicKey":"` + hex.EncodeToString(blob[:]) + `"}`,
		`{"DeviceCode":"` + code + `","Token":"` + testPairingToken + `"}`,
	}
	for _, payload := range invalidConnect {
		if _, err := decodeConnectCredential([]byte(payload), config); err == nil {
			t.Fatalf("invalid device-code connect payload accepted: %s", payload)
		}
	}
}
