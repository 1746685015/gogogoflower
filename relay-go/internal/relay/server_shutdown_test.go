package relay

import (
	"context"
	"errors"
	"net"
	"testing"
	"time"
)

func TestListenerCloseStopsIdleEndpoint(t *testing.T) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	server, err := NewServer(Config{
		Address: listener.Addr().String(), MaximumPayload: testMaximumPayload, PairTimeout: time.Minute,
		IdleTimeout: time.Minute, WriteTimeout: time.Second,
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- server.Serve(ctx, listener) }()
	connection := dialTestEndpoint(t, listener.Addr().String())
	defer connection.Close()
	sendTestHello(t, connection, "client")
	if err := listener.Close(); err != nil {
		t.Fatal(err)
	}
	select {
	case err := <-done:
		if !errors.Is(err, net.ErrClosed) {
			t.Fatalf("Serve() after listener close = %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("serve did not close its idle endpoint after the listener failed")
	}
	if server.Ready() || server.Statistics().ActiveConnections != 0 {
		t.Fatal("relay stayed ready or retained an admitted endpoint after exit")
	}
}
