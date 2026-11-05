package securetransport

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestLoadServerConfigRequiresCertificate(t *testing.T) {
	if _, err := LoadServerConfig("", "", false, "127.0.0.1:39090"); err == nil {
		t.Fatal("LoadServerConfig() accepted missing TLS material")
	}
}

func TestLoadServerConfigRestrictsPlaintextToLoopback(t *testing.T) {
	if config, err := LoadServerConfig("", "", true, "127.0.0.1:39090"); err != nil || config != nil {
		t.Fatalf("loopback plaintext result = (%v, %v), want (nil, nil)", config, err)
	}
	for _, address := range []string{"0.0.0.0:39090", ":39090", "192.0.2.1:39090"} {
		if _, err := LoadServerConfig("", "", true, address); err == nil {
			t.Fatalf("LoadServerConfig() accepted plaintext address %q", address)
		}
	}
}

func TestLoadServerConfigLoadsTLS12OrNewer(t *testing.T) {
	certificateFile, privateKeyFile := writeTestCertificate(t)
	config, err := LoadServerConfig(certificateFile, privateKeyFile, false, "0.0.0.0:39090")
	if err != nil {
		t.Fatalf("LoadServerConfig() error = %v", err)
	}
	if config == nil || config.MinVersion != tls.VersionTLS12 || len(config.Certificates) != 1 {
		t.Fatalf("TLS config = %#v, want one certificate and TLS 1.2 minimum", config)
	}
}

func TestLoadServerConfigRejectsIncompleteMaterial(t *testing.T) {
	if _, err := LoadServerConfig("certificate.pem", "", false, "127.0.0.1:39090"); err == nil {
		t.Fatal("LoadServerConfig() accepted a certificate without a key")
	}
	if _, err := LoadServerConfig("", "key.pem", false, "127.0.0.1:39090"); err == nil {
		t.Fatal("LoadServerConfig() accepted a key without a certificate")
	}
}

func writeTestCertificate(t *testing.T) (string, string) {
	t.Helper()
	privateKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatalf("ecdsa.GenerateKey() error = %v", err)
	}
	template := x509.Certificate{
		SerialNumber: big.NewInt(1),
		Subject:      pkix.Name{CommonName: "localhost"},
		NotBefore:    time.Now().Add(-time.Minute),
		NotAfter:     time.Now().Add(time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:     []string{"localhost"},
	}
	derBytes, err := x509.CreateCertificate(
		rand.Reader,
		&template,
		&template,
		&privateKey.PublicKey,
		privateKey,
	)
	if err != nil {
		t.Fatalf("x509.CreateCertificate() error = %v", err)
	}
	privateKeyBytes, err := x509.MarshalPKCS8PrivateKey(privateKey)
	if err != nil {
		t.Fatalf("x509.MarshalPKCS8PrivateKey() error = %v", err)
	}

	directory := t.TempDir()
	certificateFile := filepath.Join(directory, "certificate.pem")
	privateKeyFile := filepath.Join(directory, "private-key.pem")
	if err := os.WriteFile(
		certificateFile,
		pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: derBytes}),
		0o600,
	); err != nil {
		t.Fatalf("write certificate: %v", err)
	}
	if err := os.WriteFile(
		privateKeyFile,
		pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: privateKeyBytes}),
		0o600,
	); err != nil {
		t.Fatalf("write private key: %v", err)
	}
	return certificateFile, privateKeyFile
}
