package cloud

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

type cloudFixture struct {
	mu           sync.Mutex
	paths        []string
	tokenInputs  []string
	loginUUIDs   []string
	tokenCalls   int
	devicesCalls int
}

func (f *cloudFixture) handler(w http.ResponseWriter, r *http.Request) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.paths = append(f.paths, r.URL.Path)
	w.Header().Set("Content-Type", "application/json")
	switch r.URL.Path {
	case "/api/account/search":
		fmt.Fprint(w, `{}`)
	case "/api/account":
		fmt.Fprint(w, `{"converted_data":{"email":"converted@example.invalid"}}`)
	case "/api/v2/account/login":
		var body map[string]string
		_ = json.NewDecoder(r.Body).Decode(&body)
		f.loginUUIDs = append(f.loginUUIDs, body["uuid"])
		fmt.Fprint(w, `{"refresh_token":"am1-refresh"}`)
	case "/vsaas/token/":
		body, _ := io.ReadAll(r.Body)
		form, _ := url.ParseQuery(string(body))
		f.tokenInputs = append(f.tokenInputs, form.Get("refresh_token"))
		f.tokenCalls++
		fmt.Fprintf(w, `{"access_token":"access-%d","refresh_token":"refresh-%d","expires_in":3600}`, f.tokenCalls, f.tokenCalls)
	case "/api/v1/devices/":
		f.devicesCalls++
		fmt.Fprint(w, `{"result":[{"uuid":"camera'uid","info":{"username":"admin","password":"p'ass"}}]}`)
	default:
		http.NotFound(w, r)
	}
}

func newTestClient(t *testing.T, server *httptest.Server, fixture *cloudFixture) *Client {
	t.Helper()
	client, err := New(Config{
		GatewayURL:            server.URL,
		MerchantURL:           server.URL,
		AM1URL:                server.URL,
		ClientID:              "client-id",
		ClientSecret:          "client-secret",
		MerchantAuthorization: "merchant-auth",
		MerchantID:            "merchant-id",
		AccountEmail:          "person@example.invalid",
		AccountPassword:       "account-password",
		AuthKey:               "camera-auth",
		DeviceUUID:            "trusted-device-uuid",
		StatePath:             filepath.Join(t.TempDir(), "private", "state.json"),
		HTTPClient:            server.Client(),
		Now:                   func() time.Time { return time.Unix(1_700_000_000, 0) },
	})
	if err != nil {
		t.Fatal(err)
	}
	return client
}

func TestLoginRefreshDevicesAndEnvironment(t *testing.T) {
	fixture := &cloudFixture{}
	server := httptest.NewServer(http.HandlerFunc(fixture.handler))
	defer server.Close()
	client := newTestClient(t, server, fixture)

	if err := client.Login(context.Background()); err != nil {
		t.Fatal(err)
	}
	firstUUID := client.state.DeviceUUID
	if firstUUID != "trusted-device-uuid" {
		t.Fatalf("trusted device UUID was not loaded: %q", firstUUID)
	}
	if err := client.Refresh(context.Background()); err != nil {
		t.Fatal(err)
	}
	devices, err := client.Devices(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if len(devices) != 1 {
		t.Fatalf("got %d devices", len(devices))
	}
	output, err := client.Environment(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	for _, expected := range []string{
		"VTECH_UID='camera'\"'\"'uid'",
		"VTECH_ACCOUNT='admin'",
		"VTECH_PASSWORD='p'\"'\"'ass'",
		"VTECH_AUTHKEY='camera-auth'",
	} {
		if !strings.Contains(output, expected) {
			t.Errorf("environment missing %q: %q", expected, output)
		}
	}
	if got := fixture.tokenInputs; len(got) != 2 || got[0] != "am1-refresh" || got[1] != "refresh-1" {
		t.Fatalf("unexpected token rotation: %#v", got)
	}
	if len(fixture.loginUUIDs) != 1 || fixture.loginUUIDs[0] != firstUUID {
		t.Fatalf("login did not use trusted device UUID: %#v", fixture.loginUUIDs)
	}
	if fixture.devicesCalls != 2 {
		t.Fatalf("expected two device requests, got %d", fixture.devicesCalls)
	}

	info, err := os.Stat(client.cfg.StatePath)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("state mode is %o, want 600", info.Mode().Perm())
	}
	data, err := os.ReadFile(client.cfg.StatePath)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(data), client.cfg.AccountPassword) || strings.Contains(string(data), client.cfg.AccountEmail) {
		t.Fatal("account credentials were persisted")
	}
	var saved State
	if err := json.Unmarshal(data, &saved); err != nil {
		t.Fatal(err)
	}
	if saved.RefreshToken != "refresh-2" || saved.DeviceUUID != firstUUID {
		t.Fatalf("unexpected saved state: %#v", saved)
	}
	reopened, err := New(client.cfg)
	if err != nil {
		t.Fatal(err)
	}
	if reopened.state.DeviceUUID != firstUUID {
		t.Fatalf("trusted device UUID changed after reopen: %q != %q", reopened.state.DeviceUUID, firstUUID)
	}
}

