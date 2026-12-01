package relay

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"strings"
)

const (
	applicationProtocolVersion uint16 = 2
	relayBuildVersion                 = "0.1.0"

	capabilityKCPData          uint64 = 1 << 0
	capabilityTLSTCPFallback   uint64 = 1 << 1
	capabilityDirectStream     uint64 = 1 << 2
	capabilityE2EAEAD          uint64 = 1 << 3
	capabilityDeviceIdentityV2 uint64 = 1 << 4
	capabilityMultiViewer      uint64 = 1 << 5
	capabilityTaskChannels     uint64 = 1 << 6
	capabilityTransportReady   uint64 = 1 << 7
	capabilityStreamStartup    uint64 = 1 << 8
	capabilityTransportRestart uint64 = 1 << 9
	capabilityDataLease        uint64 = 1 << 10
	capabilityLoopbackBridge   uint64 = 1 << 11
	capabilityKeyRotation      uint64 = 1 << 12
	capabilityBackendAgreement uint64 = 1 << 13
	capabilityBackendDirect    uint64 = 1 << 14
	capabilityBackendLoopback  uint64 = 1 << 15
	capabilityBackendFiles     uint64 = 1 << 16
	capabilityDeviceCodeRoute  uint64 = 1 << 17
	capabilityServerTime       uint64 = 1 << 18
	desktopModeCapabilities           = capabilityBackendDirect | capabilityBackendLoopback
	backendModeCapabilities           = desktopModeCapabilities | capabilityBackendFiles

	requiredEndpointCapabilities = capabilityDirectStream |
		capabilityE2EAEAD | capabilityDeviceIdentityV2 | capabilityTransportReady | capabilityStreamStartup
	relayCapabilities = capabilityKCPData | capabilityTLSTCPFallback |
		capabilityDirectStream | capabilityE2EAEAD | capabilityDeviceIdentityV2 |
		capabilityMultiViewer | capabilityTaskChannels | capabilityTransportReady | capabilityStreamStartup |
		capabilityTransportRestart | capabilityDataLease | capabilityLoopbackBridge | capabilityKeyRotation |
		capabilityBackendAgreement | backendModeCapabilities | capabilityDeviceCodeRoute | capabilityServerTime
)

type helloRequest struct {
	ProtocolVersion uint16
	BuildVersion    string
	Role            string
	Capabilities    uint64
	Nonce           string
	MaximumPayload  uint32
}

type helloResponse struct {
	ProtocolVersion   uint16
	BuildVersion      string
	Capabilities      uint64
	Nonce             string
	MaximumPayload    uint32
	RegisterChallenge string `json:",omitempty"`
	ServerTimeUnix    int64  `json:",omitempty"`
}

type registerOkResponse struct {
	NextChallenge string
}

func decodeHelloRequest(payload []byte, serverMaximumPayload uint32) (helloRequest, error) {
	if err := rejectDuplicateHelloFields(payload); err != nil {
		return helloRequest{}, err
	}
	decoder := json.NewDecoder(bytes.NewReader(payload))
	decoder.DisallowUnknownFields()
	var request helloRequest
	if err := decoder.Decode(&request); err != nil {
		return helloRequest{}, errors.New("HELLO must be valid JSON")
	}
	if err := decoder.Decode(&struct{}{}); !errors.Is(err, io.EOF) {
		return helloRequest{}, errors.New("HELLO must contain one JSON object")
	}
	if request.ProtocolVersion != applicationProtocolVersion {
		return helloRequest{}, errors.New("unsupported application protocol version")
	}
	if !isValidBuildVersion(request.BuildVersion) {
		return helloRequest{}, errors.New("invalid build version")
	}
	request.Role = strings.ToLower(request.Role)
	if request.Role != "server" && request.Role != "client" {
		return helloRequest{}, errors.New("role must be server or client")
	}
	if request.Capabilities&requiredEndpointCapabilities != requiredEndpointCapabilities {
		return helloRequest{}, errors.New("required endpoint capability is missing")
	}
	if (request.Capabilities&capabilityBackendAgreement != 0) != (request.Capabilities&backendModeCapabilities != 0) {
		return helloRequest{}, errors.New("backend agreement requires at least one allowed session mode")
	}
	if request.Capabilities&capabilityBackendFiles != 0 && request.Capabilities&capabilityTaskChannels == 0 {
		return helloRequest{}, errors.New("remote file sessions require task channels")
	}
	if len(request.Nonce) != 64 {
		return helloRequest{}, errors.New("HELLO nonce must contain 64 hexadecimal characters")
	}
	if decoded, err := hex.DecodeString(request.Nonce); err != nil || len(decoded) != 32 {
		return helloRequest{}, errors.New("HELLO nonce must be hexadecimal")
	}
	request.Nonce = strings.ToLower(request.Nonce)
	if request.MaximumPayload == 0 || serverMaximumPayload == 0 {
		return helloRequest{}, errors.New("maximum payload must be greater than zero")
	}
	return request, nil
}

func requestsFilesOnly(capabilities uint64) bool {
	return capabilities&backendModeCapabilities == capabilityBackendFiles
}

func rejectDuplicateHelloFields(payload []byte) error {
	decoder := json.NewDecoder(bytes.NewReader(payload))
	token, err := decoder.Token()
	if err != nil || token != json.Delim('{') {
		return errors.New("HELLO must be a JSON object")
	}
	seen := make(map[string]struct{})
	for decoder.More() {
		keyToken, err := decoder.Token()
		if err != nil {
			return errors.New("HELLO contains an invalid field name")
		}
		key, ok := keyToken.(string)
		if !ok {
			return errors.New("HELLO contains an invalid field name")
		}
		if _, exists := seen[key]; exists {
			return errors.New("HELLO contains a duplicate field")
		}
		seen[key] = struct{}{}
		var value json.RawMessage
		if err := decoder.Decode(&value); err != nil {
			return errors.New("HELLO contains an invalid field value")
		}
	}
	if _, err := decoder.Token(); err != nil {
		return errors.New("HELLO must be a complete JSON object")
	}
	return nil
}

func isValidBuildVersion(version string) bool {
	if len(version) < 1 || len(version) > 32 {
		return false
	}
	for _, character := range version {
		if (character < 'a' || character > 'z') &&
			(character < 'A' || character > 'Z') &&
			(character < '0' || character > '9') &&
			character != '.' && character != '-' && character != '_' {
			return false
		}
	}
	return true
}
