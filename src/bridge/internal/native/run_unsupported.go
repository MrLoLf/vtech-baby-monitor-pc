//go:build !android

package native

// Run is unavailable outside the Android/bionic build used in Docker.
func Run(uid, password string, duration int) int {
	return 126
}
