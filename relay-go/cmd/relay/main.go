package main

import (
	"context"
	"flag"
	"fmt"
	"log"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/relay"
	"github.com/1746685015/gogogoflower/relay-go/internal/securetransport"
)

const (
	defaultAddress                        = "127.0.0.1:39090"
	defaultMaximumPayload                 = 64 * 1024
	defaultPairTimeout                    = 5 * time.Minute
	defaultIdleTimeout                    = 45 * time.Second
	defaultWriteTimeout                   = 10 * time.Second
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
)

func main() {
	address := flag.String("address", envString("RELAY_ADDRESS", defaultAddress), "TCP address to listen on")
	maximumPayload := flag.Uint(
		"max-payload",
		envUint("RELAY_MAX_PAYLOAD", defaultMaximumPayload),
		"maximum frame payload in bytes",
	)
	idleTimeout := flag.Duration(
		"idle-timeout",
		envDuration("RELAY_IDLE_TIMEOUT", defaultIdleTimeout),
		"connection idle timeout",
	)
	pairTimeout := flag.Duration(
		"pair-timeout",
		envDuration("RELAY_PAIR_TIMEOUT", defaultPairTimeout),
		"maximum time a registered server waits for pairing",
	)
	tlsCertificate := flag.String(
		"tls-cert",
		envString("RELAY_TLS_CERT", ""),
		"PEM server certificate for the TLS control listener",
	)
	tlsPrivateKey := flag.String(
		"tls-key",
		envString("RELAY_TLS_KEY", ""),
		"PEM private key for the TLS control listener",
	)
	allowInsecurePlaintext := flag.Bool(
		"allow-insecure-plaintext",
		envBool("RELAY_ALLOW_INSECURE_PLAINTEXT", false),
		"allow plaintext only on an explicit loopback listener for tests",
	)
	maximumConnections := flag.Int(
		"max-connections",
		envInt("RELAY_MAX_CONNECTIONS", defaultMaximumConnections),
		"maximum simultaneous control connections",
	)
	maximumConnectionsPerIP := flag.Int(
		"max-connections-per-ip",
		envInt("RELAY_MAX_CONNECTIONS_PER_IP", defaultMaximumConnectionsPerIP),
		"maximum simultaneous control connections from one IP address",
	)
	maximumNewConnectionsPerMinute := flag.Int(
		"max-new-connections-per-minute",
		envInt("RELAY_MAX_NEW_CONNECTIONS_PER_MINUTE", defaultMaximumNewConnectionsPerMinute),
		"maximum new control connections per minute from one IP address",
	)
	newConnectionBurst := flag.Int(
		"new-connection-burst",
		envInt("RELAY_NEW_CONNECTION_BURST", defaultNewConnectionBurst),
		"maximum immediate new control connection burst from one IP address",
	)
	maximumSessions := flag.Int(
		"max-sessions",
		envInt("RELAY_MAX_SESSIONS", defaultMaximumSessions),
		"maximum simultaneous paired sessions",
	)
	maximumSessionsPerServer := flag.Int(
		"max-sessions-per-server",
		envInt("RELAY_MAX_SESSIONS_PER_SERVER", defaultMaximumSessionsPerServer),
		"maximum simultaneous sessions for one registered server",
	)
	maximumSessionsPerIP := flag.Int(
		"max-sessions-per-ip",
		envInt("RELAY_MAX_SESSIONS_PER_IP", defaultMaximumSessionsPerIP),
		"maximum simultaneous paired sessions from one client IP address",
	)
	authenticationFailureLimit := flag.Int(
		"auth-failure-limit",
		envInt("RELAY_AUTH_FAILURE_LIMIT", defaultAuthenticationFailureLimit),
		"authentication failures allowed per IP and operation before backoff",
	)
	authenticationFailureWindow := flag.Duration(
		"auth-failure-window",
		envDuration("RELAY_AUTH_FAILURE_WINDOW", defaultAuthenticationFailureWindow),
		"authentication failure counting window",
	)
	authenticationBackoff := flag.Duration(
		"auth-backoff",
		envDuration("RELAY_AUTH_BACKOFF", defaultAuthenticationBackoff),
		"initial authentication retry backoff",
	)
	minimumPairingTokenLifetime := flag.Duration(
		"min-pairing-token-lifetime",
		envDuration("RELAY_MIN_PAIRING_TOKEN_LIFETIME", defaultMinimumPairingTokenLifetime),
		"minimum accepted pairing token lifetime",
	)
	maximumPairingTokenLifetime := flag.Duration(
		"max-pairing-token-lifetime",
		envDuration("RELAY_MAX_PAIRING_TOKEN_LIFETIME", defaultMaximumPairingTokenLifetime),
		"maximum accepted pairing token lifetime",
	)
	maximumPairingTokenUses := flag.Int(
		"max-pairing-token-uses",
		envInt("RELAY_MAX_PAIRING_TOKEN_USES", defaultMaximumPairingTokenUses),
		"maximum uses accepted for one pairing token",
	)
	allowLegacyPairing := flag.Bool(
		"allow-legacy-pairing",
		envBool("RELAY_ALLOW_LEGACY_PAIRING", false),
		"allow reusable legacy pairing keys only on an explicit loopback listener",
	)
	flag.Parse()

	logger := log.New(os.Stdout, "relay ", log.Ldate|log.Ltime|log.LUTC)
	tlsConfig, err := securetransport.LoadServerConfig(
		*tlsCertificate,
		*tlsPrivateKey,
		*allowInsecurePlaintext,
		*address,
	)
	if err != nil {
		logger.Fatalf("TLS configuration error: %v", err)
	}
	relayServer, err := relay.NewServer(relay.Config{
		Address:                        *address,
		MaximumPayload:                 uint32(*maximumPayload),
		PairTimeout:                    *pairTimeout,
		IdleTimeout:                    *idleTimeout,
		WriteTimeout:                   defaultWriteTimeout,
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
	}, logger)
	if err != nil {
		logger.Fatalf("configuration error: %v", err)
	}

	ctx, stopSignals := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stopSignals()

	if err := relayServer.ListenAndServe(ctx); err != nil {
		logger.Fatalf("relay stopped with error: %v", err)
	}
	logger.Print("relay stopped")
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
