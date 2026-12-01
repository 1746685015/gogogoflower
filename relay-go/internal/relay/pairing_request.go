package relay

import (
	"bytes"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"strconv"
	"strings"
	"time"
	"unicode"
)

const (
	pairingTokenByteLength        = 32
	deviceCodeDigitLength         = 9
	deviceCodeKeyPrefix           = "device:"
	devicePublicKeyBlobLength     = 72
	deviceSignatureRawLength      = 64
	deviceNumberStart             = 100000000
	deviceNumberRange             = 900000000
	deviceRegisterProofLabel      = "rds/device-register/v3/"
)

var expectedEcdsaPublicKeyHeader = []byte{'E', 'C', 'S', '1', 0x20, 0x00, 0x00, 0x00}

type KeyRequest struct {
	Key string
}

type pairingRequest struct {
	Key              string
	Token            string
	DeviceCode       string
	DevicePublicKey  string
	DeviceSignature  string
	ExpiresInSeconds int
	MaximumUses      int
}

type pairingCredential struct {
	value              string
	expiresAt          time.Time
	maximumUses        int
	legacy             bool
	hasDevicePublicKey bool
	devicePublicKey    [devicePublicKeyBlobLength]byte
}

func decodeRegisterCredential(
	payload []byte,
	config Config,
	now time.Time,
	registerChallenge string,
	requestID uint64,
) (pairingCredential, error) {
	request, err := decodePairingRequest(payload)
	if err != nil {
		return pairingCredential{}, err
	}
	if request.Key != "" {
		if !config.AllowLegacyPairing {
			return pairingCredential{}, errors.New("legacy pairing keys are disabled")
		}
		if request.Token != "" || request.DeviceCode != "" || request.DevicePublicKey != "" ||
			request.DeviceSignature != "" || request.ExpiresInSeconds != 0 || request.MaximumUses != 0 {
			return pairingCredential{}, errors.New("legacy pairing request contains token fields")
		}
		if err := validateLegacyKey(request.Key); err != nil {
			return pairingCredential{}, err
		}
		return pairingCredential{value: request.Key, legacy: true}, nil
	}
	credentialValue := ""
	var hasDeviceKey bool
	var deviceKeyBlob [devicePublicKeyBlobLength]byte
	if request.DeviceCode != "" {
		if err := validateDeviceCode(request.DeviceCode); err != nil {
			return pairingCredential{}, err
		}
		verifiedBlob, err := verifyDeviceOwnershipProof(
			request.DeviceCode,
			request.DevicePublicKey,
			request.DeviceSignature,
			registerChallenge,
			requestID,
		)
		if err != nil {
			return pairingCredential{}, err
		}
		credentialValue = deviceCodeKeyPrefix + request.DeviceCode
		hasDeviceKey = true
		deviceKeyBlob = verifiedBlob
	} else {
		if request.DevicePublicKey != "" || request.DeviceSignature != "" {
			return pairingCredential{}, errors.New("device ownership fields require DeviceCode")
		}
		if err := validatePairingToken(request.Token); err != nil {
			return pairingCredential{}, err
		}
		credentialValue = strings.ToLower(request.Token)
	}
	if request.ExpiresInSeconds < int(config.MinimumPairingTokenLifetime.Seconds()) ||
		request.ExpiresInSeconds > int(config.MaximumPairingTokenLifetime.Seconds()) {
		return pairingCredential{}, fmt.Errorf(
			"pairing token lifetime must be between %d and %d seconds",
			int(config.MinimumPairingTokenLifetime.Seconds()),
			int(config.MaximumPairingTokenLifetime.Seconds()),
		)
	}
	if request.MaximumUses < 1 || request.MaximumUses > config.MaximumPairingTokenUses {
		return pairingCredential{}, fmt.Errorf(
			"pairing token maximum uses must be between 1 and %d",
			config.MaximumPairingTokenUses,
		)
	}
	return pairingCredential{
		value:              credentialValue,
		expiresAt:          now.Add(time.Duration(request.ExpiresInSeconds) * time.Second),
		maximumUses:        request.MaximumUses,
		hasDevicePublicKey: hasDeviceKey,
		devicePublicKey:    deviceKeyBlob,
	}, nil
}

func decodeConnectCredential(payload []byte, config Config) (pairingCredential, error) {
	request, err := decodePairingRequest(payload)
	if err != nil {
		return pairingCredential{}, err
	}
	if request.ExpiresInSeconds != 0 || request.MaximumUses != 0 ||
		request.DevicePublicKey != "" || request.DeviceSignature != "" {
		return pairingCredential{}, errors.New("CONNECT must not define token policy or registration proof")
	}
	if request.Key != "" {
		if !config.AllowLegacyPairing {
			return pairingCredential{}, errors.New("legacy pairing keys are disabled")
		}
		if request.Token != "" || request.DeviceCode != "" {
			return pairingCredential{}, errors.New("pairing request must contain one credential")
		}
		if err := validateLegacyKey(request.Key); err != nil {
			return pairingCredential{}, err
		}
		return pairingCredential{value: request.Key, legacy: true}, nil
	}
	if request.DeviceCode != "" {
		if err := validateDeviceCode(request.DeviceCode); err != nil {
			return pairingCredential{}, err
		}
		return pairingCredential{value: deviceCodeKeyPrefix + request.DeviceCode}, nil
	}
	if err := validatePairingToken(request.Token); err != nil {
		return pairingCredential{}, err
	}
	return pairingCredential{value: strings.ToLower(request.Token)}, nil
}

