package main

import (
	"context"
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
	defaultControlAddress = "127.0.0.1:50031"
	defaultDataAddress    = "127.0.0.1:50033"
	defaultMaximumPayload = 64 * 1024
	defaultPairTimeout    = 2 * time.Minute
	defaultIdleTimeout    = 2 * time.Minute
	defaultWriteTimeout   = 10 * time.Second
	defaultDataRouteTTL   = 2 * time.Minute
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
	flag.Parse()

	logger := log.New(os.Stdout, "kturn ", log.Ldate|log.Ltime|log.LUTC)
	tlsConfig, err := securetransport.LoadServerConfig(
		*tlsCertificate,
		*tlsPrivateKey,
		*allowInsecurePlaintext,
		*controlAddress,
	)
	if err != nil {
		logger.Fatalf("TLS configuration error: %v", err)
	}
	registry := dataplane.NewRegistry()
	dataServer, err := dataplane.NewServer(registry, logger)
	if err != nil {
		logger.Fatalf("data plane configuration error: %v", err)
	}
	controlServer, err := relay.NewServer(relay.Config{
		Address:        *controlAddress,
		MaximumPayload: uint32(*maximumPayload),
		PairTimeout:    defaultPairTimeout,
		IdleTimeout:    defaultIdleTimeout,
		WriteTimeout:   defaultWriteTimeout,
		DataAddress:    *dataAddress,
		DataRouteTTL:   *dataRouteTTL,
		DataRegistry:   registry,
		TLSConfig:      tlsConfig,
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

	ctx, stopSignals := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stopSignals()
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()

	if tlsConfig == nil {
		logger.Print("test-only plaintext control listener enabled on loopback")
	}
	errorsChannel := make(chan error, 2)
	go func() {
		errorsChannel <- controlServer.ListenAndServe(ctx)
	}()
	go func() {
		errorsChannel <- dataServer.Serve(ctx, udpConnection)
	}()

	firstError := <-errorsChannel
	cancel()
	secondError := <-errorsChannel
	if firstError != nil {
		logger.Fatalf("kturn stopped with error: %v", firstError)
	}
	if secondError != nil {
		logger.Fatalf("kturn stopped with error: %v", secondError)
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
