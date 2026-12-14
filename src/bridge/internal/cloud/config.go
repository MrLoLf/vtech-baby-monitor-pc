package cloud

// GetenvFunc makes environment configuration testable.
type GetenvFunc func(string) string

// ConfigFromEnvironment reads cloud configuration from environment variables.
// Secrets are never accepted through command-line arguments.
func ConfigFromEnvironment(getenv GetenvFunc) (Config, error) {
	return Config{
		GatewayURL:      getenv("VTECH_CLOUD_GATEWAY_URL"),
		MerchantURL:     getenv("VTECH_CLOUD_MERCHANT_URL"),
		AM1URL:          getenv("VTECH_CLOUD_AM1_URL"),
		ClientID:        getenv("VTECH_CLOUD_CLIENT_ID"),
		ClientSecret:    getenv("VTECH_CLOUD_CLIENT_SECRET"),
		MerchantID:      getenv("VTECH_CLOUD_MERCHANT_ID"),
		AccountEmail:    getenv("VTECH_CLOUD_EMAIL"),
		AccountPassword: getenv("VTECH_CLOUD_PASSWORD"),
		AuthKey:         getenv("VTECH_AUTHKEY"),
		DeviceName:      getenv("VTECH_CLOUD_DEVICE_NAME"),
		StatePath:       getenv("VTECH_CLOUD_STATE_FILE"),
	}, nil
}
