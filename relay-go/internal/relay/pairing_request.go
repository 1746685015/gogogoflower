package relay

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strings"
	"time"
	"unicode"
)

const pairingTokenByteLength = 32

type KeyRequest struct {
	Key string
}

type pairingRequest struct {
	Key              string
	Token            string
	ExpiresInSeconds int
	MaximumUses      int
}

type pairingCredential struct {
	value       string
	expiresAt   time.Time
	maximumUses int
	legacy      bool
}

func decodeRegisterCredential(payload []byte, config Config, now time.Time) (pairingCredential, error) {
	request, err := decodePairingRequest(payload)
	if err != nil {
		return pairingCredential{}, err
	}
	if request.Key != "" {
		if !config.AllowLegacyPairing {
			return pairingCredential{}, errors.New("legacy pairing keys are disabled")
		}
		if request.Token != "" || request.ExpiresInSeconds != 0 || request.MaximumUses != 0 {
			return pairingCredential{}, errors.New("legacy pairing request contains token fields")
		}
		if err := validateLegacyKey(request.Key); err != nil {
			return pairingCredential{}, err
		}
		return pairingCredential{value: request.Key, legacy: true}, nil
	}
	if err := validatePairingToken(request.Token); err != nil {
		return pairingCredential{}, err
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
		value:       strings.ToLower(request.Token),
		expiresAt:   now.Add(time.Duration(request.ExpiresInSeconds) * time.Second),
		maximumUses: request.MaximumUses,
	}, nil
}

func decodeConnectCredential(payload []byte, config Config) (pairingCredential, error) {
	request, err := decodePairingRequest(payload)
	if err != nil {
		return pairingCredential{}, err
	}
	if request.ExpiresInSeconds != 0 || request.MaximumUses != 0 {
		return pairingCredential{}, errors.New("CONNECT must not define token policy")
	}
	if request.Key != "" {
		if !config.AllowLegacyPairing {
			return pairingCredential{}, errors.New("legacy pairing keys are disabled")
		}
		if request.Token != "" {
			return pairingCredential{}, errors.New("pairing request must contain one credential")
		}
		if err := validateLegacyKey(request.Key); err != nil {
			return pairingCredential{}, err
		}
		return pairingCredential{value: request.Key, legacy: true}, nil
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
	if (request.Key == "") == (request.Token == "") {
		return pairingRequest{}, errors.New("pairing request must contain exactly one credential")
	}
	return request, nil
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
