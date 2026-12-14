package cloud

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"strings"
	"unicode"
)

// ImportLoginRequest reads the two installation-local headers that cannot be
// recovered from libsecrets.so and stores them in the protected cloud state.
// Header values are never returned or included in errors.
func ImportLoginRequest(capturePath, statePath string) error {
	if capturePath == "" {
		return errors.New("capture path is required")
	}
	if statePath == "" {
		statePath = DefaultStatePath
	}
	file, err := os.Open(capturePath)
	if err != nil {
		return fmt.Errorf("open login request capture: %w", err)
	}
	defer file.Close()

	var authorization, deviceUUID string
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 4096), 1<<20)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		name, value, ok := strings.Cut(line, ":")
		if !ok {
			continue
		}
		value = strings.TrimSpace(value)
		switch strings.ToLower(strings.TrimSpace(name)) {
		case "authorization":
			if err := setImportedValue(&authorization, value); err != nil {
				return fmt.Errorf("authorization header: %w", err)
			}
		case "x-mobile-notification-id":
			if err := setImportedValue(&deviceUUID, value); err != nil {
				return fmt.Errorf("device header: %w", err)
			}
		}
	}
	if err := scanner.Err(); err != nil {
		return fmt.Errorf("read login request capture: %w", err)
	}
	if !validImportedValue(authorization, 20, 4096) || !validImportedValue(deviceUUID, 4, 256) {
		return errors.New("login request capture does not contain valid authorization and x-mobile-notification-id headers")
	}

	state, err := loadState(statePath)
	if err != nil {
		return err
	}
	if state.MerchantAuthorization != "" && state.MerchantAuthorization != authorization {
		return errors.New("captured authorization differs from existing cloud state; use a separate state file")
	}
	if state.DeviceUUID != "" && state.DeviceUUID != deviceUUID {
		return errors.New("captured device UUID differs from existing cloud state; use a separate state file")
	}
	state.MerchantAuthorization = authorization
	state.DeviceUUID = deviceUUID
	return saveState(statePath, state)
}

func setImportedValue(target *string, value string) error {
	if *target != "" && *target != value {
		return errors.New("capture contains conflicting values")
	}
	*target = value
	return nil
}

func validImportedValue(value string, minimum, maximum int) bool {
	if len(value) < minimum || len(value) > maximum {
		return false
	}
	for _, character := range value {
		if unicode.IsSpace(character) || character < 0x21 || character > 0x7e {
			return false
		}
	}
	return true
}
