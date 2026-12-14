package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func env(values map[string]string) getenvFunc {
	return func(key string) string { return values[key] }
}

func validEnv() map[string]string {
	return map[string]string{
		"VTECH_UID":              "TEST-UID",
		"VTECH_PASSWORD":         "TEST-PASSWORD",
		"VTECH_LICENSE_KEY_FILE": "/private/LICENSE_KEY.txt",
	}
}

func TestConfigFromEnvironment(t *testing.T) {
	values := validEnv()
	values["VTECH_DURATION"] = "15"
	cfg, err := configFrom([]string{"stream"}, env(values), &bytes.Buffer{})
	if err != nil {
		t.Fatal(err)
	}
	if cfg.UID != "TEST-UID" || cfg.Password != "TEST-PASSWORD" || cfg.Duration != 15 {
		t.Fatalf("unexpected config: %#v", cfg)
	}
}

func TestDurationFlagOverridesEnvironmentWithoutCredentialFlags(t *testing.T) {
	cfg, err := configFrom(
		[]string{"stream", "--duration", "4"},
		env(validEnv()),
		&bytes.Buffer{},
	)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.UID != "TEST-UID" || cfg.Password != "TEST-PASSWORD" || cfg.Duration != 4 {
		t.Fatalf("unexpected config: %#v", cfg)
	}
}

func TestRejectsCredentialFlags(t *testing.T) {
	_, err := configFrom(
		[]string{"stream", "--password", "visible-in-argv"},
		env(validEnv()),
		&bytes.Buffer{},
	)
	if err == nil {
		t.Fatal("expected credential flag to be rejected")
	}
}

func TestMissingSecretDoesNotLeakOtherSecret(t *testing.T) {
	values := validEnv()
	delete(values, "VTECH_UID")
	var stderr bytes.Buffer
	_, err := configFrom([]string{"stream"}, env(values), &stderr)
	if err == nil {
		t.Fatal("expected validation error")
	}
	if strings.Contains(err.Error(), values["VTECH_PASSWORD"]) || strings.Contains(stderr.String(), values["VTECH_PASSWORD"]) {
		t.Fatal("password leaked in diagnostic")
	}
}

func TestRejectsUnknownMode(t *testing.T) {
	_, err := configFrom([]string{"unknown"}, env(validEnv()), &bytes.Buffer{})
	if err == nil {
		t.Fatal("expected usage error")
	}
}

func TestExtractAppSecretsRejectsInvalidELFWithoutLeakingContents(t *testing.T) {
	const contents = "fixture-private-content"
	library := filepath.Join(t.TempDir(), "libsecrets.so")
	if err := os.WriteFile(library, []byte(contents), 0o600); err != nil {
		t.Fatal(err)
	}
	var stdout, stderr bytes.Buffer
	code := run(
		[]string{"extract-app-secrets", "--library", library},
		env(map[string]string{}),
		&stdout,
		&stderr,
	)
	if code != 1 {
		t.Fatalf("exit code = %d, want 1", code)
	}
	if stdout.Len() != 0 || strings.Contains(stderr.String(), contents) {
		t.Fatal("extract command exposed private input")
	}
}

func TestCloudImportRequestWritesPrivateStateWithoutPrintingHeaders(t *testing.T) {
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
	var stdout, stderr bytes.Buffer
	code := run(
		[]string{"cloud", "import-request", "--input", capturePath},
		env(map[string]string{"VTECH_CLOUD_STATE_FILE": statePath}),
		&stdout,
		&stderr,
	)
	if code != 0 {
		t.Fatalf("exit code = %d: %s", code, stderr.String())
	}
	combined := stdout.String() + stderr.String()
	if strings.Contains(combined, authorization) || strings.Contains(combined, deviceUUID) {
		t.Fatal("import command printed private headers")
	}
	info, err := os.Stat(statePath)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("state mode = %o", info.Mode().Perm())
	}
}

func TestCloudRejectsSecretsOnCommandLine(t *testing.T) {
	const secret = "visible-in-argv"
	var stdout, stderr bytes.Buffer
	code := run(
		[]string{"cloud", "login", "--password", secret},
		env(map[string]string{}),
		&stdout,
		&stderr,
	)
	if code != 2 {
		t.Fatalf("exit code = %d, want 2", code)
	}
	if strings.Contains(stdout.String(), secret) || strings.Contains(stderr.String(), secret) {
		t.Fatal("command-line secret leaked in diagnostic")
	}
}
