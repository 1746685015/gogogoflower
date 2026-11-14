// testudp is a loopback-only, single-client UDP fault proxy for integration tests.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/signal"
	"sync"
	"syscall"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
)

func loopbackAddress(value string) (*net.UDPAddr, error) {
	address, err := net.ResolveUDPAddr("udp", value)
	if err != nil {
		return nil, err
	}
	if address.IP == nil || !address.IP.IsLoopback() {
		return nil, errors.New("test UDP proxy requires a loopback address")
	}
	return address, nil
}

func runProxy(ctx context.Context, front *net.UDPConn, back *net.UDPConn, dropData bool) error {
	defer front.Close()
	defer back.Close()
	stop := context.AfterFunc(ctx, func() {
		_ = front.Close()
		_ = back.Close()
	})
	defer stop()
	var mutex sync.Mutex
	var client *net.UDPAddr
	results := make(chan error, 2)
	for _, upstream := range []bool{false, true} {
		go func(upstream bool) {
			buffer := make([]byte, dataplane.MaximumDatagramSize+1)
			for {
				var count int
				var source *net.UDPAddr
				var err error
				if upstream {
					count, source, err = front.ReadFromUDP(buffer)
				} else {
					count, err = back.Read(buffer)
				}
				if err != nil {
					results <- err
					return
				}
				if count > dataplane.MaximumDatagramSize {
					continue
				}
				envelope, err := dataplane.Decode(buffer[:count])
				if err != nil {
					continue
				}
				mutex.Lock()
				if upstream && client == nil && envelope.Type == dataplane.TypeDataHello {
					client = source
				}
				destination := client
				mutex.Unlock()
				if destination == nil || (upstream && source.String() != destination.String()) ||
					(dropData && envelope.Type == dataplane.TypeData) {
					continue
				}
				if upstream {
					_, err = back.Write(buffer[:count])
				} else {
					_, err = front.WriteToUDP(buffer[:count], destination)
				}
				if err != nil {
					results <- err
					return
				}
			}
		}(upstream)
	}
	firstError := <-results
	_ = front.Close()
	_ = back.Close()
	<-results
	if ctx.Err() != nil || errors.Is(firstError, net.ErrClosed) {
		return nil
	}
	return firstError
}

func main() {
	listen := flag.String("address", "127.0.0.1:39202", "loopback UDP listener")
	target := flag.String("target", "127.0.0.1:39201", "loopback kturn UDP listener")
	dropData := flag.Bool("drop-data", false, "drop DATA while forwarding authenticated HELLO/READY")
	flag.Parse()
	frontAddress, err := loopbackAddress(*listen)
	if err != nil {
		log.Fatal(err)
	}
	backAddress, err := loopbackAddress(*target)
	if err != nil {
		log.Fatal(err)
	}
	front, err := net.ListenUDP("udp", frontAddress)
	if err != nil {
		log.Fatal(err)
	}
	back, err := net.DialUDP("udp", nil, backAddress)
	if err != nil {
		_ = front.Close()
		log.Fatal(err)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	ctx, cancel := context.WithTimeout(ctx, 2*time.Minute)
	defer cancel()
	fmt.Println("Test UDP proxy ready")
	if err := runProxy(ctx, front, back, *dropData); err != nil {
		log.Fatal(err)
	}
}
