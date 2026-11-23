package dataplane

import (
	"testing"
	"time"
)

func TestRouteRateLimiterEnforcesPacketAndByteBudgets(t *testing.T) {
	limiter := newRouteRateLimiter(ServerConfig{
		MaximumPacketsPerSecond: 2,
		MaximumBytesPerSecond:   100,
		PacketBurst:             2,
		ByteBurst:               100,
		MaximumTrackedRoutes:    2,
		LimiterIdleTime:         time.Minute,
	})
	currentTime := time.Unix(1000, 0)
	limiter.now = func() time.Time { return currentTime }
	routeID := [16]byte{1}
	if !limiter.allow(routeID, 40) || !limiter.allow(routeID, 60) {
		t.Fatal("initial route burst was rejected")
	}
	if limiter.allow(routeID, 1) {
		t.Fatal("exhausted packet and byte budget was accepted")
	}
	currentTime = currentTime.Add(500 * time.Millisecond)
	if !limiter.allow(routeID, 50) {
		t.Fatal("refilled route budget was rejected")
	}
	if limiter.allow(routeID, 51) {
		t.Fatal("byte budget allowed an oversized packet")
	}
}

func TestRouteRateLimiterIsolatesAndBoundsRoutes(t *testing.T) {
	limiter := newRouteRateLimiter(ServerConfig{
		MaximumPacketsPerSecond: 1,
		MaximumBytesPerSecond:   100,
		PacketBurst:             1,
		ByteBurst:               100,
		MaximumTrackedRoutes:    2,
		LimiterIdleTime:         time.Second,
	})
	currentTime := time.Unix(2000, 0)
	limiter.now = func() time.Time { return currentTime }
	if !limiter.allow([16]byte{1}, 10) || !limiter.allow([16]byte{2}, 10) {
		t.Fatal("independent route budgets were rejected")
	}
	if limiter.allow([16]byte{3}, 10) {
		t.Fatal("tracked route bound was not enforced")
	}
	currentTime = currentTime.Add(2 * time.Second)
	if !limiter.allow([16]byte{3}, 10) {
		t.Fatal("idle route buckets were not pruned")
	}
}

func TestGlobalRateLimiterEnforcesPacketAndByteBudgets(t *testing.T) {
	limiter := newGlobalRateLimiter(ServerConfig{
		GlobalPacketsPerSecond: 2,
		GlobalBytesPerSecond:   10,
		GlobalPacketBurst:      2,
		GlobalByteBurst:        10,
	})
	currentTime := time.Unix(3000, 0)
	limiter.now = func() time.Time { return currentTime }
	if !limiter.allow(6) || limiter.allow(5) || !limiter.allow(4) {
		t.Fatal("aggregate byte limit did not retain the unused packet token")
	}
	currentTime = currentTime.Add(500 * time.Millisecond)
	if !limiter.allow(1) || limiter.allow(1) {
		t.Fatal("aggregate packet limit did not apply with byte tokens still available")
	}
	currentTime = currentTime.Add(time.Second)
	if !limiter.allow(10) {
		t.Fatal("aggregate burst did not refill")
	}
}
