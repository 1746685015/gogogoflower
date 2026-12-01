package dataplane

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"errors"
	"net"
	"sync"
	"time"
)

const (
	helloNonceSize   = 16
	helloMACSize     = sha256.Size
	helloPayloadSize = 1 + helloNonceSize + helloMACSize
	readyPayloadSize = 1 + sha256.Size
)

var (
	ErrAddressMismatch   = errors.New("UDP endpoint address does not match the active binding")
	ErrExpiredRoute      = errors.New("UDP route has expired")
	ErrGeneration        = errors.New("UDP route generation does not match")
	ErrInvalidCredential = errors.New("invalid UDP binding credential")
	ErrInvalidHello      = errors.New("invalid UDP binding hello")
	ErrInvalidRole       = errors.New("invalid UDP endpoint role")
	ErrInvalidTTL        = errors.New("UDP route TTL must be greater than zero")
	ErrRouteNotActive    = errors.New("UDP route is not active")
	ErrRouteNotFound     = errors.New("UDP route was not found")
	ErrSourceMismatch    = errors.New("UDP packet source is not bound to the route")
)

type EndpointRole uint8

const (
	ServerEndpointRole EndpointRole = iota + 1
	ClientEndpointRole
)

type RouteState uint8

const (
	PendingRouteState RouteState = iota
	ServerAuthenticatedRouteState
	ClientAuthenticatedRouteState
	ActiveRouteState
)

type BindingCredential struct {
	RouteID        [16]byte
	Generation     uint64
	ConversationID uint32
	Role           EndpointRole
	BindingKey     [32]byte
}

type Registry struct {
	mutex    sync.Mutex
	routes   map[[16]byte]*route
	now      func() time.Time
	onRemove func([16]byte)
}

type route struct {
	generation     uint64
	conversationID uint32
	ttl            time.Duration
	expiresAt      time.Time
	server         endpointBinding
	client         endpointBinding
}

type ReadyTarget struct {
	Address    *net.UDPAddr
	Credential BindingCredential
}

type endpointBinding struct {
	key     [32]byte
	address *net.UDPAddr
	rebind  rebindChallenge
}

func NewRegistry() *Registry {
	return &Registry{
		routes: make(map[[16]byte]*route),
		now:    time.Now,
	}
}

func (registry *Registry) Create(ttl time.Duration) (BindingCredential, BindingCredential, error) {
	if ttl <= 0 {
		return BindingCredential{}, BindingCredential{}, ErrInvalidTTL
	}

	registry.mutex.Lock()
	defer registry.mutex.Unlock()

	routeID, err := registry.newRouteID()
	if err != nil {
		return BindingCredential{}, BindingCredential{}, err
	}
	generation, err := randomUint64()
	if err != nil {
		return BindingCredential{}, BindingCredential{}, err
	}
	conversationID, err := randomUint32()
	if err != nil {
		return BindingCredential{}, BindingCredential{}, err
	}
	serverKey, err := randomKey()
	if err != nil {
		return BindingCredential{}, BindingCredential{}, err
	}
	clientKey, err := randomKey()
	if err != nil {
		return BindingCredential{}, BindingCredential{}, err
	}

	registry.routes[routeID] = &route{
		generation:     generation,
		conversationID: conversationID,
		ttl:            ttl,
		expiresAt:      registry.now().Add(ttl),
		server:         endpointBinding{key: serverKey},
		client:         endpointBinding{key: clientKey},
	}
	return BindingCredential{
		RouteID:        routeID,
		Generation:     generation,
		ConversationID: conversationID,
		Role:           ServerEndpointRole,
		BindingKey:     serverKey,
	}, BindingCredential{
		RouteID:        routeID,
		Generation:     generation,
		ConversationID: conversationID,
		Role:           ClientEndpointRole,
		BindingKey:     clientKey,
	}, nil
}

