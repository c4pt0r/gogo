package disttest

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/pem"
	"fmt"
	"math/big"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

type peerTestCA struct {
	cert *x509.Certificate
	key  *ecdsa.PrivateKey
	path string
}

func peerPEM(t *testing.T, path, kind string, data []byte) {
	t.Helper()
	if err := os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: kind, Bytes: data}), 0600); err != nil {
		t.Fatal(err)
	}
}

func newPeerTestCA(t *testing.T, dir string) *peerTestCA {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	template := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "peer test CA"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(time.Hour),
		IsCA: true, BasicConstraintsValid: true, KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageCRLSign}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatal(err)
	}
	ca := &peerTestCA{cert: cert, key: key, path: filepath.Join(dir, "ca.pem")}
	peerPEM(t, ca.path, "CERTIFICATE", der)
	return ca
}

func (ca *peerTestCA) leaf(t *testing.T, dir, id, cluster string) string {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	identity, err := url.Parse("urn:gogo:peer:" + cluster + ":" + id)
	if err != nil {
		t.Fatal(err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		t.Fatal(err)
	}
	template := &x509.Certificate{SerialNumber: serial, Subject: pkix.Name{CommonName: "peer test"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(time.Hour),
		BasicConstraintsValid: true, KeyUsage: x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth, x509.ExtKeyUsageServerAuth}, URIs: []*url.URL{identity}}
	der, err := x509.CreateCertificate(rand.Reader, template, ca.cert, &key.PublicKey, ca.key)
	if err != nil {
		t.Fatal(err)
	}
	certPath, keyPath := filepath.Join(dir, id+".pem"), filepath.Join(dir, id+".key")
	peerPEM(t, certPath, "CERTIFICATE", der)
	private, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		t.Fatal(err)
	}
	peerPEM(t, keyPath, "PRIVATE KEY", private)
	return fmt.Sprintf("security=mutual-tls\ntls-cert-file=%s\ntls-key-file=%s\ntls-ca-file=%s\n", certPath, keyPath, ca.path)
}

func TestPeerWorkersTLSProvisioning(t *testing.T) {
	server, image := os.Getenv("GOGO_PEER_TLS_SERVER"), os.Getenv("GOGO_PEER_WORKER_IMAGE")
	if server == "" || image == "" {
		t.Skip("make test-peer-server-tls")
	}
	root := t.TempDir()
	state := filepath.Join(root, "state")
	if err := os.Mkdir(state, 0700); err != nil {
		t.Fatal(err)
	}
	var id string
	for i := 0; i < 2; i++ {
		out, err := exec.Command(server, "--init-peer-id", state).CombinedOutput()
		if err != nil {
			t.Fatalf("init: %v %s", err, out)
		}
		got := strings.TrimSpace(string(out))
		parsed, err := hex.DecodeString(got)
		if err != nil || len(parsed) != 16 || (i != 0 && id != got) {
			t.Fatalf("persistent ID: %q", got)
		}
		id = got
	}
	ca := newPeerTestCA(t, root)
	cluster := strings.Repeat("ab", 16)
	security := ca.leaf(t, root, id, cluster)
	port := freePort(t)
	base := fmt.Sprintf("cluster=%s\nstate-dir=%s\nlisten=127.0.0.1:%d\nadvertise=127.0.0.1:%d\n", cluster, state, port, port)
	config := filepath.Join(root, "peer.conf")
	write := func(text string) {
		t.Helper()
		if err := os.WriteFile(config, []byte(text), 0600); err != nil {
			t.Fatal(err)
		}
	}
	refuse := func() {
		t.Helper()
		out, err := exec.Command(server, "--peer-config", config, "--domain", "1:"+image).CombinedOutput()
		if err == nil || strings.Contains(string(out), "Sanitizer") || strings.Contains(string(out), "runtime error:") {
			t.Fatalf("expected clean startup refusal: %v %s", err, out)
		}
	}
	write(base + security)
	n := launch(t, "provisioned TLS peer", exec.Command(server, "--peer-config", config, "--domain", "1:"+image, "--stats-ms", "25"))
	n.waitLine("[domain 1/1] serving")
	// The offline provisioning command must also respect a running host's lock.
	if out, err := exec.Command(server, "--init-peer-id", state).CombinedOutput(); err == nil {
		t.Fatalf("live identity lock accepted: %s", out)
	}
	if err := n.cmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatal(err)
	}
	n.wait()
	if n.err != nil {
		t.Fatalf("stop: %v %s", n.err, n.errs)
	}
	before, err := os.ReadFile(filepath.Join(state, "peer.id"))
	if err != nil {
		t.Fatal(err)
	}
	write(base + security + "psk-file=/not/used\n")
	refuse()
	write(base + strings.ReplaceAll(security, "security=mutual-tls", "security=experimental-hmac"))
	refuse()
	write(strings.ReplaceAll(base, cluster, strings.Repeat("ac", 16)) + security)
	refuse()
	write(base + ca.leaf(t, root, strings.Repeat("99", 16), cluster))
	refuse()
	write(base + security)
	key := filepath.Join(root, id+".key")
	if err := os.Chmod(key, 0644); err != nil {
		t.Fatal(err)
	}
	refuse()
	if err := os.Chmod(key, 0600); err != nil {
		t.Fatal(err)
	}
	after, err := os.ReadFile(filepath.Join(state, "peer.id"))
	if err != nil || string(after) != string(before) {
		t.Fatal("failed TLS startup changed persistent identity")
	}
	if err := os.Rename(filepath.Join(state, "peer.id"), filepath.Join(root, "saved-id")); err != nil {
		t.Fatal(err)
	}
	refuse()
	if _, err := os.Stat(filepath.Join(state, "peer.id")); !os.IsNotExist(err) {
		t.Fatal("TLS startup generated a replacement identity")
	}
}
