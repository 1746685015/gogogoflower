package dataplane

import (
	"context"
	"errors"
	"io"
	"log"
	"net"
	"sync/atomic"
	"time"
)

const (
	udpReceiveBufferSize    = 4096
	expiredRouteSweepPeriod = 30 * time.Second
)

type Statistics struct {
	Received          uint64 `json:"received_packets_total"`
	Bound             uint64 `json:"authenticated_bind_packets_total"`
	Forwarded         uint64 `json:"forwarded_packets_total"`
	Dropped           uint64 `json:"dropped_packets_total"`
	RateLimited       uint64 `json:"rate_limited_packets_total"`
	GlobalRateLimited uint64 `json:"global_rate_limited_packets_total"`
	TrackedRoutes     int    `json:"tracked_routes"`
}

type Server struct {
	registry          *Registry
	logger            *log.Logger
	serving           atomic.Bool
	received          atomic.Uint64
	bound             atomic.Uint64
	forwarded         atomic.Uint64
	dropped           atomic.Uint64
	rateLimited       atomic.Uint64
	rateLimiter       *routeRateLimiter
	rebindLimiter     *routeRateLimiter
	globalRateLimited atomic.Uint64
	globalLimiter     *globalRateLimiter
}

func NewServer(registry *Registry, logger *log.Logger) (*Server, error) {
	return NewServerWithConfig(registry, logger, ServerConfig{})
}

func NewServerWithConfig(registry *Registry, logger *log.Logger, config ServerConfig) (*Server, error) {
	if registry == nil {
		return nil, errors.New("data plane route registry is required")
	}
	normalizedConfig, err := normalizeServerConfig(config)
	if err != nil {
		return nil, err
	}
	if logger == nil {
		logger = log.New(io.Discard, "", 0)
	}
	rebindConfig := ServerConfig{
		MaximumPacketsPerSecond: 4,
		MaximumBytesPerSecond:   8192,
		PacketBurst:             8,
		ByteBurst:               8192,
		MaximumTrackedRoutes:    normalizedConfig.MaximumTrackedRoutes,
		LimiterIdleTime:         normalizedConfig.LimiterIdleTime,
	}
	server := &Server{
		registry:      registry,
		logger:        logger,
		rateLimiter:   newRouteRateLimiter(normalizedConfig),
		rebindLimiter: newRouteRateLimiter(rebindConfig),
		globalLimiter: newGlobalRateLimiter(normalizedConfig),
	}
	registry.setOnRemove(func(routeID [16]byte) {
		server.rateLimiter.delete(routeID)
		server.rebindLimiter.delete(routeID)
	})
	return server, nil
}

func (server *Server) Serve(ctx context.Context, connection *net.UDPConn) error {
	if connection == nil {
		return errors.New("data plane UDP connection is required")
	}
	stopContextClose := context.AfterFunc(ctx, func() {
		_ = connection.Close()
	})
	sweepDone := make(chan struct{})
	go func() {
		defer close(sweepDone)
		ticker := time.NewTicker(expiredRouteSweepPeriod)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				server.registry.RemoveExpired()
			}
		}
	}()
	server.serving.Store(true)
	defer func() {
		server.serving.Store(false)
		if stopContextClose() {
			_ = connection.Close()
		}
		<-sweepDone
	}()

	server.logger.Printf("data plane listening on %s", connection.LocalAddr())
	buffer := make([]byte, udpReceiveBufferSize)
	consecutiveErrors := 0
	for {
		read, source, err := connection.ReadFromUDP(buffer)
		if err != nil {
			if ctx.Err() != nil || errors.Is(err, net.ErrClosed) {
				return nil
			}
			// Transient UDP errors (ICMP Port Unreachable / oversized datagrams) must
			// never terminate the shared dataplane for all active sessions.
			server.dropped.Add(1)
			consecutiveErrors++
			if consecutiveErrors == 1 || consecutiveErrors%100 == 0 {
				server.logger.Printf("transient UDP read error (continuing): %v", err)
			}
			if consecutiveErrors >= 100 {
				timer := time.NewTimer(5 * time.Millisecond)
				select {
				case <-ctx.Done():
					timer.Stop()
					return nil
				case <-timer.C:
				}
			}
			continue
		}
		consecutiveErrors = 0
		server.received.Add(1)
		if read > MaximumDatagramSize {
			server.dropped.Add(1)
			continue
		}
		server.handlePacket(connection, source, buffer[:read])
	}
}

