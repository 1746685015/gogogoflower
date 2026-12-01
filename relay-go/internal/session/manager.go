package session

import (
	"crypto/rand"
	"errors"
	"sync"
	"time"
)

var (
	ErrDuplicateKey = errors.New("server key is already registered")
	ErrNotFound     = errors.New("registered server was not found")
	ErrAlreadyKnown = errors.New("endpoint is already registered")
	ErrSessionLimit = errors.New("session capacity limit reached")
	ErrNotServer    = errors.New("endpoint is not a registered server")
	ErrInvalidToken = errors.New("pairing token policy is invalid")
)

type record struct {
	key            string
	ownerKey       string
	serverID       uint64
	sessionID      [16]byte
	server         bool
	activeSessions int
	tokenExpiresAt time.Time
	remainingUses  int
}

type route struct {
	serverID uint64
	clientID uint64
}

type Peer struct {
	EndpointID uint64
	SessionID  [16]byte
}

type Manager struct {
	mutex                    sync.Mutex
	servers                  map[string]uint64
	owners                   map[string]uint64
	endpoints                map[uint64]*record
	routes                   map[[16]byte]route
	maximumSessions          int
	maximumSessionsPerServer int
	now                      func() time.Time
}

func NewManager() *Manager {
	return NewManagerWithLimits(0, 0)
}

func NewManagerWithLimits(maximumSessions int, maximumSessionsPerServer int) *Manager {
	return &Manager{
		servers:                  make(map[string]uint64),
		owners:                   make(map[string]uint64),
		endpoints:                make(map[uint64]*record),
		routes:                   make(map[[16]byte]route),
		maximumSessions:          maximumSessions,
		maximumSessionsPerServer: maximumSessionsPerServer,
		now:                      time.Now,
	}
}

func (manager *Manager) Register(key string, endpointID uint64) error {
	return manager.RegisterToken(key, endpointID, time.Time{}, 0)
}

func (manager *Manager) RegisterToken(
	token string,
	endpointID uint64,
	expiresAt time.Time,
	maximumUses int,
) error {
	if token == "" || maximumUses < 0 {
		return ErrInvalidToken
	}
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	if _, exists := manager.endpoints[endpointID]; exists {
		return ErrAlreadyKnown
	}
	if _, exists := manager.servers[token]; exists {
		return ErrDuplicateKey
	}

	manager.servers[token] = endpointID
	manager.endpoints[endpointID] = &record{
		key:            token,
		server:         true,
		tokenExpiresAt: expiresAt,
		remainingUses:  maximumUses,
	}
	return nil
}

// RegisterOrReplaceToken registers a cryptographically verified owner for token.
// Prefer RegisterOrReplaceOwnerToken when a durable verified device identity is available.
func (manager *Manager) RegisterOrReplaceToken(
	token string,
	endpointID uint64,
	expiresAt time.Time,
	maximumUses int,
) (uint64, []Peer, error) {
	return manager.RegisterOrReplaceOwnerToken("", token, endpointID, expiresAt, maximumUses)
}

// RegisterOrReplaceOwnerToken registers a cryptographically verified device identity.
// Lookups use the durable ownerKey index first so stale endpoints and their active
// sessions are still superseded even if their earlier pairing token already expired
// or exhausted its remainingUses.
func (manager *Manager) RegisterOrReplaceOwnerToken(
	ownerKey string,
	token string,
	endpointID uint64,
	expiresAt time.Time,
	maximumUses int,
) (uint64, []Peer, error) {
	if token == "" || maximumUses < 0 {
		return 0, nil, ErrInvalidToken
	}
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	if _, exists := manager.endpoints[endpointID]; exists {
		return 0, nil, ErrAlreadyKnown
	}

	var replacedID uint64
	var replacedPeers []Peer
	if ownerKey != "" {
		if existingID, exists := manager.owners[ownerKey]; exists && existingID != endpointID {
			replacedID = existingID
			replacedPeers = manager.removeLocked(existingID)
		}
	}
	if existingID, exists := manager.servers[token]; exists && existingID != endpointID {
		existingRecord := manager.endpoints[existingID]
		if ownerKey != "" && existingRecord != nil && existingRecord.ownerKey != "" && existingRecord.ownerKey != ownerKey {
			return 0, nil, ErrDuplicateKey
		}
		if replacedID == 0 {
			replacedID = existingID
		}
		replacedPeers = append(replacedPeers, manager.removeLocked(existingID)...)
	}

	manager.servers[token] = endpointID
	if ownerKey != "" {
		manager.owners[ownerKey] = endpointID
	}
	manager.endpoints[endpointID] = &record{
		key:            token,
		ownerKey:       ownerKey,
		server:         true,
		tokenExpiresAt: expiresAt,
		remainingUses:  maximumUses,
	}
	return replacedID, replacedPeers, nil
}

func (manager *Manager) RotateToken(
	endpointID uint64,
	token string,
	expiresAt time.Time,
	maximumUses int,
) error {
	if token == "" || maximumUses < 0 {
		return ErrInvalidToken
	}
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	serverRecord := manager.endpoints[endpointID]
	if serverRecord == nil || !serverRecord.server {
		return ErrNotServer
	}
	if owner, exists := manager.servers[token]; exists && owner != endpointID {
		return ErrDuplicateKey
	}
	manager.removeServerToken(serverRecord, endpointID)
	manager.servers[token] = endpointID
	serverRecord.key = token
	serverRecord.tokenExpiresAt = expiresAt
	serverRecord.remainingUses = maximumUses
	return nil
}

