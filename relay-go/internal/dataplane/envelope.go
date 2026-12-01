package dataplane

import (
	"encoding/binary"
	"errors"
)

const (
	HeaderSize                = 44
	Version             uint8 = 1
	MaximumDatagramSize       = 1200
	MaximumPayloadSize        = MaximumDatagramSize - HeaderSize
)

var (
	ErrDatagramTooLarge = errors.New("UDP datagram exceeds the configured limit")
	ErrInvalidLength    = errors.New("invalid UDP envelope length")
	ErrInvalidMagic     = errors.New("invalid UDP envelope magic")
	ErrInvalidVersion   = errors.New("unsupported UDP envelope version")
	ErrUnknownType      = errors.New("unknown UDP envelope type")
	magic               = [4]byte{'R', 'D', 'U', '2'}
)

type PacketType uint8

const (
	TypeDataHello PacketType = iota + 1
	TypeDataReady
	TypeData
	TypeRebindChallenge
	TypeRebindProof
	TypeKeyUpdate
	TypeKeyUpdateAck
)

type Envelope struct {
	Type       PacketType
	Flags      uint16
	RouteID    [16]byte
	Generation uint64
	Sequence   uint64
	Payload    []byte
}

func (packetType PacketType) valid() bool {
	return packetType >= TypeDataHello && packetType <= TypeKeyUpdateAck
}

func Encode(envelope Envelope) ([]byte, error) {
	if !envelope.Type.valid() {
		return nil, ErrUnknownType
	}
	if len(envelope.Payload) > MaximumPayloadSize {
		return nil, ErrDatagramTooLarge
	}

	packet := make([]byte, HeaderSize+len(envelope.Payload))
	encodeHeader(packet[:HeaderSize], envelope, uint16(len(envelope.Payload)))
	copy(packet[HeaderSize:], envelope.Payload)
	return packet, nil
}

func Decode(packet []byte) (Envelope, error) {
	envelope, err := DecodeHeader(packet)
	if err != nil {
		return Envelope{}, err
	}
	if len(envelope.Payload) > 0 {
		copied := make([]byte, len(envelope.Payload))
		copy(copied, envelope.Payload)
		envelope.Payload = copied
	}
	return envelope, nil
}

// DecodeHeader validates a datagram header and returns an Envelope whose Payload
// aliases packet[HeaderSize:] without allocating. Callers must not retain Payload
// after reusing the backing buffer.
func DecodeHeader(packet []byte) (Envelope, error) {
	if len(packet) > MaximumDatagramSize {
		return Envelope{}, ErrDatagramTooLarge
	}
	if len(packet) < HeaderSize {
		return Envelope{}, ErrInvalidLength
	}
	if [4]byte(packet[0:4]) != magic {
		return Envelope{}, ErrInvalidMagic
	}
	if packet[4] != Version {
		return Envelope{}, ErrInvalidVersion
	}

	packetType := PacketType(packet[5])
	if !packetType.valid() {
		return Envelope{}, ErrUnknownType
	}
	if binary.BigEndian.Uint16(packet[8:10]) != HeaderSize {
		return Envelope{}, ErrInvalidLength
	}

	payloadLength := int(binary.BigEndian.Uint16(packet[10:12]))
	if payloadLength != len(packet)-HeaderSize {
		return Envelope{}, ErrInvalidLength
	}

	envelope := Envelope{
		Type:       packetType,
		Flags:      binary.BigEndian.Uint16(packet[6:8]),
		Generation: binary.BigEndian.Uint64(packet[28:36]),
		Sequence:   binary.BigEndian.Uint64(packet[36:44]),
	}
	copy(envelope.RouteID[:], packet[12:28])
	if payloadLength > 0 {
		envelope.Payload = packet[HeaderSize:]
	}
	return envelope, nil
}

func encodeHeader(header []byte, envelope Envelope, payloadLength uint16) {
	copy(header[0:4], magic[:])
	header[4] = Version
	header[5] = byte(envelope.Type)
	binary.BigEndian.PutUint16(header[6:8], envelope.Flags)
	binary.BigEndian.PutUint16(header[8:10], HeaderSize)
	binary.BigEndian.PutUint16(header[10:12], payloadLength)
	copy(header[12:28], envelope.RouteID[:])
	binary.BigEndian.PutUint64(header[28:36], envelope.Generation)
	binary.BigEndian.PutUint64(header[36:44], envelope.Sequence)
}
