//go:build !windows

package main

import (
	"log"
	"net"
)

func configureUDPSocket(connection *net.UDPConn, logger *log.Logger) {
	if err := connection.SetReadBuffer(defaultUDPSocketBufferBytes); err != nil {
		logger.Printf("warning: failed to raise UDP read buffer to %d bytes: %v", defaultUDPSocketBufferBytes, err)
	}
	if err := connection.SetWriteBuffer(defaultUDPSocketBufferBytes); err != nil {
		logger.Printf("warning: failed to raise UDP write buffer to %d bytes: %v", defaultUDPSocketBufferBytes, err)
	}
}
