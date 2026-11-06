package session

import (
	"errors"
	"testing"
	"time"
)

func TestRegisterPairMultipleClientsAndRemoveOne(t *testing.T) {
	t.Parallel()

	manager := NewManager()
	if err := manager.Register("server-key", 1); err != nil {
		t.Fatalf("Register() error = %v", err)
	}

	firstSession, serverID, err := manager.Pair("server-key", 2)
	if err != nil {
		t.Fatalf("first Pair() error = %v", err)
	}
	secondSession, secondServerID, err := manager.Pair("server-key", 3)
	if err != nil {
		t.Fatalf("second Pair() error = %v", err)
	}
	if serverID != 1 || secondServerID != 1 || firstSession == secondSession {
		t.Fatalf("Pair() returned server IDs (%d, %d) and sessions (%x, %x)",
			serverID, secondServerID, firstSession, secondSession)
	}

	if peerID, ok := manager.Peer(1, firstSession); !ok || peerID != 2 {
		t.Fatalf("Peer(server, first) = (%d, %v), want (2, true)", peerID, ok)
	}
	if peerID, ok := manager.Peer(1, secondSession); !ok || peerID != 3 {
		t.Fatalf("Peer(server, second) = (%d, %v), want (3, true)", peerID, ok)
	}
	if peerID, ok := manager.Peer(2, firstSession); !ok || peerID != 1 {
		t.Fatalf("Peer(first, session) = (%d, %v), want (1, true)", peerID, ok)
	}
	if _, ok := manager.Peer(2, secondSession); ok {
		t.Fatal("first client routed through the second client's session")
	}

	peers := manager.Remove(2)
	if len(peers) != 1 || peers[0].EndpointID != 1 || peers[0].SessionID != firstSession {
		t.Fatalf("Remove(first) = %#v, want server relationship", peers)
	}
	if _, ok := manager.Peer(1, firstSession); ok {
		t.Fatal("first session still exists after client removal")
	}
	if peerID, ok := manager.Peer(1, secondSession); !ok || peerID != 3 {
		t.Fatal("second session was removed with the first client")
	}
}

func TestRemovingServerReturnsAllClients(t *testing.T) {
	t.Parallel()

	manager := NewManager()
	if err := manager.Register("server-key", 1); err != nil {
		t.Fatalf("Register() error = %v", err)
	}
	firstSession, _, _ := manager.Pair("server-key", 2)
	secondSession, _, _ := manager.Pair("server-key", 3)

	peers := manager.Remove(1)
	if len(peers) != 2 {
		t.Fatalf("Remove(server) returned %d peers, want 2", len(peers))
	}
	wanted := map[[16]byte]uint64{firstSession: 2, secondSession: 3}
	for _, peer := range peers {
		if wanted[peer.SessionID] != peer.EndpointID {
			t.Fatalf("unexpected removed peer: %#v", peer)
		}
	}
	if _, _, err := manager.Pair("server-key", 4); !errors.Is(err, ErrNotFound) {
		t.Fatalf("Pair() after server removal error = %v, want ErrNotFound", err)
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

func TestPairEnforcesGlobalAndPerServerLimits(t *testing.T) {
	manager := NewManagerWithLimits(2, 1)
	if err := manager.Register("server-key-a", 1); err != nil {
		t.Fatalf("Register(server A) error = %v", err)
	}
	if err := manager.Register("server-key-b", 2); err != nil {
		t.Fatalf("Register(server B) error = %v", err)
	}
	if _, _, err := manager.Pair("server-key-a", 10); err != nil {
		t.Fatalf("Pair(server A) error = %v", err)
	}
	if _, _, err := manager.Pair("server-key-a", 11); !errors.Is(err, ErrSessionLimit) {
		t.Fatalf("second Pair(server A) error = %v, want ErrSessionLimit", err)
	}
	if _, _, err := manager.Pair("server-key-b", 20); err != nil {
		t.Fatalf("Pair(server B) error = %v", err)
	}
	if _, _, err := manager.Pair("server-key-b", 21); !errors.Is(err, ErrSessionLimit) {
		t.Fatalf("global capacity Pair() error = %v, want ErrSessionLimit", err)
	}
	manager.Remove(10)
	if _, _, err := manager.Pair("server-key-a", 12); err != nil {
		t.Fatalf("Pair() after removal error = %v", err)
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

func TestOneTimeTokenExpiresAndRotates(t *testing.T) {
	manager := NewManager()
	currentTime := time.Unix(1000, 0)
	manager.now = func() time.Time { return currentTime }
	if err := manager.RegisterToken("", 9, currentTime.Add(time.Minute), 1); !errors.Is(err, ErrInvalidToken) {
		t.Fatalf("empty RegisterToken() error = %v, want ErrInvalidToken", err)
	}
	if err := manager.RegisterToken("first-token", 1, currentTime.Add(time.Minute), 1); err != nil {
		t.Fatalf("RegisterToken() error = %v", err)
	}
	if _, _, err := manager.Pair("first-token", 2); err != nil {
		t.Fatalf("first Pair() error = %v", err)
	}
	if _, _, err := manager.Pair("first-token", 3); !errors.Is(err, ErrNotFound) {
		t.Fatalf("reused token Pair() error = %v, want ErrNotFound", err)
	}
	if err := manager.RotateToken(1, "second-token", currentTime.Add(time.Minute), 1); err != nil {
		t.Fatalf("RotateToken() error = %v", err)
	}
	currentTime = currentTime.Add(2 * time.Minute)
	if _, _, err := manager.Pair("second-token", 3); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expired token Pair() error = %v, want ErrNotFound", err)
	}
	if err := manager.RotateToken(1, "third-token", currentTime.Add(time.Minute), 1); err != nil {
		t.Fatalf("second RotateToken() error = %v", err)
	}
	if _, _, err := manager.Pair("third-token", 3); err != nil {
		t.Fatalf("Pair() after rotation error = %v", err)
	}
}
