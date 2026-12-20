package main

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
)

func TestReadyRequiresOwnListenerAndCompletedBootstrap(t *testing.T) {
	const addr = "127.0.0.1:9050"
	tests := []struct {
		progress string
		listener string
		want     bool
	}{
		{"PROGRESS=100", "127.0.0.1:9050", true},
		{"PROGRESS=10", "127.0.0.1:9050", false},
		{"PROGRESS=100", "127.0.0.1:19050", false},
		{"PROGRESS=100", "0.0.0.0:9050", false},
	}
	for _, tc := range tests {
		lines := []string{
			"status/bootstrap-phase=NOTICE BOOTSTRAP " + tc.progress,
			"net/listeners/socks=\"" + tc.listener + "\"",
		}
		if got := torIsReady(lines, addr); got != tc.want {
			t.Errorf("torIsReady(%v) = %v, want %v", lines, got, tc.want)
		}
	}
}

func TestClientArgsPreserveBoundariesAndRequireProxy(t *testing.T) {
	path, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	cmd, err := clientCommand(path, []string{"--proxy-server={socks}", "one argument & another word"}, "127.0.0.1:9050")
	if err != nil {
		t.Fatal(err)
	}
	want := []string{path, "--proxy-server=socks5://127.0.0.1:9050", "one argument & another word"}
	if !reflect.DeepEqual(cmd.Args, want) {
		t.Fatalf("arguments = %q, want %q", cmd.Args, want)
	}
	if _, err := clientCommand(path, []string{"--other"}, "127.0.0.1:9050"); err == nil {
		t.Fatal("accepted a client without a proxy argument")
	}
}

func TestBridgeImportKeepsTransportAndRejectsTorDirectives(t *testing.T) {
	path := filepath.Join(t.TempDir(), "Мои мосты.txt")
	text := "\ufeff# Bridges\r\nBridge obfs4 192.0.2.10:443 cert=test iat-mode=0\r\n[2001:db8::10]:9001\r\n"
	if err := os.WriteFile(path, []byte(text), 0600); err != nil {
		t.Fatal(err)
	}
	lines, transports, err := loadBridges(path)
	if err != nil || len(lines) != 2 || !reflect.DeepEqual(transports, []string{"obfs4"}) {
		t.Fatalf("bridge import: lines = %v, transports = %v, error = %v", lines, transports, err)
	}
	if strings.Contains(torPath(path), `\\`) || !strings.HasPrefix(torPath(path), `"`) {
		t.Errorf("Tor path not quoted with forward separators: %s", torPath(path))
	}
	if err := os.WriteFile(path, []byte("192.0.2.10:443\nSocksPort 0.0.0.0:9050\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, _, err := loadBridges(path); err == nil {
		t.Fatal("accepted a Tor directive as a bridge")
	}
}

func TestTransportCommandUsesWorkingDirectory(t *testing.T) {
	directory := filepath.Join(t.TempDir(), "Tor Expert Bundle", "tor")
	if got, err := transportCommand(filepath.Join(directory, "tor"), filepath.Join(directory, "pluggable_transports", "lyrebird")); err != nil || got != "./pluggable_transports/lyrebird" {
		t.Fatalf("transport command = %q, error = %v", got, err)
	}
}

func TestBundledSnowflakeProfile(t *testing.T) {
	dir := t.TempDir()
	profile := filepath.Join(dir, "pluggable_transports", "pt_config.json")
	if err := os.MkdirAll(filepath.Dir(profile), 0700); err != nil {
		t.Fatal(err)
	}
	input := `{"bridges":{"snowflake":["snowflake 192.0.2.10:443 fingerprint url=https://example.com/"],"obfs4":["obfs4 192.0.2.20:443"]}}`
	if err := os.WriteFile(profile, []byte(input), 0600); err != nil {
		t.Fatal(err)
	}
	want := []string{"Bridge snowflake 192.0.2.10:443 fingerprint url=https://example.com/"}
	lines, err := bundledSnowflake(filepath.Join(dir, "tor.exe"))
	if err != nil || !reflect.DeepEqual(lines, want) {
		t.Fatalf("bundledSnowflake = %v, %v, want %v", lines, err, want)
	}
}
