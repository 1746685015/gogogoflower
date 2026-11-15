package dataplane

import (
	"bytes"
	"errors"
	"testing"
)

func testOffer() Offer {
	offer := Offer{
		Address:         "127.0.0.1:50033",
		Generation:      0x0102030405060708,
		ConversationID:  0x11223344,
		Role:            ClientEndpointRole,
		ExpiresAtUnix:   1893456000,
		MaximumDatagram: MaximumDatagramSize,
	}
	for index := range offer.RouteID {
		offer.RouteID[index] = byte(index)
	}
	for index := range offer.BindingKey {
		offer.BindingKey[index] = byte(0x20 + index)
	}
	return offer
}

func TestOfferRoundTrip(t *testing.T) {
	expected := testOffer()
	payload, err := EncodeOffer(expected)
	if err != nil {
		t.Fatalf("EncodeOffer returned an error: %v", err)
	}
	actual, err := DecodeOffer(payload)
	if err != nil {
		t.Fatalf("DecodeOffer returned an error: %v", err)
	}
	if actual != expected {
		t.Fatalf("decoded offer = %#v, want %#v", actual, expected)
	}
}

func TestOfferGoldenVector(t *testing.T) {
	payload, err := EncodeOffer(testOffer())
	if err != nil {
		t.Fatalf("EncodeOffer returned an error: %v", err)
	}
	expectedPrefix := []byte{
		'R', 'D', 'O', '2', 1, byte(ClientEndpointRole), 0, 15,
		0x04, 0xB0, 0, 0, 0x11, 0x22, 0x33, 0x44,
		1, 2, 3, 4, 5, 6, 7, 8,
		0, 0, 0, 0, 0x70, 0xDB, 0xD8, 0x80,
	}
	if !bytes.Equal(payload[:len(expectedPrefix)], expectedPrefix) {
		t.Fatalf("offer prefix = %x, want %x", payload[:len(expectedPrefix)], expectedPrefix)
	}
	if string(payload[OfferHeaderSize:]) != "127.0.0.1:50033" {
		t.Fatalf("offer address = %q", payload[OfferHeaderSize:])
	}
}

func TestOfferRejectsMalformedPayload(t *testing.T) {
	payload, err := EncodeOffer(testOffer())
	if err != nil {
		t.Fatalf("EncodeOffer returned an error: %v", err)
	}

	cases := [][]byte{
		payload[:OfferHeaderSize-1],
		append([]byte(nil), payload...),
		append([]byte(nil), payload...),
		append([]byte(nil), payload...),
	}
	cases[1][4] = 9
	cases[2][10] = 1
	cases[3][12] = 0
	cases[3][13] = 0
	cases[3][14] = 0
	cases[3][15] = 0

	for index, candidate := range cases {
		if _, err := DecodeOffer(candidate); err == nil {
			t.Fatalf("DecodeOffer case %d accepted malformed payload", index)
		}
	}
}

func TestOfferRejectsInvalidAddress(t *testing.T) {
	offer := testOffer()
	offer.Address = "missing-port"
	if _, err := EncodeOffer(offer); !errors.Is(err, ErrInvalidOfferAddress) {
		t.Fatalf("EncodeOffer error = %v, want ErrInvalidOfferAddress", err)
	}
}

func TestOfferKeyRotationFeature(t *testing.T) {
	offer := testOffer()
	offer.KeyRotation = true
	payload, err := EncodeOffer(offer)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodeOffer(payload)
	if err != nil || !decoded.KeyRotation {
		t.Fatalf("key rotation offer rejected %v", err)
	}
	payload[11] = 2
	if _, err := DecodeOffer(payload); err == nil {
		t.Fatal("unknown offer feature accepted")
	}
}
