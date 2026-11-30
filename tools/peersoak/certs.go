package main

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"fmt"
	"math/big"
	"net/url"
	"os"
	"path/filepath"
	"time"
)

// clusterCA issues the mutual-TLS leaves of the soak cluster. Lifetimes
// cover a 24-hour run with a margin.
type clusterCA struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	path string
}

func writePEM(path, kind string, data []byte) error {
	return os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: kind, Bytes: data}), 0600)
}

func newClusterCA(dir string, lifetime time.Duration) (*clusterCA, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return nil, err
	}
	template := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "gogo soak CA"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(lifetime),
		IsCA: true, BasicConstraintsValid: true, KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageCRLSign}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		return nil, err
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		return nil, err
	}
	ca := &clusterCA{cert: cert, key: key, path: filepath.Join(dir, "ca.pem")}
	return ca, writePEM(ca.path, "CERTIFICATE", der)
}

// leaf returns the security lines of a peer configuration for id.
func (ca *clusterCA) leaf(dir, id, cluster string, lifetime time.Duration) (string, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return "", err
	}
	identity, err := url.Parse("urn:gogo:peer:" + cluster + ":" + id)
	if err != nil {
		return "", err
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		return "", err
	}
	template := &x509.Certificate{SerialNumber: serial, Subject: pkix.Name{CommonName: "gogo soak peer"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(lifetime),
		BasicConstraintsValid: true, KeyUsage: x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth, x509.ExtKeyUsageServerAuth}, URIs: []*url.URL{identity}}
	der, err := x509.CreateCertificate(rand.Reader, template, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		return "", err
	}
	certPath, keyPath := filepath.Join(dir, id+".pem"), filepath.Join(dir, id+".key")
	if err := writePEM(certPath, "CERTIFICATE", der); err != nil {
		return "", err
	}
	private, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		return "", err
	}
	if err := writePEM(keyPath, "PRIVATE KEY", private); err != nil {
		return "", err
	}
	return fmt.Sprintf("security=mutual-tls\ntls-cert-file=%s\ntls-key-file=%s\ntls-ca-file=%s\n", certPath, keyPath, ca.path), nil
}
