//go:build android

package native

/*
#cgo LDFLAGS: -ldl
#include <stdlib.h>
#include "../../bridge/vtech_native.h"
*/
import "C"

import "unsafe"

// Run executes the C TUTK/media bridge in the current bionic process.
func Run(uid, password string, duration int) int {
	cUID := C.CString(uid)
	defer C.free(unsafe.Pointer(cUID))
	cPassword := C.CString(password)
	defer C.free(unsafe.Pointer(cPassword))

	return int(C.vtech_bridge_run(cUID, cPassword, C.int(duration)))
}
