package relay

import (
	"net"
	"testing"
	"time"
)

func TestAdmissionControllerLimitsConnections(t *testing.T) {
	controller := newAdmissionController(Config{
		MaximumConnections:             2,
		MaximumConnectionsPerIP:        1,
		MaximumNewConnectionsPerMinute: 100,
		NewConnectionBurst:             100,
		AuthenticationFailureLimit:     3,
		AuthenticationFailureWindow:    time.Minute,
		AuthenticationBackoff:          time.Second,
	})
	firstAddress := &net.TCPAddr{IP: net.ParseIP("192.0.2.1"), Port: 1000}
	secondAddress := &net.TCPAddr{IP: net.ParseIP("192.0.2.2"), Port: 1001}
	firstKey, accepted := controller.acquire(firstAddress)
	if !accepted {
		t.Fatal("first connection was rejected")
	}
	if _, accepted := controller.acquire(firstAddress); accepted {
		t.Fatal("per-IP connection limit was not enforced")
	}
	secondKey, accepted := controller.acquire(secondAddress)
	if !accepted {
		t.Fatal("second IP connection was rejected")
	}
	if _, accepted := controller.acquire(&net.TCPAddr{IP: net.ParseIP("192.0.2.3"), Port: 1002}); accepted {
		t.Fatal("global connection limit was not enforced")
	}
	controller.release(firstKey)
	if replacementKey, accepted := controller.acquire(firstAddress); !accepted {
		t.Fatal("released connection capacity was not restored")
	} else {
		controller.release(replacementKey)
	}
	controller.release(secondKey)
}

func TestAdmissionControllerAppliesExponentialAuthenticationBackoff(t *testing.T) {
	controller := newAdmissionController(Config{
		MaximumConnections:             2,
		MaximumConnectionsPerIP:        2,
		MaximumNewConnectionsPerMinute: 100,
		NewConnectionBurst:             100,
		AuthenticationFailureLimit:     2,
		AuthenticationFailureWindow:    time.Minute,
		AuthenticationBackoff:          time.Second,
	})
	currentTime := time.Unix(1000, 0)
	controller.now = func() time.Time { return currentTime }
	addressKey := "192.0.2.10"

	controller.recordAuthenticationFailure(addressKey)
	if allowed, _ := controller.authenticationAllowed(addressKey); !allowed {
		t.Fatal("a single failure triggered backoff too early")
	}
	controller.recordAuthenticationFailure(addressKey)
	if allowed, remaining := controller.authenticationAllowed(addressKey); allowed || remaining != time.Second {
		t.Fatalf("first backoff = (%v, %v), want (false, 1s)", allowed, remaining)
	}
	currentTime = currentTime.Add(time.Second)
	controller.recordAuthenticationFailure(addressKey)
	controller.recordAuthenticationFailure(addressKey)
	if allowed, remaining := controller.authenticationAllowed(addressKey); allowed || remaining != 2*time.Second {
		t.Fatalf("second backoff = (%v, %v), want (false, 2s)", allowed, remaining)
	}
	controller.recordAuthenticationSuccess(addressKey)
	if allowed, _ := controller.authenticationAllowed(addressKey); !allowed {
		t.Fatal("successful authentication did not clear backoff")
	}
}

func TestAdmissionControllerBoundsFailureTracking(t *testing.T) {
	controller := newAdmissionController(Config{
		MaximumConnections:             2,
		MaximumConnectionsPerIP:        2,
		MaximumNewConnectionsPerMinute: 100,
		NewConnectionBurst:             100,
		AuthenticationFailureLimit:     3,
		AuthenticationFailureWindow:    time.Minute,
		AuthenticationBackoff:          time.Second,
	})
	currentTime := time.Unix(2000, 0)
	controller.now = func() time.Time { return currentTime }
	for index := 0; index < 20; index++ {
		controller.recordAuthenticationFailure(string(rune('a' + index)))
		currentTime = currentTime.Add(time.Millisecond)
	}
	if len(controller.authenticationFailures) > controller.maximumFailureEntries {
		t.Fatalf(
			"failure tracking entries = %d, maximum = %d",
			len(controller.authenticationFailures),
			controller.maximumFailureEntries,
		)
	}
}

func TestAdmissionControllerLimitsNewConnectionRate(t *testing.T) {
	controller := newAdmissionController(Config{
		MaximumConnections:             10,
		MaximumConnectionsPerIP:        10,
		MaximumNewConnectionsPerMinute: 2,
		NewConnectionBurst:             2,
		AuthenticationFailureLimit:     3,
		AuthenticationFailureWindow:    time.Minute,
		AuthenticationBackoff:          time.Second,
	})
	currentTime := time.Unix(3000, 0)
	controller.now = func() time.Time { return currentTime }
	address := &net.TCPAddr{IP: net.ParseIP("192.0.2.30"), Port: 1000}
	for attempt := 0; attempt < 2; attempt++ {
		addressKey, accepted := controller.acquire(address)
		if !accepted {
			t.Fatalf("connection %d was rejected before the burst was exhausted", attempt)
		}
		controller.release(addressKey)
	}
	if _, accepted := controller.acquire(address); accepted {
		t.Fatal("new connection rate limit was not enforced")
	}
	currentTime = currentTime.Add(30 * time.Second)
	if addressKey, accepted := controller.acquire(address); !accepted {
		t.Fatal("refilled new connection token was rejected")
	} else {
		controller.release(addressKey)
	}
}

func TestAdmissionControllerLimitsSessionsPerIP(t *testing.T) {
	controller := newAdmissionController(Config{
		MaximumConnections:             10,
		MaximumConnectionsPerIP:        10,
		MaximumSessionsPerIP:           2,
		MaximumNewConnectionsPerMinute: 100,
		NewConnectionBurst:             100,
		AuthenticationFailureLimit:     3,
		AuthenticationFailureWindow:    time.Minute,
		AuthenticationBackoff:          time.Second,
	})
	addressKey := "192.0.2.40"
	if !controller.acquireSession(addressKey) || !controller.acquireSession(addressKey) {
		t.Fatal("session capacity was rejected before reaching the per-IP limit")
	}
	if controller.acquireSession(addressKey) {
		t.Fatal("per-IP session limit was not enforced")
	}
	if !controller.acquireSession("192.0.2.41") {
		t.Fatal("one IP address consumed another IP address's session capacity")
	}
	controller.releaseSession(addressKey)
	if !controller.acquireSession(addressKey) {
		t.Fatal("released per-IP session capacity was not restored")
	}
}
