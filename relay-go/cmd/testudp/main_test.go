package main

import (
	"bytes"
	"context"
	"net"
	"testing"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
)

func TestLoopbackOnly(t *testing.T) {
	for _, address := range []string{"0.0.0.0:0", "192.0.2.1:7", ":0"} {
		if _, err := loopbackAddress(address); err == nil {
			t.Fatalf("allowed non-loopback address %q", address)
		}
	}
}

func TestProxyForwardsHandshakeAndDropsData(t *testing.T) {
	for _, drop := range []bool{false, true} {
		func() {
			listener := func() *net.UDPConn {
				connection, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
				if err != nil {
					t.Fatal(err)
				}
				t.Cleanup(func() { _ = connection.Close() })
				return connection
			}
			front, target, client := listener(), listener(), listener()
			back, err := net.DialUDP("udp", nil, target.LocalAddr().(*net.UDPAddr))
			if err != nil {
				t.Fatal(err)
			}
			ctx, cancel := context.WithCancel(context.Background())
			done := make(chan error, 1)
			go func() { done <- runProxy(ctx, front, back, drop, 0) }()
			defer func() {
				cancel()
				select {
				case err := <-done:
					if err != nil {
						t.Error(err)
					}
				case <-time.After(time.Second):
					t.Error("proxy did not release workers")
				}
			}()
			for _, kind := range []dataplane.PacketType{dataplane.TypeDataHello, dataplane.TypeData} {
				packet, err := dataplane.Encode(dataplane.Envelope{
					Type: kind, RouteID: [16]byte{1}, Generation: 1, Sequence: 1, Payload: []byte{7},
				})
				if err != nil {
					t.Fatal(err)
				}
				_, _ = client.WriteToUDP(packet, front.LocalAddr().(*net.UDPAddr))
				_ = target.SetReadDeadline(time.Now().Add(200 * time.Millisecond))
				buffer := make([]byte, 1201)
				count, source, err := target.ReadFromUDP(buffer)
				if kind == dataplane.TypeData && drop {
					if err == nil {
						t.Fatal("DATA crossed blackhole")
					}
					continue
				}
				if err != nil || !bytes.Equal(packet, buffer[:count]) {
					t.Fatalf("proxy forward failed %v", err)
				}
				_, _ = target.WriteToUDP(packet, source)
				_ = client.SetReadDeadline(time.Now().Add(time.Second))
				count, _, err = client.ReadFromUDP(buffer)
				if err != nil || !bytes.Equal(packet, buffer[:count]) {
					t.Fatalf("proxy reply failed %v", err)
				}
			}
		}()
	}
}
