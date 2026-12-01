package relay

import (
	"encoding/hex"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
)

func TestDeviceOwnerStorePersistsAcrossRelayRestarts(t *testing.T) {
	storePath := filepath.Join(t.TempDir(), "owners", "device_owners.json")

	ownerKey, ownerBlob, deviceCode := makeTestDeviceKey(t)

	// Instance 1: owner registers and binds the 9-digit device code on disk.
	address1, stop1 := startTestServerWithConfig(t, Config{
		MaximumPayload:       testMaximumPayload,
		PairTimeout:          5 * time.Second,
		IdleTimeout:          5 * time.Second,
		WriteTimeout:         2 * time.Second,
		DeviceOwnerStorePath: storePath,
	})
	conn1 := dialTestEndpoint(t, address1)
	challenge1 := sendTestHelloWithChallenge(t, conn1, "server", relayCapabilities)
	writeTestMessage(t, conn1, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 2,
		Payload:   signTestDeviceRegister(t, ownerKey, ownerBlob, deviceCode, challenge1, 2, 300, 8),
	})
	if reply1 := readTestMessage(t, conn1); reply1.Type != protocol.TypeRegisterOK {
		t.Fatalf("expected REGISTER_OK on instance 1, got %v", reply1.Type)
	}
	_ = conn1.Close()
	stop1()

	// Verify ownership file was written and reloadable, and rejects conflicting key directly.
	reloaded, err := newDeviceOwnerStore(storePath)
	if err != nil {
		t.Fatalf("reload owner store: %v", err)
	}
	_, rogueBlob, _ := makeTestDeviceKey(t)
	owned, err := reloaded.bindOrVerify(deviceCodeKeyPrefix+deviceCode, rogueBlob, time.Now())
	if err != nil || owned {
		t.Fatalf("expected conflicting key to be rejected after reload, owned=%v err=%v", owned, err)
	}
	owned, err = reloaded.bindOrVerify(deviceCodeKeyPrefix+deviceCode, ownerBlob, time.Now())
	if err != nil || !owned {
		t.Fatalf("expected original owner key to remain valid after reload, owned=%v err=%v", owned, err)
	}

	// Instance 2 (after restart): original device reconnects cleanly with its original 9-digit code,
	// performs 2 automatic renewals with rotated NextChallenge, and accepts a new client pairing.
	address2, stop2 := startTestServerWithConfig(t, Config{
		MaximumPayload:       testMaximumPayload,
		PairTimeout:          5 * time.Second,
		IdleTimeout:          5 * time.Second,
		WriteTimeout:         2 * time.Second,
		DeviceOwnerStorePath: storePath,
	})
	defer stop2()

	conn2 := dialTestEndpoint(t, address2)
	defer conn2.Close()
	challenge2 := sendTestHelloWithChallenge(t, conn2, "server", relayCapabilities)
	writeTestMessage(t, conn2, protocol.Message{
		Type:      protocol.TypeRegister,
		RequestID: 2,
		Payload:   signTestDeviceRegister(t, ownerKey, ownerBlob, deviceCode, challenge2, 2, 300, 8),
	})
	reply2 := readTestMessage(t, conn2)
	if reply2.Type != protocol.TypeRegisterOK {
		t.Fatalf("expected REGISTER_OK after restart, got %v (%s)", reply2.Type, string(reply2.Payload))
	}
	var nextResp registerOkResponse
	if err := json.Unmarshal(reply2.Payload, &nextResp); err != nil || len(nextResp.NextChallenge) != 64 {
		t.Fatalf("expected NextChallenge after restart, got %q err=%v", string(reply2.Payload), err)
	}
	currentChallenge := nextResp.NextChallenge
	for reqID := uint64(3); reqID <= 4; reqID++ {
		writeTestMessage(t, conn2, protocol.Message{
			Type:      protocol.TypeRegister,
			RequestID: reqID,
			Payload:   signTestDeviceRegister(t, ownerKey, ownerBlob, deviceCode, currentChallenge, reqID, 300, 8),
		})
		renewReply := readTestMessage(t, conn2)
		if renewReply.Type != protocol.TypeRegisterOK {
			t.Fatalf("expected REGISTER_OK on renewal %d, got %v", reqID, renewReply.Type)
		}
		var next registerOkResponse
		if err := json.Unmarshal(renewReply.Payload, &next); err != nil ||
			len(next.NextChallenge) != 64 || next.NextChallenge == currentChallenge {
			t.Fatalf("expected rotated NextChallenge on renewal %d, got %q", reqID, string(renewReply.Payload))
		}
		currentChallenge = next.NextChallenge
	}

	clientConn := dialTestEndpoint(t, address2)
	defer clientConn.Close()
	_ = sendTestHelloWithChallenge(t, clientConn, "client", relayCapabilities)
	writeTestMessage(t, clientConn, protocol.Message{
		Type:      protocol.TypeConnect,
		RequestID: 2,
		Payload:   []byte(`{"DeviceCode":"` + deviceCode + `"}`),
	})
	if pairReply := readTestMessage(t, clientConn); pairReply.Type != protocol.TypePairOK {
		t.Fatalf("expected PAIR_OK after restart & renewals, got %v (%s)", pairReply.Type, string(pairReply.Payload))
	}

	// Verify ownership store rejects tampered public key hex on reload.
	badStorePath := filepath.Join(t.TempDir(), "bad.json")
	badBlob := ownerBlob
	badBlob[8] ^= 0xff
	badJSON, _ := json.Marshal(deviceOwnerDiskFile{
		Version: 1,
		Owners: map[string]deviceOwnerEntry{
			deviceCodeKeyPrefix + deviceCode: {
				PublicKey: hex.EncodeToString(badBlob[:]),
			},
		},
	})
	if err := os.WriteFile(badStorePath, badJSON, 0o600); err != nil {
		t.Fatalf("write bad store: %v", err)
	}
	if _, err := newDeviceOwnerStore(badStorePath); err == nil || !strings.Contains(err.Error(), "does not match") {
		t.Fatalf("expected mismatched device owner store to fail load, got %v", err)
	}
}