func decodePairingRequest(payload []byte) (pairingRequest, error) {
	decoder := json.NewDecoder(bytes.NewReader(payload))
	decoder.DisallowUnknownFields()
	var request pairingRequest
	if err := decoder.Decode(&request); err != nil {
		return pairingRequest{}, errors.New("pairing request must be valid JSON")
	}
	if err := decoder.Decode(&struct{}{}); !errors.Is(err, io.EOF) {
		return pairingRequest{}, errors.New("pairing request must contain one JSON object")
	}
	credentialCount := 0
	if request.Key != "" {
		credentialCount++
	}
	if request.Token != "" {
		credentialCount++
	}
	if request.DeviceCode != "" {
		credentialCount++
	}
	if credentialCount != 1 {
		return pairingRequest{}, errors.New("pairing request must contain exactly one credential")
	}
	return request, nil
}

func validateDeviceCode(code string) error {
	if len(code) != deviceCodeDigitLength || code[0] < '1' || code[0] > '9' {
		return fmt.Errorf("device code must contain %d digits and must not start with 0", deviceCodeDigitLength)
	}
	for index := 0; index < len(code); index++ {
		if code[index] < '0' || code[index] > '9' {
			return errors.New("device code must contain ASCII digits only")
		}
	}
	return nil
}

func deviceCodeFromPublicKeyBlob(blob [devicePublicKeyBlobLength]byte) string {
	digest := sha256.Sum256(blob[:])
	number := new(big.Int).SetBytes(digest[:])
	remainder := new(big.Int).Mod(number, big.NewInt(deviceNumberRange))
	return fmt.Sprintf("%09d", deviceNumberStart+remainder.Uint64())
}

func deviceRegisterProofMessage(registerChallenge string, deviceCode string, requestID uint64) []byte {
	return []byte(deviceRegisterProofLabel + registerChallenge + "/" + deviceCode + "/" + strconv.FormatUint(requestID, 10))
}

func verifyDeviceOwnershipProof(
	deviceCode string,
	publicKeyHex string,
	signatureHex string,
	registerChallenge string,
	requestID uint64,
) ([devicePublicKeyBlobLength]byte, error) {
	var blob [devicePublicKeyBlobLength]byte
	if len(registerChallenge) != 64 || requestID == 0 {
		return blob, errors.New("device ownership proof requires an active server challenge and request ID")
	}
	if _, err := hex.DecodeString(registerChallenge); err != nil {
		return blob, errors.New("server registration challenge is invalid")
	}
	if len(publicKeyHex) != devicePublicKeyBlobLength*2 {
		return blob, errors.New("device public key must be 144 hexadecimal characters")
	}
	decodedKey, err := hex.DecodeString(publicKeyHex)
	if err != nil || len(decodedKey) != devicePublicKeyBlobLength ||
		!bytes.Equal(decodedKey[:len(expectedEcdsaPublicKeyHeader)], expectedEcdsaPublicKeyHeader) {
		return blob, errors.New("device public key must be a valid P-256 ECDSA key blob")
	}
	copy(blob[:], decodedKey)
	if deviceCodeFromPublicKeyBlob(blob) != deviceCode {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device code does not match device public key")
	}

	uncompressed := make([]byte, 65)
	uncompressed[0] = 0x04
	copy(uncompressed[1:], blob[8:])
	if _, err := ecdh.P256().NewPublicKey(uncompressed); err != nil {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device public key is not a valid P-256 curve point")
	}

	if len(signatureHex) != deviceSignatureRawLength*2 {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device signature must be 128 hexadecimal characters")
	}
	decodedSignature, err := hex.DecodeString(signatureHex)
	if err != nil || len(decodedSignature) != deviceSignatureRawLength {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device signature must be hexadecimal")
	}
	r := new(big.Int).SetBytes(decodedSignature[:32])
	s := new(big.Int).SetBytes(decodedSignature[32:])
	if r.Sign() <= 0 || s.Sign() <= 0 {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device signature components must be positive")
	}
	publicKey := &ecdsa.PublicKey{
		Curve: elliptic.P256(),
		X:     new(big.Int).SetBytes(blob[8:40]),
		Y:     new(big.Int).SetBytes(blob[40:72]),
	}
	digest := sha256.Sum256(deviceRegisterProofMessage(registerChallenge, deviceCode, requestID))
	if !ecdsa.Verify(publicKey, digest[:], r, s) {
		return [devicePublicKeyBlobLength]byte{}, errors.New("device ownership signature verification failed")
	}
	return blob, nil
}

func validatePairingToken(token string) error {
	if len(token) != pairingTokenByteLength*2 {
		return fmt.Errorf("pairing token must contain %d hexadecimal characters", pairingTokenByteLength*2)
	}
	decoded, err := hex.DecodeString(token)
	if err != nil || len(decoded) != pairingTokenByteLength {
		return errors.New("pairing token must be hexadecimal")
	}
	return nil
}

func validateLegacyKey(key string) error {
	characters := []rune(key)
	if len(characters) < minimumKeyLength || len(characters) > maximumKeyLength {
		return fmt.Errorf("key length must be between %d and %d characters", minimumKeyLength, maximumKeyLength)
	}
	for _, character := range characters {
		if !unicode.IsLetter(character) && !unicode.IsNumber(character) && character != '-' && character != '_' {
			return errors.New("key contains an unsupported character")
		}
	}
	return nil
}
