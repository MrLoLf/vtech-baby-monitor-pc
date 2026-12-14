package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"strconv"

	"github.com/Termina1/vtech-vm901-home-assistant/internal/appsecrets"
	"github.com/Termina1/vtech-vm901-home-assistant/internal/cloud"
	"github.com/Termina1/vtech-vm901-home-assistant/internal/native"
)

type streamConfig struct {
	UID      string
	Password string
	Duration int
}

type getenvFunc func(string) string

func configFrom(args []string, getenv getenvFunc, stderr io.Writer) (streamConfig, error) {
	if len(args) == 0 || args[0] != "stream" {
		return streamConfig{}, errors.New("usage: vtech-vm901 stream [--duration seconds]")
	}

	duration := 0
	if raw := getenv("VTECH_DURATION"); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed < 0 {
			return streamConfig{}, errors.New("VTECH_DURATION must be a non-negative integer")
		}
		duration = parsed
	}

	cfg := streamConfig{
		UID:      getenv("VTECH_UID"),
		Password: getenv("VTECH_PASSWORD"),
		Duration: duration,
	}
	flags := flag.NewFlagSet("stream", flag.ContinueOnError)
	flags.SetOutput(stderr)
	// Credentials intentionally have no command-line flags: argv is visible to
	// other processes. Supply them through the container environment/secrets.
	flags.IntVar(&cfg.Duration, "duration", cfg.Duration, "stream duration in seconds; 0 runs forever")
	if err := flags.Parse(args[1:]); err != nil {
		return streamConfig{}, err
	}
	if flags.NArg() != 0 {
		return streamConfig{}, errors.New("unexpected positional arguments")
	}
	if cfg.UID == "" || cfg.UID == "changeme" {
		return streamConfig{}, errors.New("VTECH_UID is required")
	}
	if cfg.Password == "" || cfg.Password == "changeme" {
		return streamConfig{}, errors.New("VTECH_PASSWORD is required")
	}
	if cfg.Duration < 0 {
		return streamConfig{}, errors.New("duration must be non-negative")
	}
	if getenv("VTECH_LICENSE_KEY_FILE") == "" {
		return streamConfig{}, errors.New("VTECH_LICENSE_KEY_FILE is required")
	}
	return cfg, nil
}

func run(args []string, getenv getenvFunc, stdout, stderr io.Writer) int {
	if len(args) > 0 && args[0] == "cloud" {
		return runCloud(args[1:], getenv, stdout, stderr)
	}
	if len(args) > 0 && args[0] == "extract-app-secrets" {
		return runExtractAppSecrets(args[1:], stdout, stderr)
	}
	cfg, err := configFrom(args, getenv, stderr)
	if err != nil {
		fmt.Fprintf(stderr, "vtech-vm901: %v\n", err)
		return 2
	}
	return native.Run(cfg.UID, cfg.Password, cfg.Duration)
}

func runExtractAppSecrets(args []string, stdout, stderr io.Writer) int {
	flags := flag.NewFlagSet("extract-app-secrets", flag.ContinueOnError)
	flags.SetOutput(stderr)
	library := flags.String("library", "device_apk_libs/libsecrets.so", "path to ARM64 libsecrets.so")
	licenseOutput := flags.String("license-output", "LICENSE_KEY.txt", "private license output path")
	cloudEnvOutput := flags.String("cloud-env-output", ".env.cloud-generated", "private generated cloud environment path")
	if err := flags.Parse(args); err != nil {
		return 2
	}
	if flags.NArg() != 0 {
		fmt.Fprintln(stderr, "vtech-vm901: extract-app-secrets: unexpected positional arguments")
		return 2
	}
	values, err := appsecrets.ExtractFile(*library)
	if err == nil {
		err = appsecrets.WritePrivateFiles(values, *licenseOutput, *cloudEnvOutput)
	}
	if err != nil {
		fmt.Fprintf(stderr, "vtech-vm901: extract-app-secrets: %v\n", err)
		return 1
	}
	fmt.Fprintln(stdout, "application values recovered into private local files")
	return 0
}

func runCloud(args []string, getenv getenvFunc, stdout, stderr io.Writer) int {
	if len(args) > 0 && args[0] == "import-request" {
		flags := flag.NewFlagSet("cloud import-request", flag.ContinueOnError)
		flags.SetOutput(stderr)
		input := flags.String("input", "", "path to a decrypted official-app login request")
		if err := flags.Parse(args[1:]); err != nil {
			return 2
		}
		if flags.NArg() != 0 || *input == "" {
			fmt.Fprintln(stderr, "vtech-vm901: usage: vtech-vm901 cloud import-request --input PATH")
			return 2
		}
		if err := cloud.ImportLoginRequest(*input, getenv("VTECH_CLOUD_STATE_FILE")); err != nil {
			fmt.Fprintf(stderr, "vtech-vm901: cloud import-request: %v\n", err)
			return 1
		}
		fmt.Fprintln(stdout, "cloud bootstrap imported into private state")
		return 0
	}
	if len(args) != 1 {
		fmt.Fprintln(stderr, "vtech-vm901: usage: vtech-vm901 cloud <login|refresh|devices|env|import-request>")
		return 2
	}
	action := args[0]
	if action != "login" && action != "refresh" && action != "devices" && action != "env" {
		fmt.Fprintln(stderr, "vtech-vm901: usage: vtech-vm901 cloud <login|refresh|devices|env|import-request>")
		return 2
	}

	cfg, err := cloud.ConfigFromEnvironment(cloud.GetenvFunc(getenv))
	if err != nil {
		fmt.Fprintf(stderr, "vtech-vm901: cloud configuration: %v\n", err)
		return 2
	}
	client, err := cloud.New(cfg)
	if err != nil {
		fmt.Fprintf(stderr, "vtech-vm901: cloud state: %v\n", err)
		return 1
	}
	ctx := context.Background()
	switch action {
	case "login":
		err = client.Login(ctx)
	case "refresh":
		err = client.Refresh(ctx)
	case "devices":
		var devices []map[string]any
		devices, err = client.Devices(ctx)
		if err == nil {
			var data []byte
			data, err = json.MarshalIndent(devices, "", "  ")
			if err == nil {
				_, err = fmt.Fprintln(stdout, string(data))
			}
		}
	case "env":
		var output string
		output, err = client.Environment(ctx)
		if err == nil {
			_, err = io.WriteString(stdout, output)
		}
	}
	if err != nil {
		fmt.Fprintf(stderr, "vtech-vm901: cloud %s: %v\n", action, err)
		return 1
	}
	if action == "login" || action == "refresh" {
		fmt.Fprintln(stdout, "ok")
	}
	return 0
}

func main() {
	os.Exit(run(os.Args[1:], os.Getenv, os.Stdout, os.Stderr))
}
