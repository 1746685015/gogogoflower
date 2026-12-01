package relay

import (
	"net"
	"strings"
	"sync"
	"time"
)

type authenticationFailureState struct {
	windowStarted time.Time
	failureCount  int
	penaltyLevel  uint
	blockedUntil  time.Time
	lastActivity  time.Time
}

type connectionRateState struct {
	tokens       float64
	lastRefill   time.Time
	lastActivity time.Time
}

type admissionController struct {
	mutex                   sync.Mutex
	maximumConnections      int
	maximumConnectionsByIP  int
	maximumSessionsByIP     int
	newConnectionsPerMinute float64
	connectionBurst         float64
	failureLimit            int
	failureWindow           time.Duration
	baseBackoff             time.Duration
	activeConnections       int
	activeConnectionsByIP   map[string]int
	activeSessionsByIP      map[string]int
	connectionRates         map[string]*connectionRateState
	authenticationFailures  map[string]*authenticationFailureState
	maximumFailureEntries   int
	maximumRateEntries      int
	lastFailurePrune        time.Time
	lastRatePrune           time.Time
	now                     func() time.Time
}

func newAdmissionController(config Config) *admissionController {
	return &admissionController{
		maximumConnections:      config.MaximumConnections,
		maximumConnectionsByIP:  config.MaximumConnectionsPerIP,
		maximumSessionsByIP:     config.MaximumSessionsPerIP,
		newConnectionsPerMinute: float64(config.MaximumNewConnectionsPerMinute),
		connectionBurst:         float64(config.NewConnectionBurst),
		failureLimit:            config.AuthenticationFailureLimit,
		failureWindow:           config.AuthenticationFailureWindow,
		baseBackoff:             config.AuthenticationBackoff,
		activeConnectionsByIP:   make(map[string]int),
		activeSessionsByIP:      make(map[string]int),
		connectionRates:         make(map[string]*connectionRateState),
		authenticationFailures:  make(map[string]*authenticationFailureState),
		maximumFailureEntries:   config.MaximumConnections * 4,
		maximumRateEntries:      config.MaximumConnections * 4,
		now:                     time.Now,
	}
}

func (controller *admissionController) acquireSession(addressKey string) bool {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	if controller.activeSessionsByIP[addressKey] >= controller.maximumSessionsByIP {
		return false
	}
	controller.activeSessionsByIP[addressKey]++
	return true
}

func (controller *admissionController) releaseSession(addressKey string) {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	currentCount := controller.activeSessionsByIP[addressKey]
	if currentCount <= 1 {
		delete(controller.activeSessionsByIP, addressKey)
		return
	}
	controller.activeSessionsByIP[addressKey] = currentCount - 1
}

func (controller *admissionController) acquire(address net.Addr) (string, bool) {
	addressKey := remoteAddressKey(address)
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	if controller.activeConnections >= controller.maximumConnections ||
		controller.activeConnectionsByIP[addressKey] >= controller.maximumConnectionsByIP {
		return addressKey, false
	}
	if !controller.allowNewConnection(addressKey, controller.now()) {
		return addressKey, false
	}
	controller.activeConnections++
	controller.activeConnectionsByIP[addressKey]++
	return addressKey, true
}

func (controller *admissionController) allowNewConnection(addressKey string, now time.Time) bool {
	state := controller.connectionRates[addressKey]
	if state == nil {
		if len(controller.connectionRates) >= controller.maximumRateEntries ||
			now.Sub(controller.lastRatePrune) >= controller.failureWindow {
			controller.pruneConnectionRates(now)
		}
		state = &connectionRateState{
			tokens:       controller.connectionBurst,
			lastRefill:   now,
			lastActivity: now,
		}
		controller.connectionRates[addressKey] = state
	}

	elapsedMinutes := now.Sub(state.lastRefill).Minutes()
	if elapsedMinutes > 0 {
		state.tokens = minimumAdmissionFloat(
			controller.connectionBurst,
			state.tokens+elapsedMinutes*controller.newConnectionsPerMinute,
		)
		state.lastRefill = now
	}
	state.lastActivity = now
	if state.tokens < 1 {
		return false
	}
	state.tokens--
	return true
}

