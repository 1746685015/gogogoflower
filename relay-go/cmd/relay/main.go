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
	defaultAddress        = "127.0.0.1:39090"
	defaultMaximumPayload = 64 * 1024
	defaultPairTimeout    = 2 * time.Minute
	defaultIdleTimeout    = 2 * time.Minute
	defaultWriteTimeout   = 10 * time.Second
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
		Address:        *address,
		MaximumPayload: uint32(*maximumPayload),
		PairTimeout:    *pairTimeout,
		IdleTimeout:    *idleTimeout,
		WriteTimeout:   defaultWriteTimeout,
		TLSConfig:      tlsConfig,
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
