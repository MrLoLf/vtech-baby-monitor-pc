// Package cloud implements the VTech account and VSaaS API flow used to
// retrieve camera connection details. API credentials are supplied at runtime;
// this package does not embed vendor or account secrets.
package cloud

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"time"
)

const (
	DefaultGatewayURL    = "https://vsaas-gateway.kalayservice.com"
	DefaultMerchantURL   = "https://myvt1080p-api.vtech.com"
	DefaultAM1URL        = "https://myvtechbaby-am1.vtech.com"
	DefaultStatePath     = ".cloud-state.json"
	defaultDeviceName    = "vtech-vm901"
	defaultMerchantID    = "vt1080p"
	defaultUserAgent     = "okhttp/3.12.13"
	defaultTokenLifetime = 3 * time.Hour
)

// Config contains runtime-supplied API configuration. ClientID, ClientSecret,
// and MerchantAuthorization originate from the installed VTech application
// and must not be committed to source control.
type Config struct {
	GatewayURL            string
	MerchantURL           string
	AM1URL                string
	ClientID              string
	ClientSecret          string
	MerchantAuthorization string
	MerchantID            string
	AccountEmail          string
	AccountPassword       string
	AuthKey               string
	DeviceUUID            string
	DeviceName            string
	StatePath             string
	HTTPClient            *http.Client
	Now                   func() time.Time
}

// State contains rotating tokens and installation-local values. Account
// passwords are deliberately not persisted.
type State struct {
	RefreshToken          string `json:"refresh_token,omitempty"`
	AccessToken           string `json:"access_token,omitempty"`
	AccessExpiresAt       int64  `json:"access_expires_at,omitempty"`
	DeviceUUID            string `json:"device_uuid"`
	MerchantAuthorization string `json:"merchant_authorization,omitempty"`
	AuthKey               string `json:"authkey,omitempty"`
}

// Client performs the cloud flow and persists rotating state atomically.
type Client struct {
	cfg   Config
	state State
}

// New creates a client and persists its already trusted app device UUID in the
// mode-0600 state file.
func New(cfg Config) (*Client, error) {
	if cfg.GatewayURL == "" {
		cfg.GatewayURL = DefaultGatewayURL
	}
	if cfg.MerchantURL == "" {
		cfg.MerchantURL = DefaultMerchantURL
	}
	if cfg.AM1URL == "" {
		cfg.AM1URL = DefaultAM1URL
	}
	if cfg.DeviceName == "" {
		cfg.DeviceName = defaultDeviceName
	}
	if cfg.MerchantID == "" {
		cfg.MerchantID = defaultMerchantID
	}
	if cfg.StatePath == "" {
		cfg.StatePath = DefaultStatePath
	}
	if cfg.HTTPClient == nil {
		cfg.HTTPClient = &http.Client{Timeout: 20 * time.Second}
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}

	state, err := loadState(cfg.StatePath)
	if err != nil {
		return nil, err
	}
	changed := false
	if cfg.DeviceUUID != "" {
		if state.DeviceUUID != "" && state.DeviceUUID != cfg.DeviceUUID {
			return nil, errors.New("VTECH_CLOUD_DEVICE_UUID differs from cloud state; use the trusted UUID or a separate state file")
		}
		if state.DeviceUUID == "" {
			state.DeviceUUID = cfg.DeviceUUID
			changed = true
		}
	}
	if cfg.MerchantAuthorization != "" {
		if state.MerchantAuthorization != "" && state.MerchantAuthorization != cfg.MerchantAuthorization {
			return nil, errors.New("VTECH_CLOUD_MERCHANT_AUTH differs from cloud state; use a separate state file")
		}
		if state.MerchantAuthorization == "" {
			state.MerchantAuthorization = cfg.MerchantAuthorization
			changed = true
		}
	}
	if state.DeviceUUID == "" || state.MerchantAuthorization == "" {
		return nil, errors.New("cloud bootstrap is missing; import a decrypted official-app login request first")
	}
	if cfg.AuthKey != "" && state.AuthKey != cfg.AuthKey {
		state.AuthKey = cfg.AuthKey
		changed = true
	}
	client := &Client{cfg: cfg, state: state}
	if changed {
		if err := client.save(); err != nil {
			return nil, err
		}
	}
	return client, nil
}

