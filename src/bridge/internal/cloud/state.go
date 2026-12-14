package cloud

import (
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
)

func loadState(path string) (State, error) {
	var state State
	data, err := os.ReadFile(path)
	if errors.Is(err, fs.ErrNotExist) {
		return state, nil
	}
	if err != nil {
		return state, fmt.Errorf("read cloud state: %w", err)
	}
	if err := os.Chmod(path, 0o600); err != nil {
		return state, fmt.Errorf("protect cloud state: %w", err)
	}
	if err := json.Unmarshal(data, &state); err != nil {
		return state, errors.New("cloud state is not valid JSON")
	}
	return state, nil
}

func saveState(path string, state State) error {
	dir := filepath.Dir(path)
	if dir != "." {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			return fmt.Errorf("create cloud state directory: %w", err)
		}
	}
	data, err := json.MarshalIndent(state, "", "  ")
	if err != nil {
		return fmt.Errorf("encode cloud state: %w", err)
	}
	data = append(data, '\n')

	tmp, err := os.CreateTemp(dir, ".cloud-state-*")
	if err != nil {
		return fmt.Errorf("create cloud state: %w", err)
	}
	tmpPath := tmp.Name()
	removeTemp := true
	defer func() {
		if removeTemp {
			_ = os.Remove(tmpPath)
		}
	}()
	if err := tmp.Chmod(0o600); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("protect cloud state: %w", err)
	}
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("write cloud state: %w", err)
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("sync cloud state: %w", err)
	}
	if err := tmp.Close(); err != nil {
		return fmt.Errorf("close cloud state: %w", err)
	}
	if err := os.Rename(tmpPath, path); err != nil {
		return fmt.Errorf("replace cloud state: %w", err)
	}
	removeTemp = false
	if err := os.Chmod(path, 0o600); err != nil {
		return fmt.Errorf("protect cloud state: %w", err)
	}
	return nil
}
