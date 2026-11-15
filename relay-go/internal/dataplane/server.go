package dataplane

import (
	"context"
	"errors"
	"io"
	"log"
	"net"
	"sync/atomic"
)

type Statistics struct {
	Received    uint64
	Bound       uint64
	Forwarded   uint64
	Dropped     uint64
	RateLimited uint64
}

type Server struct {
	registry    *Registry
	logger      *log.Logger
	received    atomic.Uint64
	bound       atomic.Uint64
	forwarded   atomic.Uint64
	dropped     atomic.Uint64
	rateLimited atomic.Uint64
	rateLimiter *routeRateLimiter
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
	return &Server{
		registry:    registry,
		logger:      logger,
		rateLimiter: newRouteRateLimiter(normalizedConfig),
	}, nil
}

func (server *Server) Serve(ctx context.Context, connection *net.UDPConn) error {
	if connection == nil {
		return errors.New("data plane UDP connection is required")
	}
	stopContextClose := context.AfterFunc(ctx, func() {
		_ = connection.Close()
	})
	defer stopContextClose()

	server.logger.Printf("data plane listening on %s", connection.LocalAddr())
	buffer := make([]byte, MaximumDatagramSize+1)
	for {
		read, source, err := connection.ReadFromUDP(buffer)
		if err != nil {
			if ctx.Err() != nil || errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
		server.received.Add(1)
		if read > MaximumDatagramSize {
			server.dropped.Add(1)
			continue
		}
		packet := make([]byte, read)
		copy(packet, buffer[:read])
		server.handlePacket(connection, source, packet)
	}
}

func (server *Server) Statistics() Statistics {
	return Statistics{
		Received:    server.received.Load(),
		Bound:       server.bound.Load(),
		Forwarded:   server.forwarded.Load(),
		Dropped:     server.dropped.Load(),
		RateLimited: server.rateLimited.Load(),
	}
}

func (server *Server) handlePacket(connection *net.UDPConn, source *net.UDPAddr, packet []byte) {
	envelope, err := Decode(packet)
	if err != nil {
		server.dropped.Add(1)
		return
	}
	switch envelope.Type {
	case TypeDataHello:
		state, err := server.registry.Bind(envelope, source)
		if errors.Is(err, ErrAddressMismatch) {
			if server.rateLimiter.allow(envelope.RouteID, len(packet)) {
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
		if server.registry.CompleteRebind(envelope, source) != nil ||
			!server.rateLimiter.allow(envelope.RouteID, len(packet)) {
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