func TestDeviceOwnerStoreEvictionRollsBackOnPersistError(t *testing.T) {
	dir := t.TempDir()
	storePath := filepath.Join(dir, "owners.json")
	store, err := newDeviceOwnerStore(storePath)
	if err != nil {
		t.Fatalf("newDeviceOwnerStore() error = %v", err)
	}
	store.maxEntries = 2

	_, blob1, code1 := makeTestDeviceKey(t)
	_, blob2, code2 := makeTestDeviceKey(t)
	_, blob3, code3 := makeTestDeviceKey(t)
	key1 := deviceCodeKeyPrefix + code1
	key2 := deviceCodeKeyPrefix + code2
	key3 := deviceCodeKeyPrefix + code3
	base := time.Now().UTC()

	if owned, err := store.bindOrVerify(key1, blob1, base); err != nil || !owned {
		t.Fatalf("bind key1 failed: owned=%v err=%v", owned, err)
	}
	if owned, err := store.bindOrVerify(key2, blob2, base.Add(time.Minute)); err != nil || !owned {
		t.Fatalf("bind key2 failed: owned=%v err=%v", owned, err)
	}

	// Point store.path at a path whose parent is an existing regular file so MkdirAll/WriteFile fails.
	blocker := filepath.Join(dir, "not-a-dir")
	if err := os.WriteFile(blocker, []byte("x"), 0o600); err != nil {
		t.Fatalf("write blocker: %v", err)
	}
	store.path = filepath.Join(blocker, "owners.json")

	if owned, err := store.bindOrVerify(key3, blob3, base.Add(2*time.Minute)); err == nil || owned {
		t.Fatalf("expected persist error on key3, got owned=%v err=%v", owned, err)
	}

	// Verify key3 was not left in memory AND evicted key1 was fully restored.
	store.mu.Lock()
	_, has1 := store.owners[key1]
	_, has2 := store.owners[key2]
	_, has3 := store.owners[key3]
	store.mu.Unlock()
	if !has1 || !has2 || has3 {
		t.Fatalf("after failed eviction persist: has1=%v has2=%v has3=%v, want true/true/false", has1, has2, has3)
	}
}
