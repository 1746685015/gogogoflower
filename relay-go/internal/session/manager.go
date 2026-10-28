package session

import (
	"crypto/rand"
	"errors"
	"sync"
)

var (
	ErrDuplicateKey  = errors.New("server key is already registered")
	ErrNotFound      = errors.New("registered server was not found")
	ErrAlreadyKnown  = errors.New("endpoint is already registered")
	ErrAlreadyPaired = errors.New("endpoint is already paired")
)

type record struct {
	key       string
	peerID    uint64
	sessionID [16]byte
}

type Manager struct {
	mutex     sync.Mutex
	servers   map[string]uint64
	endpoints map[uint64]*record
}

func NewManager() *Manager {
	return &Manager{
		servers:   make(map[string]uint64),
		endpoints: make(map[uint64]*record),
	}
}

func (manager *Manager) Register(key string, endpointID uint64) error {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	if _, exists := manager.endpoints[endpointID]; exists {
		return ErrAlreadyKnown
	}
	if _, exists := manager.servers[key]; exists {
		return ErrDuplicateKey
	}

	manager.servers[key] = endpointID
	manager.endpoints[endpointID] = &record{key: key}
	return nil
}

func (manager *Manager) Pair(key string, clientID uint64) ([16]byte, uint64, error) {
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
	if serverRecord == nil {
		delete(manager.servers, key)
		return [16]byte{}, 0, ErrNotFound
	}
	if serverRecord.peerID != 0 {
		return [16]byte{}, 0, ErrAlreadyPaired
	}

	var sessionID [16]byte
	if _, err := rand.Read(sessionID[:]); err != nil {
		return [16]byte{}, 0, err
	}

	clientRecord := &record{
		peerID:    serverID,
		sessionID: sessionID,
	}
	serverRecord.peerID = clientID
	serverRecord.sessionID = sessionID
	delete(manager.servers, key)
	manager.endpoints[clientID] = clientRecord

	return sessionID, serverID, nil
}

func (manager *Manager) Peer(endpointID uint64) (uint64, [16]byte, bool) {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	endpointRecord := manager.endpoints[endpointID]
	if endpointRecord == nil || endpointRecord.peerID == 0 {
		return 0, [16]byte{}, false
	}
	return endpointRecord.peerID, endpointRecord.sessionID, true
}

func (manager *Manager) Remove(endpointID uint64) uint64 {
	manager.mutex.Lock()
	defer manager.mutex.Unlock()

	endpointRecord := manager.endpoints[endpointID]
	if endpointRecord == nil {
		return 0
	}

	delete(manager.endpoints, endpointID)
	if endpointRecord.key != "" && manager.servers[endpointRecord.key] == endpointID {
		delete(manager.servers, endpointRecord.key)
	}

	peerID := endpointRecord.peerID
	if peerRecord := manager.endpoints[peerID]; peerRecord != nil {
		delete(manager.endpoints, peerID)
		if peerRecord.key != "" && manager.servers[peerRecord.key] == peerID {
			delete(manager.servers, peerRecord.key)
		}
	}
	return peerID
}