func (controller *admissionController) pruneConnectionRates(now time.Time) {
	controller.lastRatePrune = now
	for addressKey, state := range controller.connectionRates {
		if now.Sub(state.lastActivity) > controller.failureWindow*2 {
			delete(controller.connectionRates, addressKey)
		}
	}
	if len(controller.connectionRates) < controller.maximumRateEntries {
		return
	}
	// Evict the oldest tracked rate entry so a flood of distinct source IPs
	// cannot permanently lock out unseen legitimate endpoints.
	oldestKey := ""
	var oldestActivity time.Time
	for addressKey, state := range controller.connectionRates {
		if oldestKey == "" || state.lastActivity.Before(oldestActivity) {
			oldestKey = addressKey
			oldestActivity = state.lastActivity
		}
	}
	if oldestKey != "" {
		delete(controller.connectionRates, oldestKey)
	}
}

func (controller *admissionController) release(addressKey string) {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	if controller.activeConnections > 0 {
		controller.activeConnections--
	}
	currentCount := controller.activeConnectionsByIP[addressKey]
	if currentCount <= 1 {
		delete(controller.activeConnectionsByIP, addressKey)
	} else {
		controller.activeConnectionsByIP[addressKey] = currentCount - 1
	}
}

func (controller *admissionController) authenticationAllowed(addressKey string) (bool, time.Duration) {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	state := controller.authenticationFailures[addressKey]
	if state == nil {
		return true, 0
	}
	now := controller.now()
	if now.Before(state.blockedUntil) {
		return false, state.blockedUntil.Sub(now)
	}
	if now.Sub(state.lastActivity) > controller.failureWindow*2 {
		delete(controller.authenticationFailures, addressKey)
	}
	return true, 0
}

func (controller *admissionController) recordAuthenticationFailure(addressKey string) {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()

	now := controller.now()
	controller.pruneAuthenticationFailures(now)
	state := controller.authenticationFailures[addressKey]
	if state == nil {
		state = &authenticationFailureState{windowStarted: now}
		controller.authenticationFailures[addressKey] = state
	}
	if now.Sub(state.windowStarted) > controller.failureWindow {
		state.windowStarted = now
		state.failureCount = 0
		if state.penaltyLevel > 0 && !now.Before(state.blockedUntil) {
			state.penaltyLevel--
		}
	}
	state.failureCount++
	state.lastActivity = now
	if state.failureCount < controller.failureLimit {
		return
	}

	state.failureCount = 0
	state.windowStarted = now
	if state.penaltyLevel < 6 {
		state.penaltyLevel++
	}
	backoff := controller.baseBackoff * time.Duration(1<<(state.penaltyLevel-1))
	state.blockedUntil = now.Add(backoff)
}

func (controller *admissionController) pruneAuthenticationFailures(now time.Time) {
	shouldPrune := len(controller.authenticationFailures) >= controller.maximumFailureEntries ||
		now.Sub(controller.lastFailurePrune) >= controller.failureWindow
	if !shouldPrune {
		return
	}
	controller.lastFailurePrune = now
	for addressKey, state := range controller.authenticationFailures {
		if !now.Before(state.blockedUntil) && now.Sub(state.lastActivity) > controller.failureWindow*2 {
			delete(controller.authenticationFailures, addressKey)
		}
	}
	if len(controller.authenticationFailures) < controller.maximumFailureEntries {
		return
	}

	oldestKey := ""
	var oldestActivity time.Time
	for addressKey, state := range controller.authenticationFailures {
		if oldestKey == "" || state.lastActivity.Before(oldestActivity) {
			oldestKey = addressKey
			oldestActivity = state.lastActivity
		}
	}
	if oldestKey != "" {
		delete(controller.authenticationFailures, oldestKey)
	}
}

func (controller *admissionController) recordAuthenticationSuccess(addressKey string) {
	controller.mutex.Lock()
	defer controller.mutex.Unlock()
	delete(controller.authenticationFailures, addressKey)
}

func remoteAddressKey(address net.Addr) string {
	if address == nil {
		return "unknown"
	}
	host, _, err := net.SplitHostPort(address.String())
	if err != nil {
		return strings.ToLower(address.Network())
	}
	if ipAddress := net.ParseIP(host); ipAddress != nil {
		if ipv4 := ipAddress.To4(); ipv4 != nil {
			return ipv4.String()
		}
		if len(ipAddress) == net.IPv6len && !ipAddress.IsLoopback() {
			return ipAddress.Mask(net.CIDRMask(64, 128)).String() + "/64"
		}
		return ipAddress.String()
	}
	return strings.ToLower(host)
}

func minimumAdmissionFloat(left float64, right float64) float64 {
	if left < right {
		return left
	}
	return right
}