func BuildReady(credential BindingCredential, sequence uint64) ([]byte, error) {
	if credential.Role != ServerEndpointRole && credential.Role != ClientEndpointRole {
		return nil, ErrInvalidRole
	}
	if credential.RouteID == [16]byte{} || credential.Generation == 0 ||
		credential.ConversationID == 0 || credential.BindingKey == [32]byte{} {
		return nil, ErrInvalidCredential
	}
	if sequence == 0 {
		return nil, ErrInvalidHello
	}

	envelope := Envelope{
		Type:       TypeDataReady,
		RouteID:    credential.RouteID,
		Generation: credential.Generation,
		Sequence:   sequence,
		Payload:    make([]byte, readyPayloadSize),
	}
	envelope.Payload[0] = byte(credential.Role)
	header := make([]byte, HeaderSize)
	encodeHeader(header, envelope, readyPayloadSize)
	mac := hmac.New(sha256.New, credential.BindingKey[:])
	_, _ = mac.Write(header)
	_, _ = mac.Write(envelope.Payload[:1])
	copy(envelope.Payload[1:], mac.Sum(nil))
	return Encode(envelope)
}

func VerifyReady(credential BindingCredential, envelope Envelope) error {
	if envelope.Type != TypeDataReady || envelope.RouteID != credential.RouteID ||
		envelope.Generation != credential.Generation || envelope.Sequence == 0 ||
		len(envelope.Payload) != readyPayloadSize ||
		EndpointRole(envelope.Payload[0]) != credential.Role {
		return ErrInvalidHello
	}
	header := make([]byte, HeaderSize)
	encodeHeader(header, envelope, readyPayloadSize)
	mac := hmac.New(sha256.New, credential.BindingKey[:])
	_, _ = mac.Write(header)
	_, _ = mac.Write(envelope.Payload[:1])
	if !hmac.Equal(envelope.Payload[1:], mac.Sum(nil)) {
		return ErrInvalidCredential
	}
	return nil
}

func BuildHello(credential BindingCredential, nonce [helloNonceSize]byte, sequence uint64) ([]byte, error) {
	if credential.Role != ServerEndpointRole && credential.Role != ClientEndpointRole {
		return nil, ErrInvalidRole
	}
	if credential.RouteID == [16]byte{} || credential.Generation == 0 || credential.BindingKey == [32]byte{} {
		return nil, ErrInvalidCredential
	}
	if nonce == [helloNonceSize]byte{} || sequence == 0 {
		return nil, ErrInvalidHello
	}

	envelope := Envelope{
		Type:       TypeDataHello,
		RouteID:    credential.RouteID,
		Generation: credential.Generation,
		Sequence:   sequence,
		Payload:    make([]byte, helloPayloadSize),
	}
	envelope.Payload[0] = byte(credential.Role)
	copy(envelope.Payload[1:1+helloNonceSize], nonce[:])

	header := make([]byte, HeaderSize)
	encodeHeader(header, envelope, helloPayloadSize)
	mac := hmac.New(sha256.New, credential.BindingKey[:])
	_, _ = mac.Write(header)
	_, _ = mac.Write(envelope.Payload[:1+helloNonceSize])
	copy(envelope.Payload[1+helloNonceSize:], mac.Sum(nil))
	return Encode(envelope)
}

func (registry *Registry) Bind(envelope Envelope, address *net.UDPAddr) (RouteState, error) {
	if envelope.Type != TypeDataHello || address == nil {
		return PendingRouteState, ErrInvalidHello
	}

	registry.mutex.Lock()
	defer registry.mutex.Unlock()

	currentRoute, exists := registry.routes[envelope.RouteID]
	if !exists {
		return PendingRouteState, ErrRouteNotFound
	}
	if !registry.now().Before(currentRoute.expiresAt) {
		delete(registry.routes, envelope.RouteID)
		return PendingRouteState, ErrExpiredRoute
	}
	if envelope.Generation != currentRoute.generation {
		return registry.routeState(currentRoute), ErrGeneration
	}

	role, err := verifyHello(envelope, currentRoute)
	if err != nil {
		return registry.routeState(currentRoute), err
	}
	binding := &currentRoute.server
	if role == ClientEndpointRole {
		binding = &currentRoute.client
	}
	if binding.address != nil && !sameUDPAddress(binding.address, address) {
		return registry.routeState(currentRoute), ErrAddressMismatch
	}
	wasActive := registry.routeState(currentRoute) == ActiveRouteState
	if binding.address == nil {
		binding.address = cloneUDPAddress(address)
	}
	state := registry.routeState(currentRoute)
	if !wasActive && state == ActiveRouteState && currentRoute.ttl > 0 {
		// Give newly activated routes a full lease window regardless of handshake delay.
		currentRoute.expiresAt = registry.now().Add(currentRoute.ttl)
	}
	return state, nil
}