func (server *Server) Ready() bool {
	return server.serving.Load()
}

func (server *Server) Statistics() Statistics {
	server.registry.mutex.Lock()
	trackedRoutes := len(server.registry.routes)
	server.registry.mutex.Unlock()
	return Statistics{
		Received:          server.received.Load(),
		Bound:             server.bound.Load(),
		Forwarded:         server.forwarded.Load(),
		Dropped:           server.dropped.Load(),
		RateLimited:       server.rateLimited.Load(),
		GlobalRateLimited: server.globalRateLimited.Load(),
		TrackedRoutes:     trackedRoutes,
	}
}

func (server *Server) handlePacket(connection *net.UDPConn, source *net.UDPAddr, packet []byte) {
	envelope, err := DecodeHeader(packet)
	if err != nil {
		server.dropped.Add(1)
		return
	}
	switch envelope.Type {
	case TypeDataHello:
		state, err := server.registry.Bind(envelope, source)
		if errors.Is(err, ErrAddressMismatch) {
			if server.rebindLimiter.allow(envelope.RouteID, len(packet)) {
				if challenge, challengeErr := server.registry.BeginRebind(envelope, source); challengeErr == nil {
					_, _ = connection.WriteToUDP(challenge, source)
				}
			}
			server.dropped.Add(1)
			return
		}
		if err != nil {
			server.dropped.Add(1)
			return
		}
		if !server.rateLimiter.allow(envelope.RouteID, len(packet)) {
			server.rateLimited.Add(1)
			server.dropped.Add(1)
			return
		}
		server.bound.Add(1)
		if state == ActiveRouteState {
			server.sendReady(connection, envelope.RouteID, envelope.Sequence)
		}
	case TypeRebindProof:
		err := server.registry.CompleteRebindWithGate(envelope, source, func() bool {
			return server.rebindLimiter.allow(envelope.RouteID, len(packet))
		})
		if err != nil {
			if errors.Is(err, ErrRebindRateLimited) {
				server.rateLimited.Add(1)
			}
			server.dropped.Add(1)
			return
		}
		server.bound.Add(1)
		server.sendReady(connection, envelope.RouteID, envelope.Sequence)
	case TypeData, TypeKeyUpdate, TypeKeyUpdateAck:
		peer, err := server.registry.Peer(envelope, source)
		if err != nil {
			server.dropped.Add(1)
			return
		}
		if !server.rateLimiter.allow(envelope.RouteID, len(packet)) {
			server.rateLimited.Add(1)
			server.dropped.Add(1)
			return
		}
		// Relay cannot independently authenticate an opaque key message, so all
		// peer-forwarded packets share the same aggregate budget.
		if !server.globalLimiter.allow(len(packet)) {
			server.globalRateLimited.Add(1)
			server.dropped.Add(1)
			return
		}
		if _, err := connection.WriteToUDP(packet, peer); err != nil {
			server.dropped.Add(1)
			return
		}
		server.forwarded.Add(1)
	default:
		server.dropped.Add(1)
	}
}

func (server *Server) sendReady(connection *net.UDPConn, routeID [16]byte, sequence uint64) {
	targets, err := server.registry.ReadyTargets(routeID)
	if err != nil {
		server.dropped.Add(1)
		return
	}
	for _, target := range targets {
		packet, err := BuildReady(target.Credential, sequence)
		if err != nil {
			server.dropped.Add(1)
			continue
		}
		if _, err := connection.WriteToUDP(packet, target.Address); err != nil {
			server.dropped.Add(1)
		}
	}
}
