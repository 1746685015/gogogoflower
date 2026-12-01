//go:build windows

package main

import (
	"context"
	"log"
)

func watchCertificateReload(context.Context, func() error, *log.Logger) {
	// Windows relies on the automatic mtime check inside GetCertificate.
}
