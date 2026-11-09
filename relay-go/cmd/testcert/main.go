// Command testcert creates short-lived TLS material for local integration tests.
// Its private key is test-only and must never be used for a deployed Relay.
package main

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/pem"
	"flag"
	"fmt"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"time"
)

func main() {
	outputDirectory := flag.String("output-directory", "", "directory for short-lived test TLS files")
	profile := flag.String("profile", "valid", "certificate profile: valid or expired")
	flag.Parse()
	if *outputDirectory == "" {
		fmt.Fprintln(os.Stderr, "test certificate output directory is required")
		os.Exit(2)
	}
	if err := createTestCertificate(*outputDirectory, *profile); err != nil {
		fmt.Fprintf(os.Stderr, "create test certificate: %v\n", err)
		os.Exit(1)
	}
}

func createTestCertificate(outputDirectory string, profile string) error {
	if err := os.MkdirAll(outputDirectory, 0o700); err != nil {
		return err
	}
	notBefore := time.Now().Add(-5 * time.Minute)
	notAfter := time.Now().Add(24 * time.Hour)
	switch profile {
	case "valid":
	case "expired":
		notBefore = time.Now().Add(-2 * time.Hour)
		notAfter = time.Now().Add(-time.Hour)
	default:
		return fmt.Errorf("unsupported certificate profile %q", profile)
	}
	privateKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return err
	}
	serialLimit := new(big.Int).Lsh(big.NewInt(1), 128)
	serialNumber, err := rand.Int(rand.Reader, serialLimit)
	if err != nil {
		return err
	}
	template := x509.Certificate{
		SerialNumber: serialNumber,
		Subject:      pkix.Name{CommonName: "localhost"},
		NotBefore:    notBefore,
		NotAfter:     notAfter,
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		DNSNames:     []string{"localhost"},
		IPAddresses: []net.IP{
			net.ParseIP("127.0.0.1"),
			net.ParseIP("::1"),
		},
	}
	certificateBytes, err := x509.CreateCertificate(
		rand.Reader,
		&template,
		&template,
		&privateKey.PublicKey,
		privateKey,
	)
	if err != nil {
		return err
	}
	privateKeyBytes, err := x509.MarshalPKCS8PrivateKey(privateKey)
	if err != nil {
		return err
	}

	certificateFile := filepath.Join(outputDirectory, "relay-test-cert.pem")
	privateKeyFile := filepath.Join(outputDirectory, "relay-test-key.pem")
	fingerprintFile := filepath.Join(outputDirectory, "relay-test-cert.sha256")
	if err := writePEMFile(
		certificateFile,
		"CERTIFICATE",
		certificateBytes,
		0o600,
	); err != nil {
		return err
	}
	if err := writePEMFile(
		privateKeyFile,
		"PRIVATE KEY",
		privateKeyBytes,
		0o600,
	); err != nil {
		return err
	}
	fingerprint := sha256.Sum256(certificateBytes)
	fingerprintText := hex.EncodeToString(fingerprint[:])
	if err := os.WriteFile(fingerprintFile, []byte(fingerprintText+"\n"), 0o600); err != nil {
		return err
	}
	fmt.Println(fingerprintText)
	return nil
}

func writePEMFile(
	path string,
	blockType string,
	bytes []byte,
	permissions os.FileMode,
) error {
	encoded := pem.EncodeToMemory(&pem.Block{Type: blockType, Bytes: bytes})
	if encoded == nil {
		return fmt.Errorf("encode %s PEM", blockType)
	}
	return os.WriteFile(path, encoded, permissions)
}
