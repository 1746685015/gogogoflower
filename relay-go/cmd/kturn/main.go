package main

import (
	"context"
	"crypto/rand"
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/relay"
	"github.com/1746685015/gogogoflower/relay-go/internal/securetransport"
)

const (
	defaultControlAddress                 = "127.0.0.1:50031"
	defaultDataAddress                    = "127.0.0.1:50033"
	defaultMaximumPayload                 = 64 * 1024
	defaultPairTimeout                    = 15 * time.Minute
	defaultIdleTimeout                    = 45 * time.Second
	defaultWriteTimeout                   = 10 * time.Second
	defaultUDPSocketBufferBytes           = 8 * 1024 * 1024
	defaultDataRouteTTL                   = 2 * time.Minute
	defaultMaximumConnections             = 1024
	defaultMaximumConnectionsPerIP        = 32
	defaultMaximumNewConnectionsPerMinute = 120
	defaultNewConnectionBurst             = 64
	defaultMaximumSessions                = 4096
	defaultMaximumSessionsPerServer       = 8
	defaultMaximumSessionsPerIP           = 16
	defaultAuthenticationFailureLimit     = 8
	defaultAuthenticationFailureWindow    = time.Minute
	defaultAuthenticationBackoff          = 5 * time.Second
	defaultMinimumPairingTokenLifetime    = 30 * time.Second
	defaultMaximumPairingTokenLifetime    = 15 * time.Minute
	defaultMaximumPairingTokenUses        = 8
	defaultDataMaximumPacketsPerSecond    = 20_000
	defaultDataMaximumBytesPerSecond      = 20 * 1024 * 1024
	defaultDataPacketBurst                = 4000
	defaultDataByteBurst                  = 4 * 1024 * 1024
)

