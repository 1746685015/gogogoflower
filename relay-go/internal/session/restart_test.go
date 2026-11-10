package session

import (
	"errors"
	"sync"
	"testing"
	"time"
)

func TestRejectedPairValidatorPreservesSingleUseToken(t *testing.T) {
	manager := NewManager()
	if err := manager.RegisterToken("one-time", 1, time.Now().Add(time.Minute), 1); err != nil {
		t.Fatal(err)
	}
	refused := errors.New("incompatible transport")
	if _, _, err := manager.PairWithValidator("one-time", 2, func(serverID uint64) error {
		if serverID != 1 {
			t.Fatal("validator received wrong server")
		}
		return refused
	}); !errors.Is(err, refused) {
		t.Fatalf("rejected pair = %v", err)
	}
	if _, _, err := manager.Pair("one-time", 3); err != nil {
		t.Fatalf("validator consumed token: %v", err)
	}
	if _, _, err := manager.Pair("one-time", 4); !errors.Is(err, ErrNotFound) {
		t.Fatalf("token was not consumed by accepted pair: %v", err)
	}
}

func TestConcurrentReplacementHasOneWinnerAndPreservesCapacity(t *testing.T) {
	manager := NewManagerWithLimits(1, 1)
	_ = manager.RegisterToken("one-time", 1, time.Now().Add(time.Minute), 1)
	oldSession, _, err := manager.Pair("one-time", 2)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := manager.ReplaceSession(3, oldSession); !errors.Is(err, ErrNotFound) {
		t.Fatal("unrelated endpoint replaced a session")
	}
	var workers sync.WaitGroup
	results := make(chan [16]byte, 2)
	for _, endpointID := range []uint64{1, 2} {
		workers.Add(1)
		go func(endpointID uint64) {
			defer workers.Done()
			if replacement, err := manager.ReplaceSession(endpointID, oldSession); err == nil {
				results <- replacement
			} else if !errors.Is(err, ErrNotFound) {
				t.Errorf("replacement error = %v", err)
			}
		}(endpointID)
	}
	workers.Wait()
	close(results)
	if len(results) != 1 {
		t.Fatalf("replacement winners = %d", len(results))
	}
	replacement := <-results
	for _, endpointID := range []uint64{1, 2} {
		if _, exists := manager.Peer(endpointID, oldSession); exists {
			t.Fatal("old session still active")
		}
		if _, exists := manager.Peer(endpointID, replacement); !exists {
			t.Fatal("replacement session missing")
		}
	}
	_ = manager.RotateToken(1, "rotated", time.Now().Add(time.Minute), 1)
	if _, _, err := manager.Pair("rotated", 3); !errors.Is(err, ErrSessionLimit) {
		t.Fatalf("replacement lost capacity accounting: %v", err)
	}
	manager.Remove(2)
	if _, _, err := manager.Pair("rotated", 3); err != nil {
		t.Fatalf("removal did not release capacity: %v", err)
	}
}
