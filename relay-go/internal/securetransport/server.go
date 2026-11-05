package securetransport

import (
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"strings"
)

const minimumTLSVersion = tls.VersionTLS12

// LoadServerConfig returns a hardened TLS configuration. Plaintext is only
// available through an explicit loopback-only test option.
func LoadServerConfig(
	certificateFile string,
	privateKeyFile string,
	allowInsecurePlaintext bool,
	listenAddress string,
) (*tls.Config, error) {
	hasCertificate := certificateFile != ""
	hasPrivateKey := privateKeyFile != ""
	if hasCertificate != hasPrivateKey {
		return nil, errors.New("TLS certificate and private key must be configured together")
	}
	if !hasCertificate {
		if !allowInsecurePlaintext {
			return nil, errors.New("TLS certificate and private key are required")
		}
		if !isLoopbackAddress(listenAddress) {
			return nil, errors.New("insecure plaintext is restricted to an explicit loopback address")
		}
		return nil, nil
	}

	certificate, err := tls.LoadX509KeyPair(certificateFile, privateKeyFile)
	if err != nil {
		return nil, fmt.Errorf("load TLS certificate: %w", err)
	}
	return &tls.Config{
		Certificates: []tls.Certificate{certificate},
		MinVersion:   minimumTLSVersion,
	}, nil
}

func isLoopbackAddress(address string) bool {
	host, _, err := net.SplitHostPort(address)
	if err != nil {
		return false
	}
	host = strings.Trim(host, "[]")
	if strings.EqualFold(host, "localhost") {
		return true
	}
	ipAddress := net.ParseIP(host)
	return ipAddress != nil && ipAddress.IsLoopback()
}
