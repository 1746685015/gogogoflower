package dataplane

import (
	"errors"
	"sync"
	"time"
)

const (
	defaultMaximumPacketsPerSecond = 20_000
	defaultMaximumBytesPerSecond   = 20 * 1024 * 1024
	defaultPacketBurst             = 4000
	defaultByteBurst               = 4 * 1024 * 1024
	DefaultGlobalPacketsPerSecond  = 50_000
	DefaultGlobalBytesPerSecond    = 40 * 1024 * 1024
	DefaultGlobalPacketBurst       = 10_000
	DefaultGlobalByteBurst         = 8 * 1024 * 1024
	defaultMaximumTrackedRoutes    = 8192
	defaultLimiterIdleTime         = 5 * time.Minute
)

type ServerConfig struct {
	MaximumPacketsPerSecond int
	MaximumBytesPerSecond   int
	PacketBurst             int
	ByteBurst               int
	GlobalPacketsPerSecond  int
	GlobalBytesPerSecond    int
	GlobalPacketBurst       int
	GlobalByteBurst         int
	MaximumTrackedRoutes    int
	LimiterIdleTime         time.Duration
}

type packetByteBudget struct {
	packetsPerSecond float64
	bytesPerSecond   float64
	packetBurst      float64
	byteBurst        float64
}

type tokenBucket struct {
	packetTokens float64
	byteTokens   float64
	lastRefill   time.Time
}

type routeBucket struct {
	tokenBucket
	lastActivity time.Time
}

type routeRateLimiter struct {
	mutex                sync.Mutex
	budget               packetByteBudget
	maximumTrackedRoutes int
	idleTime             time.Duration
	buckets              map[[16]byte]*routeBucket
	now                  func() time.Time
}

type globalRateLimiter struct {
	mutex  sync.Mutex
	budget packetByteBudget
	bucket tokenBucket
	now    func() time.Time
}

func normalizeServerConfig(config ServerConfig) (ServerConfig, error) {
	if config.MaximumPacketsPerSecond < 0 || config.MaximumBytesPerSecond < 0 ||
		config.PacketBurst < 0 || config.ByteBurst < 0 || config.MaximumTrackedRoutes < 0 ||
		config.GlobalPacketsPerSecond < 0 || config.GlobalBytesPerSecond < 0 ||
		config.GlobalPacketBurst < 0 || config.GlobalByteBurst < 0 ||
		config.LimiterIdleTime < 0 {
		return ServerConfig{}, errors.New("data plane rate limits must not be negative")
	}
	if config.MaximumPacketsPerSecond == 0 {
		config.MaximumPacketsPerSecond = defaultMaximumPacketsPerSecond
	}
	if config.MaximumBytesPerSecond == 0 {
		config.MaximumBytesPerSecond = defaultMaximumBytesPerSecond
	}
	if config.PacketBurst == 0 {
		config.PacketBurst = defaultPacketBurst
	}
	if config.ByteBurst == 0 {
		config.ByteBurst = defaultByteBurst
	}
	if config.GlobalPacketsPerSecond == 0 {
		config.GlobalPacketsPerSecond = DefaultGlobalPacketsPerSecond
	}
	if config.GlobalBytesPerSecond == 0 {
		config.GlobalBytesPerSecond = DefaultGlobalBytesPerSecond
	}
	if config.GlobalPacketBurst == 0 {
		config.GlobalPacketBurst = DefaultGlobalPacketBurst
	}
	if config.GlobalByteBurst == 0 {
		config.GlobalByteBurst = DefaultGlobalByteBurst
	}
	if config.MaximumTrackedRoutes == 0 {
		config.MaximumTrackedRoutes = defaultMaximumTrackedRoutes
	}
	if config.LimiterIdleTime == 0 {
		config.LimiterIdleTime = defaultLimiterIdleTime
	}
	return config, nil
}

func newRouteRateLimiter(config ServerConfig) *routeRateLimiter {
	return &routeRateLimiter{
		budget: packetByteBudget{
			packetsPerSecond: float64(config.MaximumPacketsPerSecond),
			bytesPerSecond:   float64(config.MaximumBytesPerSecond),
			packetBurst:      float64(config.PacketBurst),
			byteBurst:        float64(config.ByteBurst),
		},
		maximumTrackedRoutes: config.MaximumTrackedRoutes,
		idleTime:             config.LimiterIdleTime,
		buckets:              make(map[[16]byte]*routeBucket),
		now:                  time.Now,
	}
}

func newGlobalRateLimiter(config ServerConfig) *globalRateLimiter {
	return &globalRateLimiter{
		budget: packetByteBudget{
			packetsPerSecond: float64(config.GlobalPacketsPerSecond),
			bytesPerSecond:   float64(config.GlobalBytesPerSecond),
			packetBurst:      float64(config.GlobalPacketBurst),
			byteBurst:        float64(config.GlobalByteBurst),
		},
		now: time.Now,
	}
}

func (limiter *routeRateLimiter) allow(routeID [16]byte, byteCount int) bool {
	if routeID == [16]byte{} || byteCount <= 0 {
		return false
	}
	limiter.mutex.Lock()
	defer limiter.mutex.Unlock()

	now := limiter.now()
	bucket := limiter.buckets[routeID]
	if bucket == nil {
		limiter.prune(now)
		if len(limiter.buckets) >= limiter.maximumTrackedRoutes {
			return false
		}
		bucket = &routeBucket{tokenBucket: limiter.budget.fullBucket(now)}
		limiter.buckets[routeID] = bucket
	}
	bucket.lastActivity = now
	return limiter.budget.allow(&bucket.tokenBucket, now, byteCount)
}

func (limiter *routeRateLimiter) delete(routeID [16]byte) {
	limiter.mutex.Lock()
	defer limiter.mutex.Unlock()
	delete(limiter.buckets, routeID)
}

func (limiter *globalRateLimiter) allow(byteCount int) bool {
	limiter.mutex.Lock()
	defer limiter.mutex.Unlock()
	now := limiter.now()
	if limiter.bucket.lastRefill.IsZero() {
		limiter.bucket = limiter.budget.fullBucket(now)
	}
	return limiter.budget.allow(&limiter.bucket, now, byteCount)
}

func (budget packetByteBudget) fullBucket(now time.Time) tokenBucket {
	return tokenBucket{packetTokens: budget.packetBurst, byteTokens: budget.byteBurst, lastRefill: now}
}

func (budget packetByteBudget) allow(bucket *tokenBucket, now time.Time, byteCount int) bool {
	elapsedSeconds := now.Sub(bucket.lastRefill).Seconds()
	if elapsedSeconds > 0 {
		bucket.packetTokens = min(
			budget.packetBurst,
			bucket.packetTokens+elapsedSeconds*budget.packetsPerSecond,
		)
		bucket.byteTokens = min(
			budget.byteBurst,
			bucket.byteTokens+elapsedSeconds*budget.bytesPerSecond,
		)
		bucket.lastRefill = now
	}
	if byteCount <= 0 || bucket.packetTokens < 1 || bucket.byteTokens < float64(byteCount) {
		return false
	}
	bucket.packetTokens--
	bucket.byteTokens -= float64(byteCount)
	return true
}

func (limiter *routeRateLimiter) prune(now time.Time) {
	for routeID, bucket := range limiter.buckets {
		if now.Sub(bucket.lastActivity) > limiter.idleTime {
			delete(limiter.buckets, routeID)
		}
	}
}
