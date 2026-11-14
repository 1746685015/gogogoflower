package dataplane

import (
	"net"
	"testing"
	"time"
)

func TestLeaseRenewalRequiresActiveUnexpiredRoute(t *testing.T) {
	now := time.Unix(100, 0)
	registry := NewRegistry()
	registry.now = func() time.Time { return now }
	server, client, err := registry.Create(time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, renewed := registry.Renew(server.RouteID, time.Minute); renewed {
		t.Fatal("pending route renewed")
	}
	for index, credential := range []BindingCredential{server, client} {
		_, err := registry.Bind(mustDecode(t, mustHello(t, credential, 1)),
			&net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 41001 + index})
		if err != nil {
			t.Fatal(err)
		}
	}
	if _, _, renewed := registry.Renew(server.RouteID, time.Minute); renewed {
		t.Fatal("route renewed before half its lease elapsed")
	}
	now = now.Add(31 * time.Second)
	generation, expiration, renewed := registry.Renew(server.RouteID, time.Minute)
	if !renewed || generation != server.Generation || expiration != 191 {
		t.Fatalf("renewed lease = %d, %d, %v", generation, expiration, renewed)
	}
	now = time.Unix(161, 0)
	if _, exists := registry.State(server.RouteID); !exists {
		t.Fatal("route did not survive its original expiration")
	}
	now = time.Unix(191, 0)
	if _, _, renewed := registry.Renew(server.RouteID, time.Minute); renewed {
		t.Fatal("expired route resurrected")
	}
	registry.Revoke(server.RouteID)
	if _, _, renewed := registry.Renew(server.RouteID, time.Minute); renewed {
		t.Fatal("revoked route resurrected")
	}
}