func TestRefreshFallsBackToLogin(t *testing.T) {
	var mu sync.Mutex
	var paths []string
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		paths = append(paths, r.URL.Path)
		mu.Unlock()
		w.Header().Set("Content-Type", "application/json")
		switch r.URL.Path {
		case "/vsaas/token/":
			_ = r.ParseForm()
			if r.Form.Get("refresh_token") == "rejected-token" {
				fmt.Fprint(w, `{"error":"invalid_grant","secret":"must-not-leak"}`)
				return
			}
			fmt.Fprint(w, `{"access_token":"new-access","refresh_token":"new-refresh","expires_in":3600}`)
		case "/api/account/search":
			fmt.Fprint(w, `{}`)
		case "/api/account":
			fmt.Fprint(w, `{}`)
		case "/api/v2/account/login":
			fmt.Fprint(w, `{"refresh_token":"am1-refresh"}`)
		default:
			http.NotFound(w, r)
		}
	}))
	defer server.Close()

	statePath := filepath.Join(t.TempDir(), "state.json")
	if err := saveState(statePath, State{RefreshToken: "rejected-token", DeviceUUID: "trusted-device-uuid"}); err != nil {
		t.Fatal(err)
	}
	client, err := New(Config{
		GatewayURL: server.URL, MerchantURL: server.URL, AM1URL: server.URL,
		ClientID: "id", ClientSecret: "secret", MerchantAuthorization: "auth", MerchantID: "merchant",
		AccountEmail: "email", AccountPassword: "password", StatePath: statePath, HTTPClient: server.Client(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := client.Refresh(context.Background()); err != nil {
		t.Fatal(err)
	}
	if client.state.RefreshToken != "new-refresh" {
		t.Fatalf("fallback did not rotate token: %#v", client.state)
	}
	joined := strings.Join(paths, " ")
	for _, required := range []string{"/vsaas/token/", "/api/account/search", "/api/account", "/api/v2/account/login"} {
		if !strings.Contains(joined, required) {
			t.Errorf("fallback did not call %s: %s", required, joined)
		}
	}
}

func TestNewRequiresCloudBootstrap(t *testing.T) {
	statePath := filepath.Join(t.TempDir(), "state.json")
	if _, err := New(Config{StatePath: statePath}); err == nil || !strings.Contains(err.Error(), "cloud bootstrap") {
		t.Fatalf("expected bootstrap requirement, got %v", err)
	}
	client, err := New(Config{
		StatePath: statePath, DeviceUUID: "trusted-device-uuid", MerchantAuthorization: "merchant-authorization",
	})
	if err != nil {
		t.Fatal(err)
	}
	if client.state.DeviceUUID != "trusted-device-uuid" || client.state.MerchantAuthorization == "" {
		t.Fatalf("bootstrap was not persisted: %#v", client.state)
	}
	if _, err := New(Config{StatePath: statePath, DeviceUUID: "different-device-uuid"}); err == nil {
		t.Fatal("expected changed device UUID to be rejected")
	}
}

func TestImportLoginRequestStoresHeadersPrivately(t *testing.T) {
	const authorization = "fixture-merchant-authorization"
	const deviceUUID = "fixture-trusted-device-uuid"
	dir := t.TempDir()
	capturePath := filepath.Join(dir, "request.txt")
	statePath := filepath.Join(dir, "state.json")
	capture := "authorization: " + authorization + "\n" +
		"x-mobile-notification-id: " + deviceUUID + "\n"
	if err := os.WriteFile(capturePath, []byte(capture), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := ImportLoginRequest(capturePath, statePath); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(statePath)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("state mode = %o", info.Mode().Perm())
	}
	state, err := loadState(statePath)
	if err != nil {
		t.Fatal(err)
	}
	if state.MerchantAuthorization != authorization || state.DeviceUUID != deviceUUID {
		t.Fatal("imported headers did not match capture")
	}
	client, err := New(Config{StatePath: statePath})
	if err != nil {
		t.Fatal(err)
	}
	if client.state.MerchantAuthorization == "" || client.state.DeviceUUID == "" {
		t.Fatal("client did not load imported bootstrap")
	}
}

func TestImportLoginRequestDoesNotLeakHeadersInErrors(t *testing.T) {
	const privateValue = "fixture-private-authorization"
	path := filepath.Join(t.TempDir(), "request.txt")
	capture := "authorization: " + privateValue + "\n"
	if err := os.WriteFile(path, []byte(capture), 0o600); err != nil {
		t.Fatal(err)
	}
	err := ImportLoginRequest(path, filepath.Join(t.TempDir(), "state.json"))
	if err == nil {
		t.Fatal("incomplete capture was accepted")
	}
	if strings.Contains(err.Error(), privateValue) {
		t.Fatal("import error leaked a header value")
	}
}

func TestHTTPErrorRedactsResponseBody(t *testing.T) {
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		if r.URL.Path == "/api/account/search" || r.URL.Path == "/api/account" {
			fmt.Fprint(w, `{}`)
			return
		}
		w.WriteHeader(http.StatusUnauthorized)
		fmt.Fprint(w, `account-password secret-token`)
	}))
	defer server.Close()
	client := newTestClient(t, server, &cloudFixture{})
	err := client.Login(context.Background())
	if err == nil {
		t.Fatal("expected login failure")
	}
	for _, secret := range []string{"account-password", "secret-token", "person@example.invalid"} {
		if strings.Contains(err.Error(), secret) {
			t.Fatalf("error leaked %q: %v", secret, err)
		}
	}
}

func TestConfigFromEnvironment(t *testing.T) {
	values := map[string]string{
		"VTECH_CLOUD_EMAIL":         "person@example.invalid",
		"VTECH_CLOUD_PASSWORD":      "account-password",
		"VTECH_CLOUD_CLIENT_ID":     "client-id",
		"VTECH_CLOUD_CLIENT_SECRET": "client-secret",
	}
	cfg, err := ConfigFromEnvironment(func(key string) string { return values[key] })
	if err != nil {
		t.Fatal(err)
	}
	if cfg.AccountEmail != values["VTECH_CLOUD_EMAIL"] ||
		cfg.AccountPassword != values["VTECH_CLOUD_PASSWORD"] ||
		cfg.ClientID != values["VTECH_CLOUD_CLIENT_ID"] ||
		cfg.ClientSecret != values["VTECH_CLOUD_CLIENT_SECRET"] {
		t.Fatalf("unexpected environment config: %#v", cfg)
	}
}