func (manager *Manager) Pair(key string, clientID uint64) ([16]byte, uint64, error) {
	return manager.PairWithValidator(key, clientID, nil)
}

// The validator runs under the manager lock and must not reenter the manager.
// Admission failures must leave one-time tokens available for a compatible peer.
func (manager *Manager) PairWithValidator(
	key string,
	clientID uint64,
	validate func(serverID uint64) error,
) ([16]byte, uint64, error) {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	if _, exists := manager.endpoints[clientID]; exists {
		return [16]byte{}, 0, ErrAlreadyKnown
	}

	serverID, exists := manager.servers[key]
	if !exists {
		return [16]byte{}, 0, ErrNotFound
	}
	serverRecord := manager.endpoints[serverID]
	if serverRecord == nil || !serverRecord.server {
		delete(manager.servers, key)
		return [16]byte{}, 0, ErrNotFound
	}
	if !serverRecord.tokenExpiresAt.IsZero() && !manager.now().Before(serverRecord.tokenExpiresAt) {
		manager.removeServerToken(serverRecord, serverID)
		return [16]byte{}, 0, ErrNotFound
	}
	if (manager.maximumSessions > 0 && len(manager.routes) >= manager.maximumSessions) ||
		(manager.maximumSessionsPerServer > 0 &&
			serverRecord.activeSessions >= manager.maximumSessionsPerServer) {
		return [16]byte{}, 0, ErrSessionLimit
	}

	if validate != nil {
		if err := validate(serverID); err != nil {
			return [16]byte{}, 0, err
		}
	}
	sessionID, err := manager.newSessionID()
	if err != nil {
		return [16]byte{}, 0, err
	}
	manager.endpoints[clientID] = &record{
		serverID:  serverID,
		sessionID: sessionID,
	}
	manager.routes[sessionID] = route{serverID: serverID, clientID: clientID}
	serverRecord.activeSessions++
	if serverRecord.remainingUses > 0 {
		serverRecord.remainingUses--
		if serverRecord.remainingUses == 0 {
			manager.removeServerToken(serverRecord, serverID)
		}
	}
	return sessionID, serverID, nil
}

// ReplaceSession preserves admission counts and consumes no new pairing token.
// Both endpoints immediately lose access to the old session ID.
func (manager *Manager) ReplaceSession(endpointID uint64, oldSessionID [16]byte) ([16]byte, error) {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()
	currentRoute, exists := manager.routes[oldSessionID]
	if !exists || (endpointID != currentRoute.serverID && endpointID != currentRoute.clientID) {
		return [16]byte{}, ErrNotFound
	}
	newSessionID, err := manager.newSessionID()
	if err != nil {
		return [16]byte{}, err
	}
	delete(manager.routes, oldSessionID)
	manager.routes[newSessionID] = currentRoute
	manager.endpoints[currentRoute.clientID].sessionID = newSessionID
	return newSessionID, nil
}

func (manager *Manager) Peer(endpointID uint64, sessionID [16]byte) (uint64, bool) {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	endpointRecord := manager.endpoints[endpointID]
	if endpointRecord == nil {
		return 0, false
	}
	if endpointRecord.server {
		currentRoute, exists := manager.routes[sessionID]
		if !exists || currentRoute.serverID != endpointID {
			return 0, false
		}
		return currentRoute.clientID, true
	}
	if endpointRecord.sessionID != sessionID {
		return 0, false
	}
	return endpointRecord.serverID, true
}

func (manager *Manager) Remove(endpointID uint64) []Peer {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()
	return manager.removeLocked(endpointID)
}

func (manager *Manager) removeLocked(endpointID uint64) []Peer {
	endpointRecord := manager.endpoints[endpointID]
	if endpointRecord == nil {
		return nil
	}
	delete(manager.endpoints, endpointID)

	if !endpointRecord.server {
		delete(manager.routes, endpointRecord.sessionID)
		if serverRecord := manager.endpoints[endpointRecord.serverID]; serverRecord != nil &&
			serverRecord.activeSessions > 0 {
			serverRecord.activeSessions--
		}
		return []Peer{{
			EndpointID: endpointRecord.serverID,
			SessionID:  endpointRecord.sessionID,
		}}
	}

	manager.removeServerToken(endpointRecord, endpointID)
	if endpointRecord.ownerKey != "" && manager.owners[endpointRecord.ownerKey] == endpointID {
		delete(manager.owners, endpointRecord.ownerKey)
	}
	peers := make([]Peer, 0)
	for sessionID, currentRoute := range manager.routes {
		if currentRoute.serverID != endpointID {
			continue
		}
		delete(manager.routes, sessionID)
		delete(manager.endpoints, currentRoute.clientID)
		peers = append(peers, Peer{
			EndpointID: currentRoute.clientID,
			SessionID:  sessionID,
		})
	}
	return peers
}

func (manager *Manager) removeServerToken(serverRecord *record, endpointID uint64) {
	if serverRecord.key != "" && manager.servers[serverRecord.key] == endpointID {
		delete(manager.servers, serverRecord.key)
	}
	serverRecord.key = ""
	serverRecord.tokenExpiresAt = time.Time{}
	serverRecord.remainingUses = 0
}

func (manager *Manager) newSessionID() ([16]byte, error) {
	for {
		var sessionID [16]byte
		if _, err := rand.Read(sessionID[:]); err != nil {
			return [16]byte{}, err
		}
		if sessionID == [16]byte{} {
			continue
		}
		if _, exists := manager.routes[sessionID]; !exists {
			return sessionID, nil
		}
	}
}