// Login performs account search, account conversion, AM1 login, then VSaaS
// token exchange. Initial 2FA/trust must already have been completed manually.
func (c *Client) Login(ctx context.Context) error {
	if c.cfg.AccountEmail == "" || c.cfg.AccountPassword == "" {
		return errors.New("VTECH_CLOUD_EMAIL and VTECH_CLOUD_PASSWORD are required for login")
	}
	if err := c.requireTokenConfig(); err != nil {
		return err
	}

	email := map[string]string{"email": c.cfg.AccountEmail}
	if _, err := c.postJSON(ctx, c.cfg.MerchantURL+"/api/account/search", email, c.merchantHeaders()); err != nil {
		return fmt.Errorf("account search: %w", err)
	}
	account, err := c.postJSON(ctx, c.cfg.MerchantURL+"/api/account", email, c.merchantHeaders())
	if err != nil {
		return fmt.Errorf("account conversion: %w", err)
	}
	interimEmail := c.cfg.AccountEmail
	if converted, ok := account["converted_data"].(map[string]any); ok {
		if value, ok := converted["email"].(string); ok && value != "" {
			interimEmail = value
		}
	}

	login, err := c.postJSON(ctx, c.cfg.AM1URL+"/api/v2/account/login", map[string]string{
		"password":   c.cfg.AccountPassword,
		"deviceName": c.cfg.DeviceName,
		"uuid":       c.state.DeviceUUID,
		"email":      interimEmail,
		"platform":   "android",
	}, nil)
	if err != nil {
		return fmt.Errorf("AM1 login: %w", err)
	}
	refreshToken, _ := login["refresh_token"].(string)
	if refreshToken == "" {
		return errors.New("AM1 login did not return a refresh token; complete the initial 2FA/trust step in the official app")
	}

	tokens, err := c.exchangeToken(ctx, refreshToken)
	if err != nil {
		return fmt.Errorf("VSaaS token exchange: %w", err)
	}
	return c.applyTokens(tokens)
}

// Refresh rotates the single-use refresh token. If it is absent or rejected,
// Refresh falls back to Login when account credentials are available.
func (c *Client) Refresh(ctx context.Context) error {
	if c.state.RefreshToken == "" {
		return c.Login(ctx)
	}
	if err := c.requireTokenConfig(); err != nil {
		return err
	}
	tokens, err := c.exchangeToken(ctx, c.state.RefreshToken)
	if err == nil {
		err = c.applyTokens(tokens)
	}
	if err == nil {
		return nil
	}
	if c.cfg.AccountEmail != "" && c.cfg.AccountPassword != "" {
		if loginErr := c.Login(ctx); loginErr != nil {
			return fmt.Errorf("refresh rejected and login fallback failed: %w", loginErr)
		}
		return nil
	}
	return fmt.Errorf("refresh token exchange failed: %w", err)
}

