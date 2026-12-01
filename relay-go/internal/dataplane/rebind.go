package dataplane

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"errors"
	"net"
	"time"
)

var ErrRebindRateLimited = errors.New("rebind rate limited")

const rebindWindow = 5 * time.Second

type rebindChallenge struct {
	address  *net.UDPAddr
	nonce    [helloNonceSize]byte
	sequence uint64
	expires  time.Time
	next     time.Time
}

// BeginRebind challenges the new return path without changing the active binding.
// A captured HELLO alone cannot move a route to another address.
func (registry *Registry) BeginRebind(hello Envelope, address *net.UDPAddr) ([]byte, error) {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()
	current := registry.routes[hello.RouteID]
	now := registry.now()
	if current == nil || !now.Before(current.expiresAt) || hello.Generation != current.generation ||
		hello.Type != TypeDataHello || address == nil {
		return nil, ErrInvalidHello
	}
	role, err := verifyHello(hello, current)
	if err != nil {
		return nil, err
	}
	binding := &current.server
	if role == ClientEndpointRole {
		binding = &current.client
	}
	if binding.address == nil || sameUDPAddress(binding.address, address) || now.Before(binding.rebind.next) {
		return nil, ErrAddressMismatch
	}
	challenge := rebindChallenge{address: cloneUDPAddress(address), sequence: hello.Sequence,
		expires: now.Add(rebindWindow), next: now.Add(time.Second)}
	if _, err := rand.Read(challenge.nonce[:]); err != nil {
		return nil, err
	}
	packet, err := buildRebindPacket(BindingCredential{RouteID: hello.RouteID, Generation: hello.Generation,
		Role: role, BindingKey: binding.key}, TypeRebindChallenge, challenge.nonce, challenge.sequence)
	if err == nil {
		binding.rebind = challenge
	}
	return packet, err
}

func buildRebindPacket(credential BindingCredential, kind PacketType, nonce [helloNonceSize]byte,
	sequence uint64) ([]byte, error) {
	envelope := Envelope{Type: kind, RouteID: credential.RouteID, Generation: credential.Generation,
		Sequence: sequence, Payload: make([]byte, helloPayloadSize)}
	envelope.Payload[0] = byte(credential.Role)
	copy(envelope.Payload[1:], nonce[:])
	header := make([]byte, HeaderSize)
	encodeHeader(header, envelope, helloPayloadSize)
	mac := hmac.New(sha256.New, credential.BindingKey[:])
	_, _ = mac.Write(header)
	_, _ = mac.Write(envelope.Payload[:1+helloNonceSize])
	copy(envelope.Payload[1+helloNonceSize:], mac.Sum(nil))
	return Encode(envelope)
}

// CompleteRebind accepts one proof from the challenged address within five seconds.
// Revocation and expiry invalidate pending proofs together with their owning route.
func (registry *Registry) CompleteRebind(proof Envelope, address *net.UDPAddr) error {
	return registry.CompleteRebindWithGate(proof, address, nil)
}

// CompleteRebindWithGate verifies route membership, cryptographic proof, and the pending
// challenge before invoking allow (e.g. a per-route rate limiter) and committing the binding.
func (registry *Registry) CompleteRebindWithGate(
	proof Envelope,
	address *net.UDPAddr,
	allow func() bool,
) error {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()
	current := registry.routes[proof.RouteID]
	now := registry.now()
	if current == nil || !now.Before(current.expiresAt) || proof.Generation != current.generation ||
		proof.Type != TypeRebindProof || address == nil {
		return ErrInvalidHello
	}
	role, err := verifyHello(proof, current)
	if err != nil {
		return err
	}
	binding := &current.server
	if role == ClientEndpointRole {
		binding = &current.client
	}
	pending := binding.rebind
	if !now.Before(pending.expires) || !sameUDPAddress(pending.address, address) ||
		proof.Sequence != pending.sequence || !hmac.Equal(proof.Payload[1:1+helloNonceSize], pending.nonce[:]) {
		return ErrInvalidCredential
	}
	if allow != nil && !allow() {
		return ErrRebindRateLimited
	}
	binding.address = cloneUDPAddress(address)
	binding.rebind = rebindChallenge{next: pending.next}
	return nil
}
