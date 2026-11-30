package netfs

import (
	"errors"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

// transient are Windows' errors for a network path that may answer a moment later.
// Not-found, access denied, a refused logon and a share name the server doesn't have
// are answers, so they are not among them.
var transient = map[syscall.Errno]bool{
	windows.ERROR_REM_NOT_LIST:          true, // 51: the remote computer is not available
	windows.ERROR_BAD_NETPATH:           true, // 53: the network path was not found
	windows.ERROR_NETWORK_BUSY:          true, // 54
	windows.ERROR_DEV_NOT_EXIST:         true, // 55: the network resource is no longer available
	windows.ERROR_BAD_NET_RESP:          true, // 58: the server can't do the request now
	windows.ERROR_UNEXP_NET_ERR:         true, // 59: an unexpected network error occurred
	windows.ERROR_NETNAME_DELETED:       true, // 64: the network name is no longer available
	windows.ERROR_SEM_TIMEOUT:           true, // 121: the semaphore timeout period has expired
	windows.ERROR_VC_DISCONNECTED:       true, // 240: the session was canceled
	windows.ERROR_CONNECTION_UNAVAIL:    true, // 1201
	windows.ERROR_NO_NETWORK:            true, // 1222
	windows.ERROR_CONNECTION_REFUSED:    true, // 1225
	windows.ERROR_GRACEFUL_DISCONNECT:   true, // 1226
	windows.ERROR_CONNECTION_INVALID:    true, // 1229
	windows.ERROR_NETWORK_UNREACHABLE:   true, // 1231
	windows.ERROR_HOST_UNREACHABLE:      true, // 1232
	windows.ERROR_PORT_UNREACHABLE:      true, // 1234
	windows.ERROR_REQUEST_ABORTED:       true, // 1235
	windows.ERROR_CONNECTION_ABORTED:    true, // 1236
	windows.ERROR_TIMEOUT:               true, // 1460
	windows.ERROR_NETWORK_NOT_AVAILABLE: true, // 5035
}

// Transient says whether err is a network failure that may pass.
func Transient(err error) bool {
	var errno syscall.Errno
	return errors.As(err, &errno) && transient[errno]
}

var wnetGetConnection = windows.NewLazySystemDLL("mpr.dll").NewProc("WNetGetConnectionW")

// mappedTo is the share a drive letter is mapped to, or "" for a local drive.
func mappedTo(drive string) string {
	local, err := windows.UTF16PtrFromString(drive)
	if err != nil || wnetGetConnection.Find() != nil {
		return ""
	}
	buf := make([]uint16, 1024)
	n := uint32(len(buf))
	if r, _, _ := wnetGetConnection.Call(uintptr(unsafe.Pointer(local)), uintptr(unsafe.Pointer(&buf[0])), uintptr(unsafe.Pointer(&n))); r != 0 {
		return ""
	}
	return windows.UTF16ToString(buf)
}
