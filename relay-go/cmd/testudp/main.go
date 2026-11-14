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
	"sync/atomic"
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

func runProxy(ctx context.Context, front *net.UDPConn, back *net.UDPConn, dropData bool, rebindAfter time.Duration) error {
	defer front.Close()
	defer back.Close()
	var alternate *net.UDPConn
	if rebindAfter > 0 {
		var err error
		alternate, err = net.DialUDP("udp", nil, back.RemoteAddr().(*net.UDPAddr))
		if err != nil {
			return err
		}
		defer alternate.Close()
	}
	closeSockets := func() {
		_ = front.Close()
		_ = back.Close()
		if alternate != nil {
			_ = alternate.Close()
		}
	}
	stop := context.AfterFunc(ctx, func() {
		closeSockets()
	})
	defer stop()
	var mutex sync.Mutex
	var client *net.UDPAddr
	var rebound atomic.Bool
	started := time.Now()
	readers := []*net.UDPConn{front, back}
	if alternate != nil {
		readers = append(readers, alternate)
	}
	results := make(chan error, len(readers))
	for _, reader := range readers {
		go func(reader *net.UDPConn) {
			upstream := reader == front
			buffer := make([]byte, dataplane.MaximumDatagramSize+1)
			for {
				var count int
				var source *net.UDPAddr
				var err error
				if upstream {
					count, source, err = front.ReadFromUDP(buffer)
				} else {
					count, err = reader.Read(buffer)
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
					if alternate != nil && time.Since(started) >= rebindAfter && rebound.CompareAndSwap(false, true) {
						fmt.Println("Test UDP proxy rebound")
					}
					writer := back
					if rebound.Load() {
						writer = alternate
					}
					_, err = writer.Write(buffer[:count])
				} else {
					if (reader == alternate) != rebound.Load() {
						continue
					}
					_, err = front.WriteToUDP(buffer[:count], destination)
				}
				if err != nil {
					results <- err
					return
				}
			}
		}(reader)
	}
	firstError := <-results
	closeSockets()
	for index := 1; index < len(readers); index++ {
		<-results
	}
	if ctx.Err() != nil || errors.Is(firstError, net.ErrClosed) {
		return nil
	}
	return firstError
}

func main() {
	listen := flag.String("address", "127.0.0.1:39202", "loopback UDP listener")
	target := flag.String("target", "127.0.0.1:39201", "loopback kturn UDP listener")
	dropData := flag.Bool("drop-data", false, "drop DATA while forwarding authenticated HELLO/READY")
	rebindAfter := flag.Duration("rebind-after", 0, "change the upstream NAT mapping after this duration")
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
	if err := runProxy(ctx, front, back, *dropData, *rebindAfter); err != nil {
		log.Fatal(err)
	}
}
