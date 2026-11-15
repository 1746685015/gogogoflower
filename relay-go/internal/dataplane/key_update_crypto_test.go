package dataplane

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"testing"
)

// This test is an independent Go HKDF/AES-GCM implementation of the CNG rotation vector.
func TestTrafficKeyUpdateInteropVector(t *testing.T) {
	key := make([]byte, 32)
	var route [16]byte
	for index := range key {
		key[index] = byte(index)
	}
	for index := range route {
		route[index] = byte(index)
	}
	salt := []byte{0xA0, 0xA1, 0xA2, 0xA3}
	info := append([]byte("gogogoflower-kcp-traffic-update-v1"), route[:]...)
	info = binary.BigEndian.AppendUint64(info, 0x0102030405060708)
	info = binary.BigEndian.AppendUint16(info, 0x1235)
	extract := hmac.New(sha256.New, salt)
	_, _ = extract.Write(key)
	prk := extract.Sum(nil)
	var derived, previous []byte
	for counter := byte(1); len(derived) < 36; counter++ {
		expand := hmac.New(sha256.New, prk)
		_, _ = expand.Write(previous)
		_, _ = expand.Write(info)
		_, _ = expand.Write([]byte{counter})
		previous = expand.Sum(nil)
		derived = append(derived, previous...)
	}
	if hex.EncodeToString(derived[:36]) != "6461051c47b7a9003a322723cecdc72bcaf41b31d9223ec2166c3bd36fac9a61df44f6db" {
		t.Fatal("updated key material does not match the Python vector")
	}
	block, err := aes.NewCipher(derived[:32])
	if err != nil {
		t.Fatal(err)
	}
	gcm, err := cipher.NewGCM(block)
	if err != nil {
		t.Fatal(err)
	}
	envelope := Envelope{Type: TypeData, Flags: 0x1235, RouteID: route, Generation: 0x0102030405060708,
		Sequence: 0x1112131415161718, Payload: make([]byte, 21)}
	packet, _ := Encode(envelope)
	nonce := binary.BigEndian.AppendUint64(append([]byte(nil), derived[32:36]...), envelope.Sequence)
	sealed := gcm.Seal(nil, nonce, []byte{0xDE, 0xAD, 0xBE, 0xEF, 1}, packet[:HeaderSize])
	if hex.EncodeToString(sealed) != "fed084afe6ae37871a45dbbce0a958c9418a695b28" {
		t.Fatalf("updated ciphertext = %x", sealed)
	}
}