// Devices returns the device records from VSaaS, refreshing first when the
// access token is near expiry.
func (c *Client) Devices(ctx context.Context) ([]map[string]any, error) {
	if c.state.AccessToken == "" || c.cfg.Now().Unix()+300 >= c.state.AccessExpiresAt {
		if err := c.Refresh(ctx); err != nil {
			return nil, err
		}
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, c.cfg.GatewayURL+"/api/v1/devices/", nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("Authorization", "Bearer "+c.state.AccessToken)
	response, err := c.doJSON(req)
	if err != nil {
		return nil, fmt.Errorf("devices request: %w", err)
	}
	result, ok := response["result"].([]any)
	if !ok {
		return nil, errors.New("devices response has no result list")
	}
	devices := make([]map[string]any, 0, len(result))
	for _, item := range result {
		if device, ok := item.(map[string]any); ok {
			devices = append(devices, device)
		}
	}
	return devices, nil
}

// Environment renders the first device as shell-safe bridge variables.
func (c *Client) Environment(ctx context.Context) (string, error) {
	devices, err := c.Devices(ctx)
	if err != nil {
		return "", err
	}
	if len(devices) == 0 {
		return "", errors.New("account has no cameras")
	}
	device := devices[0]
	uid, _ := device["uuid"].(string)
	info, _ := device["info"].(map[string]any)
	account, _ := info["username"].(string)
	password, _ := info["password"].(string)
	if account == "" {
		account = "admin"
	}
	if uid == "" || password == "" {
		return "", errors.New("device response is missing UID or AV password")
	}

	var output strings.Builder
	fmt.Fprintf(&output, "VTECH_UID=%s\n", ShellQuote(uid))
	fmt.Fprintf(&output, "VTECH_ACCOUNT=%s\n", ShellQuote(account))
	fmt.Fprintf(&output, "VTECH_PASSWORD=%s\n", ShellQuote(password))
	if c.state.AuthKey != "" {
		fmt.Fprintf(&output, "VTECH_AUTHKEY=%s\n", ShellQuote(c.state.AuthKey))
	}
	return output.String(), nil
}

func (c *Client) requireTokenConfig() error {
	if c.cfg.ClientID == "" || c.cfg.ClientSecret == "" {
		return errors.New("VTECH_CLOUD_CLIENT_ID and VTECH_CLOUD_CLIENT_SECRET are required")
	}
	return nil
}

func (c *Client) merchantHeaders() map[string]string {
	return map[string]string{
		"authorization":            c.state.MerchantAuthorization,
		"x-merchant-id":            c.cfg.MerchantID,
		"x-mobile-notification-id": c.state.DeviceUUID,
		"x-mobile-os":              "android9," + url.QueryEscape(c.cfg.DeviceName),
	}
}

func (c *Client) exchangeToken(ctx context.Context, refreshToken string) (map[string]any, error) {
	form := url.Values{
		"grant_type":    {"refresh_token"},
		"refresh_token": {refreshToken},
		"client_id":     {c.cfg.ClientID},
		"client_secret": {c.cfg.ClientSecret},
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, c.cfg.GatewayURL+"/vsaas/token/", strings.NewReader(form.Encode()))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	return c.doJSON(req)
}

func (c *Client) applyTokens(response map[string]any) error {
	accessToken, _ := response["access_token"].(string)
	refreshToken, _ := response["refresh_token"].(string)
	if accessToken == "" || refreshToken == "" {
		return errors.New("token response is missing access_token or refresh_token")
	}
	expiresIn, _ := response["expires_in"].(float64)
	if expiresIn <= 0 {
		expiresIn = defaultTokenLifetime.Seconds()
	}
	c.state.AccessToken = accessToken
	c.state.RefreshToken = refreshToken
	c.state.AccessExpiresAt = c.cfg.Now().Unix() + int64(expiresIn)
	return c.save()
}

func (c *Client) postJSON(ctx context.Context, endpoint string, payload any, headers map[string]string) (map[string]any, error) {
	body, err := json.Marshal(payload)
	if err != nil {
		return nil, err
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, endpoint, bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Content-Type", "application/json; charset=utf-8")
	req.Header.Set("User-Agent", defaultUserAgent)
	for name, value := range headers {
		req.Header.Set(name, value)
	}
	return c.doJSON(req)
}

func (c *Client) doJSON(req *http.Request) (map[string]any, error) {
	response, err := c.cfg.HTTPClient.Do(req)
	if err != nil {
		return nil, fmt.Errorf("request failed: %w", err)
	}
	defer response.Body.Close()
	if response.StatusCode < 200 || response.StatusCode >= 300 {
		_, _ = io.Copy(io.Discard, response.Body)
		return nil, fmt.Errorf("HTTP %d from %s", response.StatusCode, req.URL.Path)
	}
	var result map[string]any
	decoder := json.NewDecoder(io.LimitReader(response.Body, 4<<20))
	if err := decoder.Decode(&result); err != nil {
		return nil, fmt.Errorf("invalid JSON from %s", req.URL.Path)
	}
	return result, nil
}

func (c *Client) save() error {
	return saveState(c.cfg.StatePath, c.state)
}

// ShellQuote quotes a value for POSIX-compatible shells without exposing it as
// a command-line argument.
func ShellQuote(value string) string {
	return "'" + strings.ReplaceAll(value, "'", "'\"'\"'") + "'"
}