func main() {
	controlAddress := flag.String(
		"control-address",
		envString("KTURN_CONTROL_ADDRESS", defaultControlAddress),
		"TCP control address to listen on",
	)
	dataAddress := flag.String(
		"data-address",
		envString("KTURN_DATA_ADDRESS", defaultDataAddress),
		"UDP data address to listen on",
	)
	dataPublicAddress := flag.String(
		"data-public-address",
		envString("KTURN_DATA_PUBLIC_ADDRESS", ""),
		"UDP host:port advertised to endpoints, defaults to a non-wildcard data listener",
	)
	healthAddress := flag.String(
		"health-address",
		envString("KTURN_HEALTH_ADDRESS", ""),
		"optional loopback IP:port for local health and aggregate statistics",
	)
	maximumPayload := flag.Uint(
		"max-payload",
		envUint("KTURN_MAX_PAYLOAD", defaultMaximumPayload),
		"maximum control frame payload in bytes",
	)
	dataRouteTTL := flag.Duration(
		"data-route-ttl",
		envDuration("KTURN_DATA_ROUTE_TTL", defaultDataRouteTTL),
		"UDP data route lifetime",
	)
	pairTimeout := flag.Duration(
		"pair-timeout",
		envDuration("KTURN_PAIR_TIMEOUT", defaultPairTimeout),
		"maximum time a registered server waits for initial pairing",
	)
	idleTimeout := flag.Duration(
		"idle-timeout",
		envDuration("KTURN_IDLE_TIMEOUT", defaultIdleTimeout),
		"control connection idle timeout",
	)
	tlsCertificate := flag.String(
		"tls-cert",
		envString("KTURN_CONTROL_TLS_CERT", ""),
		"PEM server certificate for the TLS control listener",
	)
	tlsPrivateKey := flag.String(
		"tls-key",
		envString("KTURN_CONTROL_TLS_KEY", ""),
		"PEM private key for the TLS control listener",
	)
	allowInsecurePlaintext := flag.Bool(
		"allow-insecure-plaintext",
		envBool("KTURN_ALLOW_INSECURE_PLAINTEXT", false),
		"allow plaintext only on an explicit loopback listener for tests",
	)
	maximumConnections := flag.Int(
		"max-connections",
		envInt("KTURN_MAX_CONNECTIONS", defaultMaximumConnections),
		"maximum simultaneous control connections",
	)
	maximumConnectionsPerIP := flag.Int(
		"max-connections-per-ip",
		envInt("KTURN_MAX_CONNECTIONS_PER_IP", defaultMaximumConnectionsPerIP),
		"maximum simultaneous control connections from one IP address",
	)
	maximumNewConnectionsPerMinute := flag.Int(
		"max-new-connections-per-minute",
		envInt("KTURN_MAX_NEW_CONNECTIONS_PER_MINUTE", defaultMaximumNewConnectionsPerMinute),
		"maximum new control connections per minute from one IP address",
	)
	newConnectionBurst := flag.Int(
		"new-connection-burst",
		envInt("KTURN_NEW_CONNECTION_BURST", defaultNewConnectionBurst),
		"maximum immediate new control connection burst from one IP address",
	)
	maximumSessions := flag.Int(
		"max-sessions",
		envInt("KTURN_MAX_SESSIONS", defaultMaximumSessions),
		"maximum simultaneous paired sessions",
	)
	maximumSessionsPerServer := flag.Int(
		"max-sessions-per-server",
		envInt("KTURN_MAX_SESSIONS_PER_SERVER", defaultMaximumSessionsPerServer),
		"maximum simultaneous sessions for one registered server",
	)
	maximumSessionsPerIP := flag.Int(
		"max-sessions-per-ip",
		envInt("KTURN_MAX_SESSIONS_PER_IP", defaultMaximumSessionsPerIP),
		"maximum simultaneous paired sessions from one client IP address",
	)
	authenticationFailureLimit := flag.Int(
		"auth-failure-limit",
		envInt("KTURN_AUTH_FAILURE_LIMIT", defaultAuthenticationFailureLimit),
		"authentication failures allowed per IP and operation before backoff",
	)
	authenticationFailureWindow := flag.Duration(
		"auth-failure-window",
		envDuration("KTURN_AUTH_FAILURE_WINDOW", defaultAuthenticationFailureWindow),
		"authentication failure counting window",
	)
	authenticationBackoff := flag.Duration(
		"auth-backoff",
		envDuration("KTURN_AUTH_BACKOFF", defaultAuthenticationBackoff),
		"initial authentication retry backoff",
	)
	minimumPairingTokenLifetime := flag.Duration(
		"min-pairing-token-lifetime",
		envDuration("KTURN_MIN_PAIRING_TOKEN_LIFETIME", defaultMinimumPairingTokenLifetime),
		"minimum accepted pairing token lifetime",
	)
	maximumPairingTokenLifetime := flag.Duration(
		"max-pairing-token-lifetime",
		envDuration("KTURN_MAX_PAIRING_TOKEN_LIFETIME", defaultMaximumPairingTokenLifetime),
		"maximum accepted pairing token lifetime",
	)
	maximumPairingTokenUses := flag.Int(
		"max-pairing-token-uses",
		envInt("KTURN_MAX_PAIRING_TOKEN_USES", defaultMaximumPairingTokenUses),
		"maximum uses accepted for one pairing token",
	)
	allowLegacyPairing := flag.Bool(
		"allow-legacy-pairing",
		envBool("KTURN_ALLOW_LEGACY_PAIRING", false),
		"allow reusable legacy pairing keys only on an explicit loopback listener",
	)
	deviceOwnerStorePath := flag.String(
		"device-owner-store",
		envString("KTURN_DEVICE_OWNER_STORE", ""),
		"optional JSON file path to persist 9-digit device code ownership bindings across restarts",
	)
	dataMaximumPacketsPerSecond := flag.Int(
		"data-max-packets-per-second",
		envInt("KTURN_DATA_MAX_PACKETS_PER_SECOND", defaultDataMaximumPacketsPerSecond),
		"maximum sustained UDP packets per second for one route",
	)
	dataMaximumBytesPerSecond := flag.Int(
		"data-max-bytes-per-second",
		envInt("KTURN_DATA_MAX_BYTES_PER_SECOND", defaultDataMaximumBytesPerSecond),
		"maximum sustained UDP bytes per second for one route",
	)
	dataPacketBurst := flag.Int(
		"data-packet-burst",
		envInt("KTURN_DATA_PACKET_BURST", defaultDataPacketBurst),
		"maximum UDP packet burst for one route",
	)
	dataByteBurst := flag.Int(
		"data-byte-burst",
		envInt("KTURN_DATA_BYTE_BURST", defaultDataByteBurst),
		"maximum UDP byte burst for one route",
	)
	dataGlobalPacketsPerSecond := flag.Int(
		"data-global-max-packets-per-second",
		envInt("KTURN_DATA_GLOBAL_MAX_PACKETS_PER_SECOND", dataplane.DefaultGlobalPacketsPerSecond),
		"maximum sustained peer-forwarded UDP packets per second across all routes",
	)
	dataGlobalBytesPerSecond := flag.Int(
		"data-global-max-bytes-per-second",
		envInt("KTURN_DATA_GLOBAL_MAX_BYTES_PER_SECOND", dataplane.DefaultGlobalBytesPerSecond),
		"maximum sustained peer-forwarded UDP bytes per second across all routes, including the envelope",
	)
	dataGlobalPacketBurst := flag.Int(
		"data-global-packet-burst",
		envInt("KTURN_DATA_GLOBAL_PACKET_BURST", dataplane.DefaultGlobalPacketBurst),
		"maximum peer-forwarded UDP packet burst across all routes",
	)
	dataGlobalByteBurst := flag.Int(
		"data-global-byte-burst",
		envInt("KTURN_DATA_GLOBAL_BYTE_BURST", dataplane.DefaultGlobalByteBurst),
		"maximum peer-forwarded UDP byte burst across all routes, including the envelope",
	)
	flag.Parse()

	logger := log.New(os.Stdout, "kturn ", log.Ldate|log.Ltime|log.LUTC)
	healthEndpoint, err := parseHealthAddress(*healthAddress)
	if err != nil {
		logger.Fatalf("health address configuration error: %v", err)
	}
	advertisedAddress, err := advertisedDataAddress(*dataAddress, *dataPublicAddress)
	if err != nil {
		logger.Fatalf("UDP address configuration error: %v", err)
	}
	tlsConfig, reloadCert, err := securetransport.LoadReloadableServerConfig(
		*tlsCertificate,
		*tlsPrivateKey,
		*allowInsecurePlaintext,
		*controlAddress,
	)
	if err != nil {
		logger.Fatalf("TLS configuration error: %v", err)
	}
	registry := dataplane.NewRegistry()
	dataServer, err := dataplane.NewServerWithConfig(
		registry,
		logger,
		dataplane.ServerConfig{
			MaximumPacketsPerSecond: *dataMaximumPacketsPerSecond,
			MaximumBytesPerSecond:   *dataMaximumBytesPerSecond,
			PacketBurst:             *dataPacketBurst,
			ByteBurst:               *dataByteBurst,
			GlobalPacketsPerSecond:  *dataGlobalPacketsPerSecond,
			GlobalBytesPerSecond:    *dataGlobalBytesPerSecond,
			GlobalPacketBurst:       *dataGlobalPacketBurst,
			GlobalByteBurst:         *dataGlobalByteBurst,
		},
	)
	if err != nil {
		logger.Fatalf("data plane configuration error: %v", err)
	}
	controlServer, err := relay.NewServer(relay.Config{
		Address:                        *controlAddress,
		MaximumPayload:                 uint32(*maximumPayload),
		PairTimeout:                    *pairTimeout,
		IdleTimeout:                    *idleTimeout,
		WriteTimeout:                   defaultWriteTimeout,
		DataAddress:                    advertisedAddress,
		DataRouteTTL:                   *dataRouteTTL,
		DataRegistry:                   registry,
		TLSConfig:                      tlsConfig,
		MaximumConnections:             *maximumConnections,
		MaximumConnectionsPerIP:        *maximumConnectionsPerIP,
		MaximumNewConnectionsPerMinute: *maximumNewConnectionsPerMinute,
		NewConnectionBurst:             *newConnectionBurst,
		MaximumSessions:                *maximumSessions,
		MaximumSessionsPerServer:       *maximumSessionsPerServer,
		MaximumSessionsPerIP:           *maximumSessionsPerIP,
		AuthenticationFailureLimit:     *authenticationFailureLimit,
		AuthenticationFailureWindow:    *authenticationFailureWindow,
		AuthenticationBackoff:          *authenticationBackoff,
		MinimumPairingTokenLifetime:    *minimumPairingTokenLifetime,
		MaximumPairingTokenLifetime:    *maximumPairingTokenLifetime,
		MaximumPairingTokenUses:        *maximumPairingTokenUses,
		AllowLegacyPairing:             *allowLegacyPairing,
		DeviceOwnerStorePath:           *deviceOwnerStorePath,
	}, logger)
	if err != nil {
		logger.Fatalf("control plane configuration error: %v", err)
	}
	udpAddress, err := net.ResolveUDPAddr("udp", *dataAddress)
	if err != nil {
		logger.Fatalf("resolve UDP address: %v", err)
	}
	udpConnection, err := net.ListenUDP("udp", udpAddress)
	if err != nil {
		logger.Fatalf("listen on UDP %s: %v", *dataAddress, err)
	}
	configureUDPSocket(udpConnection, logger)

	ctx, stopSignals := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stopSignals()
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	if reloadCert != nil {
		watchCertificateReload(ctx, reloadCert, logger)
	}

	if tlsConfig == nil {
		logger.Print("test-only plaintext control listener enabled on loopback")
	}
	logger.Printf("starting instance %s", rand.Text())
	var healthListener net.Listener
	serverCount := 2
	if healthEndpoint != nil {
		healthListener, err = net.ListenTCP("tcp", healthEndpoint)
		if err != nil {
			logger.Fatalf("listen for local health queries: %v", err)
		}
		serverCount++
	}
	errorsChannel := make(chan error, serverCount)
	go func() {
		errorsChannel <- controlServer.ListenAndServe(ctx)
	}()
	go func() {
		errorsChannel <- dataServer.Serve(ctx, udpConnection)
	}()
	if healthListener != nil {
		logger.Printf("health listening on %s", healthListener.Addr())
		go func() {
			errorsChannel <- serveHealth(ctx, healthListener, controlServer, dataServer)
		}()
	}

	serveError := <-errorsChannel
	cancel()
	for remaining := serverCount - 1; remaining > 0; remaining-- {
		if err := <-errorsChannel; serveError == nil {
			serveError = err
		}
	}
	if serveError != nil {
		logger.Fatalf("kturn stopped with error: %v", serveError)
	}
	logger.Print("kturn stopped")
}

