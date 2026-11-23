package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/http"
	"strconv"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/relay"
)

const healthTimeout = 2 * time.Second

type planeReadiness struct {
	ControlReady bool `json:"control_ready"`
	DataReady    bool `json:"data_ready"`
}

type healthStatistics struct {
	planeReadiness
	Control relay.Statistics     `json:"control"`
	Data    dataplane.Statistics `json:"udp"`
}

func parseHealthAddress(address string) (*net.TCPAddr, error) {
	if address == "" {
		return nil, nil
	}
	host, portText, err := net.SplitHostPort(address)
	if err != nil {
		return nil, errors.New("health address requires a loopback IP:port")
	}
	ip := net.ParseIP(host)
	port, err := strconv.ParseUint(portText, 10, 16)
	if !ip.IsLoopback() || err != nil {
		return nil, errors.New("health address requires a loopback IP and numeric port")
	}
	return &net.TCPAddr{IP: ip, Port: int(port)}, nil
}

func newHealthHandler(ctx context.Context, control *relay.Server, data *dataplane.Server) http.Handler {
	readiness := func() planeReadiness {
		if ctx.Err() != nil {
			return planeReadiness{}
		}
		return planeReadiness{ControlReady: control.Ready(), DataReady: data.Ready()}
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /livez", func(writer http.ResponseWriter, _ *http.Request) {
		writer.Header().Set("Content-Type", "text/plain; charset=utf-8")
		_, _ = writer.Write([]byte("ok\n"))
	})
	mux.HandleFunc("GET /readyz", func(writer http.ResponseWriter, _ *http.Request) {
		state := readiness()
		status := http.StatusOK
		if !state.ControlReady || !state.DataReady {
			status = http.StatusServiceUnavailable
		}
		writeHealthJSON(writer, status, state)
	})
	mux.HandleFunc("GET /stats", func(writer http.ResponseWriter, _ *http.Request) {
		writeHealthJSON(writer, http.StatusOK, healthStatistics{
			planeReadiness: readiness(),
			Control:        control.Statistics(),
			Data:           data.Statistics(),
		})
	})
	return mux
}

func writeHealthJSON(writer http.ResponseWriter, status int, value any) {
	writer.Header().Set("Content-Type", "application/json")
	writer.Header().Set("Cache-Control", "no-store")
	writer.WriteHeader(status)
	_ = json.NewEncoder(writer).Encode(value)
}

func serveHealth(ctx context.Context, listener net.Listener, control *relay.Server, data *dataplane.Server) error {
	server := &http.Server{
		Handler:           newHealthHandler(ctx, control, data),
		ReadHeaderTimeout: healthTimeout,
		ReadTimeout:       healthTimeout,
		WriteTimeout:      healthTimeout,
		IdleTimeout:       healthTimeout,
		MaxHeaderBytes:    4096,
	}
	stopContextClose := context.AfterFunc(ctx, func() {
		_ = server.Close()
	})
	defer func() {
		if stopContextClose() {
			_ = server.Close()
		}
	}()
	if err := server.Serve(listener); !errors.Is(err, http.ErrServerClosed) {
		return fmt.Errorf("serve local health queries: %w", err)
	}
	return nil
}