func (registry *Registry) Peer(envelope Envelope, source *net.UDPAddr) (*net.UDPAddr, error) {
	if (envelope.Type != TypeData && envelope.Type != TypeKeyUpdate && envelope.Type != TypeKeyUpdateAck) ||
		source == nil || len(envelope.Payload) == 0 {
		return nil, ErrInvalidLength
	}

	registry.mutex.Lock()
	defer registry.mutex.Unlock()

	currentRoute, exists := registry.routes[envelope.RouteID]
	if !exists {
		return nil, ErrRouteNotFound
	}
	if !registry.now().Before(currentRoute.expiresAt) {
		delete(registry.routes, envelope.RouteID)
		return nil, ErrExpiredRoute
	}
	if envelope.Generation != currentRoute.generation {
		return nil, ErrGeneration
	}
	if registry.routeState(currentRoute) != ActiveRouteState {
		return nil, ErrRouteNotActive
	}
	if sameUDPAddress(currentRoute.server.address, source) {
		return cloneUDPAddress(currentRoute.client.address), nil
	}
	if sameUDPAddress(currentRoute.client.address, source) {
		return cloneUDPAddress(currentRoute.server.address), nil
	}
	return nil, ErrSourceMismatch
}

func (registry *Registry) ReadyTargets(routeID [16]byte) ([]ReadyTarget, error) {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()

	currentRoute, exists := registry.routes[routeID]
	if !exists {
		return nil, ErrRouteNotFound
	}
	if !registry.now().Before(currentRoute.expiresAt) {
		delete(registry.routes, routeID)
		return nil, ErrExpiredRoute
	}
	if registry.routeState(currentRoute) != ActiveRouteState {
		return nil, ErrRouteNotActive
	}
	return []ReadyTarget{
		{
			Address: cloneUDPAddress(currentRoute.server.address),
			Credential: BindingCredential{
				RouteID:        routeID,
				Generation:     currentRoute.generation,
				ConversationID: currentRoute.conversationID,
				Role:           ServerEndpointRole,
				BindingKey:     currentRoute.server.key,
			},
		},
		{
			Address: cloneUDPAddress(currentRoute.client.address),
			Credential: BindingCredential{
				RouteID:        routeID,
				Generation:     currentRoute.generation,
				ConversationID: currentRoute.conversationID,
				Role:           ClientEndpointRole,
				BindingKey:     currentRoute.client.key,
			},
		},
	}, nil
}

func (registry *Registry) State(routeID [16]byte) (RouteState, bool) {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()

	currentRoute, exists := registry.routes[routeID]
	if !exists {
		return PendingRouteState, false
	}
	if !registry.now().Before(currentRoute.expiresAt) {
		delete(registry.routes, routeID)
		return PendingRouteState, false
	}
	return registry.routeState(currentRoute), true
}

func (registry *Registry) Count() int {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()
	return len(registry.routes)
}

func (registry *Registry) setOnRemove(callback func([16]byte)) {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()
	registry.onRemove = callback
}

func (registry *Registry) Revoke(routeID [16]byte) bool {
	registry.mutex.Lock()
	if _, exists := registry.routes[routeID]; !exists {
		registry.mutex.Unlock()
		return false
	}
	delete(registry.routes, routeID)
	callback := registry.onRemove
	registry.mutex.Unlock()
	if callback != nil {
		callback(routeID)
	}
	return true
}

// Renew extends an active route only while its control-session owner is live.
// UDP traffic cannot renew a route or bring an expired/revoked route back.
func (registry *Registry) Renew(routeID [16]byte, ttl time.Duration) (uint64, int64, bool) {
	registry.mutex.Lock()
	defer registry.mutex.Unlock()
	currentRoute := registry.routes[routeID]
	now := registry.now()
	if ttl <= 0 || currentRoute == nil || !now.Before(currentRoute.expiresAt) ||
		registry.routeState(currentRoute) != ActiveRouteState || currentRoute.expiresAt.Sub(now) > ttl/2 {
		return 0, 0, false
	}
	currentRoute.ttl = ttl
	currentRoute.expiresAt = now.Add(ttl)
	return currentRoute.generation, currentRoute.expiresAt.Unix(), true
}

