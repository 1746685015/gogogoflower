package dataplane

import (
	"errors"
	"sync"
	"time"
)

const (
	defaultMaximumPacketsPerSecond = 5000
	defaultMaximumBytesPerSecond   = 10 * 1024 * 1024
	defaultPacketBurst             = 1000
	defaultByteBurst               = 2 * 1024 * 1024
	defaultMaximumTrackedRoutes    = 8192
	defaultLimiterIdleTime         = 5 * time.Minute
)

type ServerConfig struct {
	MaximumPacketsPerSecond int
	MaximumBytesPerSecond   int
	PacketBurst             int
	ByteBurst               int
	MaximumTrackedRoutes    int
	LimiterIdleTime         time.Duration
}

type routeBucket struct {
	packetTokens float64
	byteTokens   float64
	lastRefill   time.Time
	lastActivity time.Time
}

type routeRateLimiter struct {
	mutex                   sync.Mutex
	maximumPacketsPerSecond float64
	maximumBytesPerSecond   float64
	packetBurst             float64
	byteBurst               float64
	maximumTrackedRoutes    int
	idleTime                time.Duration
	buckets                 map[[16]byte]*routeBucket
	now                     func() time.Time
}

func normalizeServerConfig(config ServerConfig) (ServerConfig, error) {
	if config.MaximumPacketsPerSecond < 0 || config.MaximumBytesPerSecond < 0 ||
		config.PacketBurst < 0 || config.ByteBurst < 0 || config.MaximumTrackedRoutes < 0 ||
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
		maximumPacketsPerSecond: float64(config.MaximumPacketsPerSecond),
		maximumBytesPerSecond:   float64(config.MaximumBytesPerSecond),
		packetBurst:             float64(config.PacketBurst),
		byteBurst:               float64(config.ByteBurst),
		maximumTrackedRoutes:    config.MaximumTrackedRoutes,
		idleTime:                config.LimiterIdleTime,
		buckets:                 make(map[[16]byte]*routeBucket),
		now:                     time.Now,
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
		bucket = &routeBucket{
			packetTokens: limiter.packetBurst,
			byteTokens:   limiter.byteBurst,
			lastRefill:   now,
			lastActivity: now,
		}
		limiter.buckets[routeID] = bucket
	}

	elapsedSeconds := now.Sub(bucket.lastRefill).Seconds()
	if elapsedSeconds > 0 {
		bucket.packetTokens = minimumFloat(
			limiter.packetBurst,
			bucket.packetTokens+elapsedSeconds*limiter.maximumPacketsPerSecond,
		)
		bucket.byteTokens = minimumFloat(
			limiter.byteBurst,
			bucket.byteTokens+elapsedSeconds*limiter.maximumBytesPerSecond,
		)
		bucket.lastRefill = now
	}
	bucket.lastActivity = now
	if bucket.packetTokens < 1 || bucket.byteTokens < float64(byteCount) {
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

func minimumFloat(left float64, right float64) float64 {
	if left < right {
		return left
	}
	return right
}
