package relay

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

const (
	deviceOwnerLastSeenPersistInterval = 5 * time.Minute
	maximumDeviceOwnerEntries          = 100_000
)

type deviceOwnerDiskFile struct {
	Version int                         `json:"version"`
	Owners  map[string]deviceOwnerEntry `json:"owners"`
}

type deviceOwnerEntry struct {
	PublicKey  string    `json:"public_key"`
	BoundAt    time.Time `json:"bound_at"`
	LastSeenAt time.Time `json:"last_seen_at"`
}

type deviceOwnerRecord struct {
	publicKey      [devicePublicKeyBlobLength]byte
	boundAt        time.Time
	lastSeenAt     time.Time
	lastPersisted  time.Time
}

type deviceOwnerStore struct {
	path       string
	maxEntries int
	mu         sync.Mutex
	owners     map[string]*deviceOwnerRecord
}

func newDeviceOwnerStore(path string) (*deviceOwnerStore, error) {
	store := &deviceOwnerStore{
		path:       strings.TrimSpace(path),
		maxEntries: maximumDeviceOwnerEntries,
		owners:     make(map[string]*deviceOwnerRecord),
	}
	if store.path == "" {
		return store, nil
	}
	if err := store.load(); err != nil {
		return nil, err
	}
	return store, nil
}

func (store *deviceOwnerStore) load() error {
	raw, err := os.ReadFile(store.path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return fmt.Errorf("read device owner store %q: %w", store.path, err)
	}
	if len(bytes.TrimSpace(raw)) == 0 {
		return nil
	}
	var disk deviceOwnerDiskFile
	if err := json.Unmarshal(raw, &disk); err != nil {
		return fmt.Errorf("decode device owner store %q: %w", store.path, err)
	}
	if disk.Version != 1 {
		return fmt.Errorf("unsupported device owner store version %d", disk.Version)
	}
	for key, entry := range disk.Owners {
		if !strings.HasPrefix(key, deviceCodeKeyPrefix) {
			return fmt.Errorf("invalid device owner key %q", key)
		}
		code := strings.TrimPrefix(key, deviceCodeKeyPrefix)
		if err := validateDeviceCode(code); err != nil {
			return fmt.Errorf("invalid device code %q in owner store: %w", code, err)
		}
		decoded, err := hex.DecodeString(entry.PublicKey)
		if err != nil || len(decoded) != devicePublicKeyBlobLength ||
			!bytes.Equal(decoded[:len(expectedEcdsaPublicKeyHeader)], expectedEcdsaPublicKeyHeader) {
			return fmt.Errorf("invalid public key for %q in owner store", key)
		}
		var blob [devicePublicKeyBlobLength]byte
		copy(blob[:], decoded)
		if deviceCodeFromPublicKeyBlob(blob) != code {
			return fmt.Errorf("device code %q does not match stored public key", code)
		}
		boundAt := entry.BoundAt.UTC()
		if boundAt.IsZero() {
			boundAt = time.Now().UTC()
		}
		lastSeenAt := entry.LastSeenAt.UTC()
		if lastSeenAt.IsZero() {
			lastSeenAt = boundAt
		}
		store.owners[key] = &deviceOwnerRecord{
			publicKey:     blob,
			boundAt:       boundAt,
			lastSeenAt:    lastSeenAt,
			lastPersisted: lastSeenAt,
		}
	}
	return nil
}

// bindOrVerify returns (true, nil) when the device code is unbound or bound to the same key,
// (false, nil) when bound to a different device identity, or (false, err) on fatal new-binding persistence failure.
// Routine lastSeenAt persistence failures for an already-verified owner are non-fatal (returned via warning).
func (store *deviceOwnerStore) bindOrVerify(
	deviceKey string,
	publicKey [devicePublicKeyBlobLength]byte,
	now time.Time,
) (bool, error) {
	owned, _, err := store.bindOrVerifyWithWarning(deviceKey, publicKey, now)
	return owned, err
}

