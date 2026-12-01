package securetransport

import (
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"os"
	"strings"
	"sync"
	"time"
)

const (
	minimumTLSVersion         = tls.VersionTLS12
	certificatePollMinElapsed = 30 * time.Second
)

type certificateReloader struct {
	certificateFile string
	privateKeyFile  string

	mutex       sync.RWMutex
	certificate *tls.Certificate
	certModTime time.Time
	keyModTime  time.Time
	lastCheck   time.Time
}

func newCertificateReloader(certificateFile string, privateKeyFile string) (*certificateReloader, tls.Certificate, error) {
	certificate, err := tls.LoadX509KeyPair(certificateFile, privateKeyFile)
	if err != nil {
		return nil, tls.Certificate{}, fmt.Errorf("load TLS certificate: %w", err)
	}
	certStat, _ := os.Stat(certificateFile)
	keyStat, _ := os.Stat(privateKeyFile)
	reloader := &certificateReloader{
		certificateFile: certificateFile,
		privateKeyFile:  privateKeyFile,
		certificate:     &certificate,
		lastCheck:       time.Now(),
	}
	if certStat != nil {
		reloader.certModTime = certStat.ModTime()
	}
	if keyStat != nil {
		reloader.keyModTime = keyStat.ModTime()
	}
	return reloader, certificate, nil
}

func (reloader *certificateReloader) Reload() error {
	certificate, err := tls.LoadX509KeyPair(reloader.certificateFile, reloader.privateKeyFile)
	if err != nil {
		return fmt.Errorf("reload TLS certificate: %w", err)
	}
	certStat, _ := os.Stat(reloader.certificateFile)
	keyStat, _ := os.Stat(reloader.privateKeyFile)
	reloader.mutex.Lock()
	reloader.certificate = &certificate
	if certStat != nil {
		reloader.certModTime = certStat.ModTime()
	}
	if keyStat != nil {
		reloader.keyModTime = keyStat.ModTime()
	}
	reloader.lastCheck = time.Now()
	reloader.mutex.Unlock()
	return nil
}

func (reloader *certificateReloader) GetCertificate(*tls.ClientHelloInfo) (*tls.Certificate, error) {
	now := time.Now()
	reloader.mutex.RLock()
	current := reloader.certificate
	shouldPoll := now.Sub(reloader.lastCheck) >= certificatePollMinElapsed
	prevCertMod := reloader.certModTime
	prevKeyMod := reloader.keyModTime
	reloader.mutex.RUnlock()

	if shouldPoll {
		certStat, certErr := os.Stat(reloader.certificateFile)
		keyStat, keyErr := os.Stat(reloader.privateKeyFile)
		if certErr == nil && keyErr == nil &&
			(!certStat.ModTime().Equal(prevCertMod) || !keyStat.ModTime().Equal(prevKeyMod)) {
			if err := reloader.Reload(); err == nil {
				reloader.mutex.RLock()
				current = reloader.certificate
				reloader.mutex.RUnlock()
				return current, nil
			}
		}
		reloader.mutex.Lock()
		reloader.lastCheck = now
		reloader.mutex.Unlock()
	}
	return current, nil
}

// LoadServerConfig returns a hardened TLS configuration. Plaintext is only
// available through an explicit loopback-only test option.
func LoadServerConfig(
	certificateFile string,
	privateKeyFile string,
	allowInsecurePlaintext bool,
	listenAddress string,
) (*tls.Config, error) {
	config, _, err := loadServerConfigInternal(
		certificateFile,
		privateKeyFile,
		allowInsecurePlaintext,
		listenAddress,
		false,
	)
	return config, err
}

// LoadReloadableServerConfig returns a hardened TLS configuration with live
// certificate reload support (via returned reload function and periodic mtime checks).
// Certificates is left empty so crypto/tls always invokes GetCertificate, including
// for direct IP connections without SNI.
func LoadReloadableServerConfig(
	certificateFile string,
	privateKeyFile string,
	allowInsecurePlaintext bool,
	listenAddress string,
) (*tls.Config, func() error, error) {
	return loadServerConfigInternal(
		certificateFile,
		privateKeyFile,
		allowInsecurePlaintext,
		listenAddress,
		true,
	)
}

func loadServerConfigInternal(
	certificateFile string,
	privateKeyFile string,
	allowInsecurePlaintext bool,
	listenAddress string,
	dynamicReload bool,
) (*tls.Config, func() error, error) {
	hasCertificate := certificateFile != ""
	hasPrivateKey := privateKeyFile != ""
	if hasCertificate != hasPrivateKey {
		return nil, nil, errors.New("TLS certificate and private key must be configured together")
	}
	if !hasCertificate {
		if !allowInsecurePlaintext {
			return nil, nil, errors.New("TLS certificate and private key are required")
		}
		if !isLoopbackAddress(listenAddress) {
			return nil, nil, errors.New("insecure plaintext is restricted to an explicit loopback address")
		}
		return nil, nil, nil
	}

	reloader, certificate, err := newCertificateReloader(certificateFile, privateKeyFile)
	if err != nil {
		return nil, nil, err
	}
	config := &tls.Config{
		MinVersion:             minimumTLSVersion,
		SessionTicketsDisabled: true,
	}
	if dynamicReload {
		config.GetCertificate = reloader.GetCertificate
	} else {
		config.Certificates = []tls.Certificate{certificate}
	}
	return config, reloader.Reload, nil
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
