//go:build !windows

package main

import (
	"context"
	"log"
	"os"
	"os/signal"
	"syscall"
)

func watchCertificateReload(ctx context.Context, reload func() error, logger *log.Logger) {
	signals := make(chan os.Signal, 1)
	signal.Notify(signals, syscall.SIGHUP)
	go func() {
		defer signal.Stop(signals)
		for {
			select {
			case <-ctx.Done():
				return
			case <-signals:
				if err := reload(); err != nil {
					logger.Printf("TLS certificate reload failed (keeping current certificate): %v", err)
				} else {
					logger.Print("TLS certificate reloaded")
				}
			}
		}
	}()
}
