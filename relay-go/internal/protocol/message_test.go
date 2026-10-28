package protocol

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"testing"
)

func TestRoundTrip(t *testing.T) {
	t.Parallel()

	input := Message{
		Type:      TypeTunnelData,
		RequestID: 42,
		SessionID: [16]byte{1, 2, 3, 4},
		Payload:   []byte("desktop bytes"),
	}

	var stream bytes.Buffer
	if err := Write(&stream, input, 1024); err != nil {
		t.Fatalf("Write() error = %v", err)
	}

	output, err := Read(&stream, 1024)
	if err != nil {
		t.Fatalf("Read() error = %v", err)
	}
	if output.Type != input.Type || output.RequestID != input.RequestID || output.SessionID != input.SessionID {
		t.Fatalf("round trip header = %#v, want %#v", output, input)
	}
	if !bytes.Equal(output.Payload, input.Payload) {
		t.Fatalf("round trip payload = %q, want %q", output.Payload, input.Payload)
	}
}

func TestReadRejectsInvalidHeader(t *testing.T) {
	t.Parallel()

	tests := []struct {
		name     string
		mutate   func([]byte)
		expected error
	}{
		{
			name: "magic",
			mutate: func(header []byte) {
				header[0] = 'X'
			},
			expected: ErrInvalidMagic,
		},
		{
			name: "version",
			mutate: func(header []byte) {
				binary.BigEndian.PutUint16(header[4:6], Version+1)
			},
			expected: ErrInvalidVersion,
		},
		{
			name: "message type",
			mutate: func(header []byte) {
				binary.BigEndian.PutUint16(header[6:8], 65535)
			},
			expected: ErrUnknownType,
		},
		{
			name: "payload length",
			mutate: func(header []byte) {
				binary.BigEndian.PutUint32(header[8:12], 1025)
			},
			expected: ErrPayloadTooLarge,
		},
	}

	for _, test := range tests {
		test := test
		t.Run(test.name, func(t *testing.T) {
			t.Parallel()

			var stream bytes.Buffer
			if err := Write(&stream, Message{Type: TypePing}, 1024); err != nil {
				t.Fatalf("Write() error = %v", err)
			}
			data := stream.Bytes()
			test.mutate(data[:HeaderSize])

			_, err := Read(bytes.NewReader(data), 1024)
			if !errors.Is(err, test.expected) {
				t.Fatalf("Read() error = %v, want %v", err, test.expected)
			}
		})
	}
}

func TestReadRejectsTruncatedPayload(t *testing.T) {
	t.Parallel()

	var stream bytes.Buffer
	if err := Write(&stream, Message{Type: TypeTunnelData, Payload: []byte("payload")}, 1024); err != nil {
		t.Fatalf("Write() error = %v", err)
	}

	data := stream.Bytes()
	_, err := Read(bytes.NewReader(data[:len(data)-1]), 1024)
	if !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("Read() error = %v, want io.ErrUnexpectedEOF", err)
	}
}

func TestWriteRejectsLargePayload(t *testing.T) {
	t.Parallel()

	err := Write(io.Discard, Message{
		Type:    TypeTunnelData,
		Payload: make([]byte, 9),
	}, 8)
	if !errors.Is(err, ErrPayloadTooLarge) {
		t.Fatalf("Write() error = %v, want ErrPayloadTooLarge", err)
	}
}

func FuzzRead(f *testing.F) {
	var seed bytes.Buffer
	if err := Write(&seed, Message{
		Type:      TypeTunnelData,
		RequestID: 7,
		SessionID: [16]byte{1, 2, 3},
		Payload:   []byte("seed"),
	}, 1024); err != nil {
		f.Fatalf("Write() error = %v", err)
	}
	f.Add(seed.Bytes())
	f.Add([]byte("not a frame"))

	f.Fuzz(func(t *testing.T, data []byte) {
		if len(data) > 4096 {
			t.Skip()
		}
		_, _ = Read(bytes.NewReader(data), 1024)
	})
}