func (store *deviceOwnerStore) bindOrVerifyWithWarning(
	deviceKey string,
	publicKey [devicePublicKeyBlobLength]byte,
	now time.Time,
) (bool, error, error) {
	store.mu.Lock()
	defer store.mu.Unlock()

	nowUTC := now.UTC()
	if existing, bound := store.owners[deviceKey]; bound {
		if existing.publicKey != publicKey {
			return false, nil, nil
		}
		existing.lastSeenAt = nowUTC
		var warning error
		if store.path != "" && nowUTC.Sub(existing.lastPersisted) >= deviceOwnerLastSeenPersistInterval {
			if err := store.persistLocked(); err != nil {
				warning = err
			} else {
				existing.lastPersisted = nowUTC
			}
		}
		return true, warning, nil
	}

	limit := store.maxEntries
	if limit <= 0 {
		limit = maximumDeviceOwnerEntries
	}
	var evictedKey string
	var evictedRecord *deviceOwnerRecord
	if len(store.owners) >= limit {
		oldestKey := ""
		var oldestSeen time.Time
		for key, record := range store.owners {
			if oldestKey == "" || record.lastSeenAt.Before(oldestSeen) {
				oldestKey = key
				oldestSeen = record.lastSeenAt
			}
		}
		if oldestKey != "" {
			evictedKey = oldestKey
			evictedRecord = store.owners[oldestKey]
			delete(store.owners, oldestKey)
		}
	}

	record := &deviceOwnerRecord{
		publicKey:     publicKey,
		boundAt:       nowUTC,
		lastSeenAt:    nowUTC,
		lastPersisted: nowUTC,
	}
	store.owners[deviceKey] = record
	if store.path != "" {
		if err := store.persistLocked(); err != nil {
			delete(store.owners, deviceKey)
			if evictedKey != "" && evictedRecord != nil {
				store.owners[evictedKey] = evictedRecord
			}
			return false, nil, err
		}
	}
	return true, nil, nil
}

func (store *deviceOwnerStore) persistLocked() error {
	directory := filepath.Dir(store.path)
	if err := os.MkdirAll(directory, 0o700); err != nil {
		return fmt.Errorf("create device owner store directory %q: %w", directory, err)
	}
	disk := deviceOwnerDiskFile{
		Version: 1,
		Owners:  make(map[string]deviceOwnerEntry, len(store.owners)),
	}
	for key, record := range store.owners {
		disk.Owners[key] = deviceOwnerEntry{
			PublicKey:  hex.EncodeToString(record.publicKey[:]),
			BoundAt:    record.boundAt,
			LastSeenAt: record.lastSeenAt,
		}
	}
	encoded, err := json.MarshalIndent(disk, "", "  ")
	if err != nil {
		return fmt.Errorf("encode device owner store: %w", err)
	}
	encoded = append(encoded, '\n')

	tempFile, err := os.CreateTemp(directory, ".device-owners-*.tmp")
	if err != nil {
		return fmt.Errorf("create temporary device owner store file: %w", err)
	}
	tempPath := tempFile.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tempPath)
		}
	}()
	if err := tempFile.Chmod(0o600); err != nil {
		_ = tempFile.Close()
		return fmt.Errorf("set permissions on device owner store: %w", err)
	}
	if _, err := tempFile.Write(encoded); err != nil {
		_ = tempFile.Close()
		return fmt.Errorf("write temporary device owner store: %w", err)
	}
	if err := tempFile.Sync(); err != nil {
		_ = tempFile.Close()
		return fmt.Errorf("sync temporary device owner store: %w", err)
	}
	if err := tempFile.Close(); err != nil {
		return fmt.Errorf("close temporary device owner store: %w", err)
	}
	if err := os.Rename(tempPath, store.path); err != nil {
		return fmt.Errorf("replace device owner store %q: %w", store.path, err)
	}
	cleanup = false
	if dirHandle, err := os.Open(directory); err == nil {
		_ = dirHandle.Sync()
		_ = dirHandle.Close()
	}
	return nil
}
