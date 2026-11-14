package protocol

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

const (
	HeaderSize        = 36
	Version    uint16 = 1
)

var (
	ErrInvalidMagic    = errors.New("invalid protocol magic")
	ErrInvalidVersion  = errors.New("unsupported protocol version")
	ErrPayloadTooLarge = errors.New("protocol payload exceeds the configured limit")
	ErrUnknownType     = errors.New("unknown message type")
)

var magic = [4]byte{'R', 'D', 'S', '1'}

type MessageType uint16

const (
	TypeRegister MessageType = iota + 1
	TypeRegisterOK
	TypeConnect
	TypePairOK
	TypePairFailed
	TypePing
	TypePong
	TypeTunnelData
	TypeClose
	TypeError
	TypeInvitation
	TypeControlRequest
	TypeControlGranted
	TypeControlDenied
	TypeControlRelease
	TypeControlRevoked
	TypeCommandOffer
	TypeCommandAccept
	TypeCommandReject
	TypeCommandCancel
	TypeCommandOutput
	TypeCommandResult
	TypeFileOffer
	TypeFileAccept
	TypeFileChunk
	TypeFileAck
	TypeFileFinish
	TypeFileVerify
	TypeFileCancel
	TypeTaskError
	TypeDiagnosticRequest
	TypeDiagnosticResult
	TypeTerminalOpen
	TypeTerminalAccept
	TypeTerminalReject
	TypeTerminalInput
	TypeTerminalOutput
	TypeTerminalClose
	TypeTerminalResult
	TypeFileListRequest
	TypeFileListResult
	TypeFilePullRequest
	TypeDataOffer
	TypeKeyCommit
	TypeKeyReveal
	TypeKeyConfirmation
	TypeKeyReject
	TypeHello
	TypeHelloOK
	TypeTransportReady
	TypeViewerReady
	TypeStreaming
	TypeTransportRestart
	TypeSessionReset
	TypeDataLease
)

type Message struct {
	Type      MessageType
	RequestID uint64
	SessionID [16]byte
	Payload   []byte
}

func (messageType MessageType) valid() bool {
	return messageType >= TypeRegister && messageType <= TypeDataLease
}

func Read(reader io.Reader, maximumPayload uint32) (Message, error) {
	var header [HeaderSize]byte
	if _, err := io.ReadFull(reader, header[:]); err != nil {
		return Message{}, fmt.Errorf("read protocol header: %w", err)
	}

	if [4]byte(header[0:4]) != magic {
		return Message{}, ErrInvalidMagic
	}
	if binary.BigEndian.Uint16(header[4:6]) != Version {
		return Message{}, ErrInvalidVersion
	}

	messageType := MessageType(binary.BigEndian.Uint16(header[6:8]))
	if !messageType.valid() {
		return Message{}, ErrUnknownType
	}

	payloadLength := binary.BigEndian.Uint32(header[8:12])
	if payloadLength > maximumPayload {
		return Message{}, ErrPayloadTooLarge
	}

	message := Message{
		Type:      messageType,
		RequestID: binary.BigEndian.Uint64(header[12:20]),
	}
	copy(message.SessionID[:], header[20:36])

	if payloadLength == 0 {
		return message, nil
	}

	message.Payload = make([]byte, payloadLength)
	if _, err := io.ReadFull(reader, message.Payload); err != nil {
		return Message{}, fmt.Errorf("read protocol payload: %w", err)
	}

	return message, nil
}

func Write(writer io.Writer, message Message, maximumPayload uint32) error {
	if !message.Type.valid() {
		return ErrUnknownType
	}
	if uint64(len(message.Payload)) > uint64(maximumPayload) {
		return ErrPayloadTooLarge
	}

	var header [HeaderSize]byte
	copy(header[0:4], magic[:])
	binary.BigEndian.PutUint16(header[4:6], Version)
	binary.BigEndian.PutUint16(header[6:8], uint16(message.Type))
	binary.BigEndian.PutUint32(header[8:12], uint32(len(message.Payload)))
	binary.BigEndian.PutUint64(header[12:20], message.RequestID)
	copy(header[20:36], message.SessionID[:])

	if err := writeFull(writer, header[:]); err != nil {
		return fmt.Errorf("write protocol header: %w", err)
	}
	if len(message.Payload) == 0 {
		return nil
	}
	if err := writeFull(writer, message.Payload); err != nil {
		return fmt.Errorf("write protocol payload: %w", err)
	}

	return nil
}

func writeFull(writer io.Writer, data []byte) error {
	for len(data) > 0 {
		written, err := writer.Write(data)
		if err != nil {
			return err
		}
		if written == 0 {
			return io.ErrShortWrite
		}
		data = data[written:]
	}
	return nil
}
