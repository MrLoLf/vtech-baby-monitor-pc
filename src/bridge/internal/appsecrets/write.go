package appsecrets

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

// WritePrivateFiles atomically writes the recovered license and cloud values
// with owner-only permissions. It never returns secret contents in errors.
func WritePrivateFiles(values Values, licensePath, cloudEnvPath string) error {
	if values.LicenseKey == "" || values.ClientID == "" || values.ClientSecret == "" {
		return fmt.Errorf("recovered application values are incomplete")
	}
	if err := requireIgnoredRepositoryPath(licensePath); err != nil {
		return fmt.Errorf("validate license output: %w", err)
	}
	if err := requireIgnoredRepositoryPath(cloudEnvPath); err != nil {
		return fmt.Errorf("validate cloud environment output: %w", err)
	}
	if err := writePrivateFile(licensePath, []byte(values.LicenseKey+"\n")); err != nil {
		return fmt.Errorf("write license output: %w", err)
	}
	cloud := "VTECH_CLOUD_CLIENT_ID=" + shellQuote(values.ClientID) + "\n" +
		"VTECH_CLOUD_CLIENT_SECRET=" + shellQuote(values.ClientSecret) + "\n"
	if err := writePrivateFile(cloudEnvPath, []byte(cloud)); err != nil {
		return fmt.Errorf("write cloud environment output: %w", err)
	}
	return nil
}

func writePrivateFile(path string, data []byte) error {
	if path == "" {
		return fmt.Errorf("output path is empty")
	}
	if err := requireIgnoredRepositoryPath(path); err != nil {
		return err
	}
	dir := filepath.Dir(path)
	if dir != "." {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			return err
		}
	}
	tmp, err := os.CreateTemp(dir, ".vtech-secret-*")
	if err != nil {
		return err
	}
	tmpPath := tmp.Name()
	keep := false
	defer func() {
		_ = tmp.Close()
		if !keep {
			_ = os.Remove(tmpPath)
		}
	}()
	if err := tmp.Chmod(0o600); err != nil {
		return err
	}
	if _, err := tmp.Write(data); err != nil {
		return err
	}
	if err := tmp.Sync(); err != nil {
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpPath, path); err != nil {
		return err
	}
	keep = true
	return os.Chmod(path, 0o600)
}

// requireIgnoredRepositoryPath prevents a generated credential from being
// written under a Git worktree unless that exact path is ignored. Paths outside
// a repository remain valid private outputs.
func requireIgnoredRepositoryPath(path string) error {
	absolute, err := filepath.Abs(path)
	if err != nil {
		return fmt.Errorf("resolve output path: %w", err)
	}
	probe := filepath.Dir(absolute)
	for {
		if _, statErr := os.Stat(probe); statErr == nil {
			break
		}
		parent := filepath.Dir(probe)
		if parent == probe {
			return nil
		}
		probe = parent
	}
	rootBytes, err := exec.Command("git", "-C", probe, "rev-parse", "--show-toplevel").Output()
	if err != nil {
		return nil // output is not inside a Git worktree
	}
	root := strings.TrimSpace(string(rootBytes))
	canonicalRoot, err := filepath.EvalSymlinks(root)
	if err != nil {
		return fmt.Errorf("resolve repository path: %w", err)
	}
	canonicalProbe, err := filepath.EvalSymlinks(probe)
	if err != nil {
		return fmt.Errorf("resolve output directory: %w", err)
	}
	suffix, err := filepath.Rel(probe, absolute)
	if err != nil {
		return fmt.Errorf("resolve output path: %w", err)
	}
	canonicalOutput := filepath.Join(canonicalProbe, suffix)
	relative, err := filepath.Rel(canonicalRoot, canonicalOutput)
	if err != nil || relative == ".." || strings.HasPrefix(relative, ".."+string(filepath.Separator)) {
		return nil
	}
	check := exec.Command("git", "-C", canonicalRoot, "check-ignore", "--quiet", "--no-index", "--", canonicalOutput)
	if err := check.Run(); err != nil {
		return fmt.Errorf("refusing secret output inside repository because the path is not gitignored: %s", relative)
	}
	return nil
}

func shellQuote(value string) string {
	return "'" + strings.ReplaceAll(value, "'", "'\"'\"'") + "'"
}
