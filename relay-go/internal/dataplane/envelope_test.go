package dataplane

import (
	"bytes"
	"errors"
	"testing"
)

func TestEnvelopeRoundTrip(t *testing.T) {
	envelope := Envelope{
		Type:       TypeData,
		Flags:      7,
		RouteID:    [16]byte{1, 2, 3, 4},
		Generation: 9,
		Sequence:   11,
		Payload:    []byte("opaque-kcp-datagram"),
	}
	packet, err := Encode(envelope)
	if err != nil {
		t.Fatalf("Encode returned an error: %v", err)
	}
	decoded, err := Decode(packet)
	if err != nil {
		t.Fatalf("Decode returned an error: %v", err)
	}
	if decoded.Type != envelope.Type || decoded.Flags != envelope.Flags || decoded.RouteID != envelope.RouteID ||
		decoded.Generation != envelope.Generation || decoded.Sequence != envelope.Sequence ||
		!bytes.Equal(decoded.Payload, envelope.Payload) {
		t.Fatalf("decoded envelope mismatch: %#v", decoded)
	}
}

func TestEnvelopeGoldenVector(t *testing.T) {
	expected := []byte{
		'R', 'D', 'U', '2',
		1, 3, 0x01, 0x02, 0x00, 0x2c, 0x00, 0x02,
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
		1, 2, 3, 4, 5, 6, 7, 8,
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
		0xde, 0xad,
	}
	packet, err := Encode(Envelope{
		Type:       TypeData,
		Flags:      0x0102,
		RouteID:    [16]byte{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
		Generation: 0x0102030405060708,
		Sequence:   0x1112131415161718,
		Payload:    []byte{0xde, 0xad},
	})
	if err != nil {
		t.Fatalf("Encode returned an error: %v", err)
	}
	if !bytes.Equal(packet, expected) {
		t.Fatalf("golden vector = %x, want %x", packet, expected)
	}
}

func TestEnvelopeRejectsMalformedPackets(t *testing.T) {
	valid, err := Encode(Envelope{
		Type:       TypeData,
		RouteID:    [16]byte{1},
		Generation: 1,
		Sequence:   1,
		Payload:    []byte{1},
	})
	if err != nil {
		t.Fatalf("Encode returned an error: %v", err)
	}

	tests := []struct {
		name   string
		packet []byte
		target error
	}{
		{name: "short", packet: valid[:HeaderSize-1], target: ErrInvalidLength},
		{name: "oversized", packet: make([]byte, MaximumDatagramSize+1), target: ErrDatagramTooLarge},
		{name: "magic", packet: mutatePacket(valid, 0, 'X'), target: ErrInvalidMagic},
		{name: "version", packet: mutatePacket(valid, 4, Version+1), target: ErrInvalidVersion},
		{name: "type", packet: mutatePacket(valid, 5, 99), target: ErrUnknownType},
		{name: "header length", packet: mutatePacket(valid, 9, HeaderSize-1), target: ErrInvalidLength},
		{name: "payload length", packet: mutatePacket(valid, 11, 2), target: ErrInvalidLength},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			if _, err := Decode(test.packet); !errors.Is(err, test.target) {
				t.Fatalf("Decode error = %v, want %v", err, test.target)
			}
		})
	}
}

func TestEnvelopeRejectsOversizedPayload(t *testing.T) {
	_, err := Encode(Envelope{Type: TypeData, Payload: make([]byte, MaximumPayloadSize+1)})
	if !errors.Is(err, ErrDatagramTooLarge) {
		t.Fatalf("Encode error = %v, want %v", err, ErrDatagramTooLarge)
	}
}

func FuzzEnvelopeDecode(f *testing.F) {
	packet, err := Encode(Envelope{
		Type:       TypeData,
		RouteID:    [16]byte{1},
		Generation: 1,
		Sequence:   1,
		Payload:    []byte("seed"),
	})
	if err != nil {
		f.Fatalf("Encode returned an error: %v", err)
	}
	f.Add(packet)
	f.Add([]byte("short"))
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = Decode(data)
	})
}

func mutatePacket(source []byte, index int, value byte) []byte {
	result := append([]byte(nil), source...)
	result[index] = value
	return result
}