func (registry *Registry) RemoveExpired() int {
	registry.mutex.Lock()
	now := registry.now()
	var expired [][16]byte
	for routeID, currentRoute := range registry.routes {
		if now.Before(currentRoute.expiresAt) {
			continue
		}
		delete(registry.routes, routeID)
		expired = append(expired, routeID)
	}
	callback := registry.onRemove
	registry.mutex.Unlock()
	if callback != nil {
		for _, routeID := range expired {
			callback(routeID)
		}
	}
	return len(expired)
}

func (registry *Registry) routeState(currentRoute *route) RouteState {
	serverReady := currentRoute.server.address != nil
	clientReady := currentRoute.client.address != nil
	if serverReady && clientReady {
		return ActiveRouteState
	}
	if serverReady {
		return ServerAuthenticatedRouteState
	}
	if clientReady {
		return ClientAuthenticatedRouteState
	}
	return PendingRouteState
}

func (registry *Registry) newRouteID() ([16]byte, error) {
	for {
		var routeID [16]byte
		if _, err := rand.Read(routeID[:]); err != nil {
			return [16]byte{}, err
		}
		if routeID == [16]byte{} {
			continue
		}
		if _, exists := registry.routes[routeID]; !exists {
			return routeID, nil
		}
	}
}

func verifyHello(envelope Envelope, currentRoute *route) (EndpointRole, error) {
	if len(envelope.Payload) != helloPayloadSize || envelope.Sequence == 0 || envelope.Flags != 0 {
		return 0, ErrInvalidHello
	}
	role := EndpointRole(envelope.Payload[0])
	if role != ServerEndpointRole && role != ClientEndpointRole {
		return 0, ErrInvalidRole
	}
	if [helloNonceSize]byte(envelope.Payload[1:1+helloNonceSize]) == [helloNonceSize]byte{} {
		return 0, ErrInvalidHello
	}

	key := currentRoute.server.key
	if role == ClientEndpointRole {
		key = currentRoute.client.key
	}
	header := make([]byte, HeaderSize)
	encodeHeader(header, envelope, helloPayloadSize)
	mac := hmac.New(sha256.New, key[:])
	_, _ = mac.Write(header)
	_, _ = mac.Write(envelope.Payload[:1+helloNonceSize])
	if !hmac.Equal(envelope.Payload[1+helloNonceSize:], mac.Sum(nil)) {
		return 0, ErrInvalidCredential
	}
	return role, nil
}

func randomKey() ([32]byte, error) {
	var key [32]byte
	_, err := rand.Read(key[:])
	return key, err
}

func randomUint64() (uint64, error) {
	for {
		var bytes [8]byte
		if _, err := rand.Read(bytes[:]); err != nil {
			return 0, err
		}
		value := uint64(bytes[0])<<56 |
			uint64(bytes[1])<<48 |
			uint64(bytes[2])<<40 |
			uint64(bytes[3])<<32 |
			uint64(bytes[4])<<24 |
			uint64(bytes[5])<<16 |
			uint64(bytes[6])<<8 |
			uint64(bytes[7])
		if value != 0 {
			return value, nil
		}
	}
}

func randomUint32() (uint32, error) {
	for {
		var bytes [4]byte
		if _, err := rand.Read(bytes[:]); err != nil {
			return 0, err
		}
		value := uint32(bytes[0])<<24 |
			uint32(bytes[1])<<16 |
			uint32(bytes[2])<<8 |
			uint32(bytes[3])
		if value != 0 {
			return value, nil
		}
	}
}

func sameUDPAddress(left *net.UDPAddr, right *net.UDPAddr) bool {
	if left == nil || right == nil {
		return false
	}
	return left.Port == right.Port && left.Zone == right.Zone && left.IP.Equal(right.IP)
}

func cloneUDPAddress(address *net.UDPAddr) *net.UDPAddr {
	if address == nil {
		return nil
	}
	clonedIP := make(net.IP, len(address.IP))
	copy(clonedIP, address.IP)
	return &net.UDPAddr{IP: clonedIP, Port: address.Port, Zone: address.Zone}
}