func envBool(name string, fallback bool) bool {
	value := os.Getenv(name)
	if value == "" {
		return fallback
	}
	parsedValue, err := strconv.ParseBool(value)
	if err != nil {
		fmt.Fprintf(os.Stderr, "invalid %s value, using default\n", name)
		return fallback
	}
	return parsedValue
}

func envString(name string, fallback string) string {
	value := os.Getenv(name)
	if value == "" {
		return fallback
	}
	return value
}

func envInt(name string, fallback int) int {
	value := os.Getenv(name)
	if value == "" {
		return fallback
	}
	parsedValue, err := strconv.ParseInt(value, 10, 31)
	if err != nil {
		fmt.Fprintf(os.Stderr, "invalid %s value, using default\n", name)
		return fallback
	}
	return int(parsedValue)
}

func envUint(name string, fallback uint) uint {
	value := os.Getenv(name)
	if value == "" {
		return fallback
	}
	parsedValue, err := strconv.ParseUint(value, 10, 32)
	if err != nil {
		fmt.Fprintf(os.Stderr, "invalid %s value, using default\n", name)
		return fallback
	}
	return uint(parsedValue)
}

func envDuration(name string, fallback time.Duration) time.Duration {
	value := os.Getenv(name)
	if value == "" {
		return fallback
	}
	parsedValue, err := time.ParseDuration(value)
	if err != nil {
		fmt.Fprintf(os.Stderr, "invalid %s value, using default\n", name)
		return fallback
	}
	return parsedValue
}
