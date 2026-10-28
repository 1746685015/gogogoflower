package session

import (
	"errors"
	"testing"
)

func TestRegisterPairAndRemove(t *testing.T) {
	t.Parallel()

	manager := NewManager()
	if err := manager.Register("server-key", 1); err != nil {
		t.Fatalf("Register() error = %v", err)
	}

	sessionID, serverID, err := manager.Pair("server-key", 2)
	if err != nil {
		t.Fatalf("Pair() error = %v", err)
	}
	if serverID != 1 || sessionID == [16]byte{} {
		t.Fatalf("Pair() = (%x, %d), want non-zero session and server 1", sessionID, serverID)
	}

	peerID, serverSessionID, ok := manager.Peer(1)
	if !ok || peerID != 2 || serverSessionID != sessionID {
		t.Fatalf("Peer(1) = (%d, %x, %v), want (2, %x, true)", peerID, serverSessionID, ok, sessionID)
	}

	if removedPeerID := manager.Remove(2); removedPeerID != 1 {
		t.Fatalf("Remove(2) = %d, want 1", removedPeerID)
	}
	if _, _, ok := manager.Peer(1); ok {
		t.Fatal("Peer(1) still exists after paired endpoint removal")
	}
}

func TestRegisterRejectsDuplicateKey(t *testing.T) {
	t.Parallel()

	manager := NewManager()
	if err := manager.Register("server-key", 1); err != nil {
		t.Fatalf("Register() error = %v", err)
	}
	if err := manager.Register("server-key", 2); !errors.Is(err, ErrDuplicateKey) {
		t.Fatalf("Register() error = %v, want ErrDuplicateKey", err)
	}
}

func TestPairRejectsMissingServer(t *testing.T) {
	t.Parallel()

	manager := NewManager()
	_, _, err := manager.Pair("missing-key", 2)
	if !errors.Is(err, ErrNotFound) {
		t.Fatalf("Pair() error = %v, want ErrNotFound", err)
	}
}
