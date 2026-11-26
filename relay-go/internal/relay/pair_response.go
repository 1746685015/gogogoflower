package relay

import "github.com/1746685015/gogogoflower/relay-go/internal/protocol"

const (
	rdpBackendDirect   byte = 1
	rdpBackendLoopback byte = 2
	rdpBackendFiles    byte = 3
)

func pairResponse(requestID uint64, sessionID [16]byte, backend byte) protocol.Message {
	message := protocol.Message{Type: protocol.TypePairOK, RequestID: requestID, SessionID: sessionID}
	if backend != 0 {
		message.Payload = []byte{backend}
	}
	return message
}
