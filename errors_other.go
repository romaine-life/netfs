//go:build !windows

package netfs

// Transient says whether err is a network failure that may pass. Only Windows' file
// share errors are classified; elsewhere every error is an answer, made once.
func Transient(error) bool { return false }

// mappedTo is the share a drive letter is mapped to; there are none off Windows.
func mappedTo(string) string { return "" }
