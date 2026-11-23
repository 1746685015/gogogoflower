package main

import (
	"context"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/relay"
)

func TestHealthAddressIsOptInAndLoopbackOnly(t *testing.T) {
	if address, err := parseHealthAddress(""); address != nil || err != nil {
		t.Fatalf("disabled health address = %v, %v", address, err)
	}
	for _, input := range []string{"127.0.0.1:0", "[::1]:50034"} {
		if address, err := parseHealthAddress(input); err != nil || !address.IP.IsLoopback() {
			t.Fatalf("loopback health address %q rejected: %v", input, err)
		}
	}
	for _, input := range []string{"0.0.0.0:50034", "[::]:50034", "192.0.2.1:50034", "localhost:50034", "127.0.0.1:https"} {
		if _, err := parseHealthAddress(input); err == nil {
			t.Fatalf("invalid health address %q accepted", input)
		}
	}
}

func TestHealthReportsActualListenerReadiness(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	control, err := relay.NewServer(relay.Config{
		Address: "127.0.0.1:0", MaximumPayload: 64 * 1024, PairTimeout: time.Second,
		IdleTimeout: time.Second, WriteTimeout: time.Second,
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	data, err := dataplane.NewServer(dataplane.NewRegistry(), nil)
	if err != nil {
		t.Fatal(err)
	}
	handler := newHealthHandler(ctx, control, data)
	request := func(path string) *httptest.ResponseRecorder {
		response := httptest.NewRecorder()
		handler.ServeHTTP(response, httptest.NewRequest(http.MethodGet, path, nil))
		return response
	}
	if response := request("/livez"); response.Code != http.StatusOK {
		t.Fatalf("liveness before listener start = %d", response.Code)
	}
	if response := request("/readyz"); response.Code != http.StatusServiceUnavailable {
		t.Fatalf("readiness before listener start = %d", response.Code)
	}

	controlDone := make(chan error, 1)
	go func() { controlDone <- control.ListenAndServe(ctx) }()
	defer waitForHealthTestServer(t, cancel, controlDone)
	deadline := time.Now().Add(2 * time.Second)
	for !control.Ready() {
		if time.Now().After(deadline) {
			t.Fatal("control listener did not become ready")
		}
		time.Sleep(time.Millisecond)
	}
	response := request("/readyz")
	var readiness planeReadiness
	if err := json.Unmarshal(response.Body.Bytes(), &readiness); err != nil {
		t.Fatal(err)
	}
	if response.Code != http.StatusServiceUnavailable || !readiness.ControlReady || readiness.DataReady {
		t.Fatalf("readiness without UDP = %d %+v", response.Code, readiness)
	}

	udp, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	dataDone := make(chan error, 1)
	go func() { dataDone <- data.Serve(ctx, udp) }()
	defer waitForHealthTestServer(t, cancel, dataDone)
	deadline = time.Now().Add(2 * time.Second)
	for response = request("/readyz"); response.Code != http.StatusOK; response = request("/readyz") {
		if time.Now().After(deadline) {
			t.Fatalf("readiness with TCP and UDP = %d", response.Code)
		}
		time.Sleep(time.Millisecond)
	}
	response = request("/stats")
	var statistics healthStatistics
	if err := json.Unmarshal(response.Body.Bytes(), &statistics); err != nil {
		t.Fatal(err)
	}
	if response.Code != http.StatusOK || !statistics.ControlReady || !statistics.DataReady || statistics.Data.TrackedRoutes != 0 {
		t.Fatalf("statistics after start = %d %+v", response.Code, statistics)
	}
	cancel()
	if response := request("/readyz"); response.Code != http.StatusServiceUnavailable {
		t.Fatalf("readiness after cancellation = %d", response.Code)
	}
}

func waitForHealthTestServer(t *testing.T, cancel context.CancelFunc, done <-chan error) {
	t.Helper()
	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Errorf("listener exit error: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Error("listener did not stop after cancellation")
	}
}
