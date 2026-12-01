//go:build windows

package main

import (
	"log"
	"net"
	"syscall"
	"unsafe"
)

const sioUDPConnReset = 0x9800000C

func configureUDPSocket(connection *net.UDPConn, logger *log.Logger) {
	if err := connection.SetReadBuffer(defaultUDPSocketBufferBytes); err != nil {
		logger.Printf("warning: failed to raise UDP read buffer to %d bytes: %v", defaultUDPSocketBufferBytes, err)
	}
	if err := connection.SetWriteBuffer(defaultUDPSocketBufferBytes); err != nil {
		logger.Printf("warning: failed to raise UDP write buffer to %d bytes: %v", defaultUDPSocketBufferBytes, err)
	}
	rawConn, err := connection.SyscallConn()
	if err != nil {
		return
	}
	var ioctlErr error
	_ = rawConn.Control(func(fd uintptr) {
		var disable uint32 = 0
		var bytesReturned uint32
		ioctlErr = syscall.WSAIoctl(
			syscall.Handle(fd),
			sioUDPConnReset,
			(*byte)(unsafe.Pointer(&disable)),
			uint32(unsafe.Sizeof(disable)),
			nil,
			0,
			&bytesReturned,
			nil,
			0,
		)
	})
	if ioctlErr != nil {
		logger.Printf("warning: failed to disable SIO_UDP_CONNRESET on UDP socket: %v", ioctlErr)
	}
}
