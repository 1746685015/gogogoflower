package relay

import (
	"context"
	"crypto/rand"
	"crypto/tls"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/1746685015/gogogoflower/relay-go/internal/dataplane"
	"github.com/1746685015/gogogoflower/relay-go/internal/protocol"
	"github.com/1746685015/gogogoflower/relay-go/internal/session"
)

const (
	minimumKeyLength                      = 8
	maximumKeyLength                      = 128
	defaultMaximumConnections             = 1024
	defaultMaximumConnectionsPerIP        = 32
	defaultMaximumNewConnectionsPerMinute = 120
	defaultNewConnectionBurst             = 64
	defaultMaximumSessions                = 4096
	defaultMaximumSessionsPerServer       = 8
	defaultMaximumSessionsPerIP           = 16
	defaultAuthenticationFailureLimit     = 8
	defaultAuthenticationFailureWindow    = time.Minute
	defaultAuthenticationBackoff          = 5 * time.Second
	defaultMinimumPairingTokenLifetime    = 30 * time.Second
	defaultMaximumPairingTokenLifetime    = 15 * time.Minute
	defaultMaximumPairingTokenUses        = 8
	tlsHandshakeTimeout                   = 15 * time.Second
	preAuthTimeout                        = 15 * time.Second
	closeNotifyTimeout                    = 2 * time.Second
	closePendingWaitTimeout               = time.Second
	registerRotationBurst                 = 16.0
	registerRotationsPerMinute            = 30.0
)

var errCloseRequested = errors.New("endpoint requested session close")

type Config struct {
	Address                        string
	MaximumPayload                 uint32
	PairTimeout                    time.Duration
	IdleTimeout                    time.Duration
	WriteTimeout                   time.Duration
	DataAddress                    string
	DataRouteTTL                   time.Duration
	DataRegistry                   *dataplane.Registry
	TLSConfig                      *tls.Config
	MaximumConnections             int
	MaximumConnectionsPerIP        int
	MaximumNewConnectionsPerMinute int
	NewConnectionBurst             int
	MaximumSessions                int
	MaximumSessionsPerServer       int
	MaximumSessionsPerIP           int
	AuthenticationFailureLimit     int
	AuthenticationFailureWindow    time.Duration
	AuthenticationBackoff          time.Duration
	MinimumPairingTokenLifetime    time.Duration
	MaximumPairingTokenLifetime    time.Duration
	MaximumPairingTokenUses        int
	AllowLegacyPairing             bool
	DeviceOwnerStorePath           string
}

type ErrorResponse struct {
	Code    string
	Message string
}

type Statistics struct {
	ActiveConnections   int    `json:"active_connections"`
	AcceptedConnections uint64 `json:"accepted_connections_total"`
}

type Server struct {
	config     Config
	logger     *log.Logger
	sessions   *session.Manager
	serving    atomic.Bool
	nextID     atomic.Uint64
	endpoints  sync.Map
	waitGroup  sync.WaitGroup
	dataMutex          sync.Mutex
	dataRoutes         map[[16]byte][16]byte
	beforeOfferPublish func()
	deviceOwners       *deviceOwnerStore
	admission          *admissionController
}

type endpoint struct {
	id              uint64
	connection      net.Conn
	writerLockOnce  sync.Once
	writerLock      chan struct{}
	routeMutex      sync.Mutex
	closeOnce       sync.Once
	paired          atomic.Bool
	registeredAt    time.Time
	known           bool
	serverRole      bool
	addressKey      string
	sessionAdmitted bool
	helloComplete     bool
	helloRole         string
	registerChallenge string
	capabilities      uint64
	sessionBackend  atomic.Uint32
	maximumPayload  uint32
	forwardMutex    sync.Mutex
	forwardQueue    *forwardQueue
	forwardClosed   bool
	pendingMutex    sync.Mutex
	pendingCount    int
	pendingIdle     chan struct{}

	// Only the endpoint read loop applies REGISTER requests.
	lastRegisterRequestID uint64
	usesDeviceCode        bool
	devicePublicKey       [72]byte
	registerTokens        float64
	lastRegisterRefill    time.Time
}

func NewServer(config Config, logger *log.Logger) (*Server, error) {
	if err := applyResourceDefaults(&config); err != nil {
		return nil, err
	}
	if config.Address == "" {
		return nil, errors.New("relay address is required")
	}
	if config.AllowLegacyPairing && !isLoopbackListenAddress(config.Address) {
		return nil, errors.New("legacy pairing keys are restricted to an explicit loopback address")
	}
	if config.MaximumPayload == 0 {
		return nil, errors.New("maximum payload must be greater than zero")
	}
	if config.PairTimeout <= 0 {
		return nil, errors.New("pair timeout must be greater than zero")
	}
	if config.IdleTimeout <= 0 {
		return nil, errors.New("idle timeout must be greater than zero")
	}
	if config.WriteTimeout <= 0 {
		return nil, errors.New("write timeout must be greater than zero")
	}
	if config.TLSConfig != nil {
		if config.TLSConfig.MinVersion < tls.VersionTLS12 {
			return nil, errors.New("TLS 1.2 or newer is required")
		}
		config.TLSConfig = config.TLSConfig.Clone()
	}
	dataConfigured := config.DataRegistry != nil || config.DataAddress != "" || config.DataRouteTTL != 0
	if dataConfigured {
		if config.DataRegistry == nil {
			return nil, errors.New("data plane registry is required when data plane is enabled")
		}
		if config.DataAddress == "" {
			return nil, errors.New("data plane address is required when data plane is enabled")
		}
		if config.DataRouteTTL <= 0 {
			return nil, errors.New("data plane route TTL must be greater than zero")
		}
	}
	if logger == nil {
		logger = log.New(io.Discard, "", 0)
	}
	ownerStore, err := newDeviceOwnerStore(config.DeviceOwnerStorePath)
	if err != nil {
		return nil, err
	}

	return &Server{
		config: config,
		logger: logger,
		sessions: session.NewManagerWithLimits(
			config.MaximumSessions,
			config.MaximumSessionsPerServer,
		),
		dataRoutes:   make(map[[16]byte][16]byte),
		deviceOwners: ownerStore,
		admission:    newAdmissionController(config),
	}, nil
}

func applyResourceDefaults(config *Config) error {
	if config.MaximumConnections < 0 || config.MaximumConnectionsPerIP < 0 ||
		config.MaximumNewConnectionsPerMinute < 0 || config.NewConnectionBurst < 0 ||
		config.MaximumSessions < 0 || config.MaximumSessionsPerServer < 0 ||
		config.MaximumSessionsPerIP < 0 ||
		config.AuthenticationFailureLimit < 0 ||
		config.AuthenticationFailureWindow < 0 || config.AuthenticationBackoff < 0 ||
		config.MinimumPairingTokenLifetime < 0 || config.MaximumPairingTokenLifetime < 0 ||
		config.MaximumPairingTokenUses < 0 {
		return errors.New("resource limits must not be negative")
	}
	if config.MaximumConnections == 0 {
		config.MaximumConnections = defaultMaximumConnections
	}
	if config.MaximumConnectionsPerIP == 0 {
		config.MaximumConnectionsPerIP = defaultMaximumConnectionsPerIP
	}
	if config.MaximumNewConnectionsPerMinute == 0 {
		config.MaximumNewConnectionsPerMinute = defaultMaximumNewConnectionsPerMinute
	}
	if config.NewConnectionBurst == 0 {
		config.NewConnectionBurst = defaultNewConnectionBurst
	}
	if config.MaximumSessions == 0 {
		config.MaximumSessions = defaultMaximumSessions
	}
	if config.MaximumSessionsPerServer == 0 {
		config.MaximumSessionsPerServer = defaultMaximumSessionsPerServer
		if config.MaximumSessionsPerServer > config.MaximumSessions {
			config.MaximumSessionsPerServer = config.MaximumSessions
		}
	}
	if config.MaximumSessionsPerIP == 0 {
		config.MaximumSessionsPerIP = defaultMaximumSessionsPerIP
		if config.MaximumSessionsPerIP > config.MaximumSessions {
			config.MaximumSessionsPerIP = config.MaximumSessions
		}
	}
	if config.AuthenticationFailureLimit == 0 {
		config.AuthenticationFailureLimit = defaultAuthenticationFailureLimit
	}
	if config.AuthenticationFailureWindow == 0 {
		config.AuthenticationFailureWindow = defaultAuthenticationFailureWindow
	}
	if config.AuthenticationBackoff == 0 {
		config.AuthenticationBackoff = defaultAuthenticationBackoff
	}
	if config.MinimumPairingTokenLifetime == 0 {
		config.MinimumPairingTokenLifetime = defaultMinimumPairingTokenLifetime
	}
	if config.MaximumPairingTokenLifetime == 0 {
		config.MaximumPairingTokenLifetime = defaultMaximumPairingTokenLifetime
	}
	if config.MaximumPairingTokenUses == 0 {
		config.MaximumPairingTokenUses = defaultMaximumPairingTokenUses
	}
	if config.MaximumConnectionsPerIP > config.MaximumConnections {
		return errors.New("per-IP connection limit must not exceed the global connection limit")
	}
	if config.MaximumSessionsPerServer > config.MaximumSessions {
		return errors.New("per-server session limit must not exceed the global session limit")
	}
	if config.MaximumSessionsPerIP > config.MaximumSessions {
		return errors.New("per-IP session limit must not exceed the global session limit")
	}
	if config.MinimumPairingTokenLifetime > config.MaximumPairingTokenLifetime {
		return errors.New("minimum pairing token lifetime must not exceed the maximum lifetime")
	}
	return nil
}

func (server *Server) ListenAndServe(ctx context.Context) error {
	listenConfig := net.ListenConfig{
		KeepAliveConfig: net.KeepAliveConfig{
			Enable:   true,
			Idle:     10 * time.Second,
			Interval: 3 * time.Second,
			Count:    3,
		},
	}
	listener, err := listenConfig.Listen(ctx, "tcp", server.config.Address)
	if err != nil {
		return fmt.Errorf("listen on %s: %w", server.config.Address, err)
	}
	if server.config.TLSConfig != nil {
		listener = tls.NewListener(listener, server.config.TLSConfig.Clone())
	}
	return server.Serve(ctx, listener)
}

func (server *Server) Serve(ctx context.Context, listener net.Listener) error {
	stopContextClose := context.AfterFunc(ctx, func() {
		_ = listener.Close()
	})
	server.serving.Store(true)
	defer func() {
		server.serving.Store(false)
		if stopContextClose() {
			_ = listener.Close()
		}
		// No new endpoints can enter the map once the accept loop has exited.
		server.closeAllEndpoints()
		server.waitGroup.Wait()
	}()

	server.logger.Printf("relay listening on %s", listener.Addr())
	acceptRetryDelay := 5 * time.Millisecond
	for {
		connection, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			if errors.Is(err, net.ErrClosed) {
				return fmt.Errorf("accept relay connection: %w", err)
			}
			server.logger.Printf("transient relay accept error (retrying in %s): %v", acceptRetryDelay, err)
			timer := time.NewTimer(acceptRetryDelay)
			select {
			case <-ctx.Done():
				timer.Stop()
				return nil
			case <-timer.C:
			}
			acceptRetryDelay *= 2
			if acceptRetryDelay > time.Second {
				acceptRetryDelay = time.Second
			}
			continue
		}
		acceptRetryDelay = 5 * time.Millisecond
		if ctx.Err() != nil {
			_ = connection.Close()
			return nil
		}
		addressKey, admitted := server.admission.acquire(connection.RemoteAddr())
		if !admitted {
			server.logger.Print("connection rejected by admission limits")
			_ = connection.Close()
			continue
		}

		currentEndpoint := &endpoint{
			id:         server.nextID.Add(1),
			connection: connection,
			addressKey: addressKey,
		}
		server.endpoints.Store(currentEndpoint.id, currentEndpoint)
		server.waitGroup.Add(1)
		go server.serveEndpoint(currentEndpoint)
	}
}

func (server *Server) Ready() bool {
	return server.serving.Load()
}

func (server *Server) Statistics() Statistics {
	server.admission.mutex.Lock()
	defer server.admission.mutex.Unlock()
	return Statistics{
		ActiveConnections:   server.admission.activeConnections,
		AcceptedConnections: server.nextID.Load(),
	}
}

func (server *Server) serveEndpoint(currentEndpoint *endpoint) {
	defer server.waitGroup.Done()
	defer server.admission.release(currentEndpoint.addressKey)
	defer server.cleanupEndpoint(currentEndpoint)

	if tlsConnection, ok := currentEndpoint.connection.(*tls.Conn); ok {
		handshakeTimeout := tlsHandshakeTimeout
		if server.config.IdleTimeout > 0 && server.config.IdleTimeout < handshakeTimeout {
			handshakeTimeout = server.config.IdleTimeout
		}
		if err := tlsConnection.SetDeadline(time.Now().Add(handshakeTimeout)); err != nil {
			return
		}
		if err := tlsConnection.Handshake(); err != nil {
			if !errors.Is(err, io.EOF) && !isExpectedNetworkClose(err) {
				server.logger.Printf("endpoint %d TLS handshake failed: %v", currentEndpoint.id, err)
			}
			return
		}
		if err := tlsConnection.SetWriteDeadline(time.Time{}); err != nil {
			return
		}
	}

	for {
		if err := currentEndpoint.connection.SetReadDeadline(currentEndpoint.readDeadline(server.config)); err != nil {
			server.logger.Printf("endpoint %d read deadline failed: %v", currentEndpoint.id, err)
			return
		}

		maximumPayload := server.config.MaximumPayload
		if currentEndpoint.maximumPayload != 0 {
			maximumPayload = currentEndpoint.maximumPayload
		}
		message, err := protocol.Read(currentEndpoint.connection, maximumPayload)
		if err != nil {
			if isNetworkTimeout(err) {
				code := "IDLE_TIMEOUT"
				responseMessage := "endpoint was idle for too long"
				if currentEndpoint.pairExpired(server.config) {
					code = "PAIR_TIMEOUT"
					responseMessage = "server was not paired before the deadline"
				}
				server.sendError(currentEndpoint, 0, code, responseMessage)
				return
			}
			if !errors.Is(err, io.EOF) && !isExpectedNetworkClose(err) {
				server.logger.Printf("endpoint %d protocol read failed: %v", currentEndpoint.id, err)
				server.sendError(currentEndpoint, 0, "PROTOCOL_ERROR", "invalid or incomplete protocol message")
			}
			return
		}

		if err := server.handleMessage(currentEndpoint, message); err != nil {
			if !errors.Is(err, errCloseRequested) {
				server.logger.Printf("endpoint %d message handling failed: %v", currentEndpoint.id, err)
			}
			return
		}
	}
}

func (server *Server) handleMessage(currentEndpoint *endpoint, message protocol.Message) error {
	if message.Type == protocol.TypeHello {
		return server.handleHello(currentEndpoint, message)
	}
	if !currentEndpoint.helloComplete {
		server.sendError(currentEndpoint, message.RequestID, "HELLO_REQUIRED", "HELLO must be the first message")
		return errCloseRequested
	}
	switch message.Type {
	case protocol.TypeRegister:
		return server.handleRegister(currentEndpoint, message)
	case protocol.TypeConnect:
		return server.handleConnect(currentEndpoint, message)
	case protocol.TypePing:
		if !currentEndpoint.known {
			server.sendError(currentEndpoint, message.RequestID, "NOT_REGISTERED", "endpoint must register or connect first")
			return errCloseRequested
		}
		if err := currentEndpoint.send(server.config, protocol.Message{
			Type:      protocol.TypePong,
			RequestID: message.RequestID,
			SessionID: message.SessionID,
		}); err != nil {
			return err
		}
		return server.renewDataLease(currentEndpoint, message)
	case protocol.TypeTunnelData:
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeTransportRestart:
		return server.handleTransportRestart(currentEndpoint, message)
	case protocol.TypeInvitation:
		if !currentEndpoint.serverRole {
			server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "only the server endpoint can send an invitation")
			return nil
		}
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeControlRequest, protocol.TypeControlRelease:
		if currentEndpoint.serverRole {
			server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "only a client endpoint can send this control message")
			return nil
		}
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeControlGranted, protocol.TypeControlDenied, protocol.TypeControlRevoked:
		if !currentEndpoint.serverRole {
			server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "only the server endpoint can send a control decision")
			return nil
		}
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeCommandOffer, protocol.TypeCommandCancel, protocol.TypeDiagnosticRequest,
		protocol.TypeTerminalOpen, protocol.TypeTerminalInput, protocol.TypeTerminalClose,
		protocol.TypeFileListRequest, protocol.TypeFilePullRequest, protocol.TypeViewerReady:
		if currentEndpoint.serverRole {
			server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "only a client endpoint can submit this task message")
			return nil
		}
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeCommandAccept, protocol.TypeCommandReject, protocol.TypeCommandOutput,
		protocol.TypeCommandResult, protocol.TypeDiagnosticResult, protocol.TypeTerminalAccept,
		protocol.TypeTerminalReject, protocol.TypeTerminalOutput, protocol.TypeTerminalResult,
		protocol.TypeFileListResult, protocol.TypeStreaming:
		if !currentEndpoint.serverRole {
			server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "only the server endpoint can send this task response")
			return nil
		}
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeFileOffer, protocol.TypeFileAccept, protocol.TypeFileChunk,
		protocol.TypeFileAck, protocol.TypeFileFinish, protocol.TypeFileVerify,
		protocol.TypeFileCancel, protocol.TypeTaskError, protocol.TypeKeyCommit,
		protocol.TypeKeyReveal, protocol.TypeKeyConfirmation, protocol.TypeKeyReject,
		protocol.TypeTransportReady:
		return server.handleTunnelData(currentEndpoint, message)
	case protocol.TypeClose:
		if currentEndpoint.serverRole && message.SessionID != [16]byte{} {
			return server.closeParticipant(currentEndpoint, message)
		}
		if !currentEndpoint.serverRole && message.SessionID != [16]byte{} {
			if _, active := server.sessions.Peer(currentEndpoint.id, message.SessionID); !active {
				server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "close session is no longer active")
				return nil
			}
		}
		return errCloseRequested
	default:
		server.sendError(currentEndpoint, message.RequestID, "UNEXPECTED_MESSAGE", "message is not allowed from this endpoint")
		if !currentEndpoint.known {
			return errCloseRequested
		}
		return nil
	}
}

func (server *Server) handleHello(currentEndpoint *endpoint, message protocol.Message) error {
	if currentEndpoint.helloComplete {
		server.sendError(currentEndpoint, message.RequestID, "HELLO_ALREADY_COMPLETED", "HELLO cannot be repeated")
		return errCloseRequested
	}
	if message.SessionID != [16]byte{} || message.RequestID == 0 {
		server.sendError(currentEndpoint, message.RequestID, "INVALID_HELLO", "HELLO requires a request ID and an empty session ID")
		return errCloseRequested
	}
	request, err := decodeHelloRequest(message.Payload, server.config.MaximumPayload)
	if err != nil {
		server.sendError(currentEndpoint, message.RequestID, "INCOMPATIBLE_HELLO", err.Error())
		return errCloseRequested
	}
	negotiatedMaximumPayload := request.MaximumPayload
	if negotiatedMaximumPayload > server.config.MaximumPayload {
		negotiatedMaximumPayload = server.config.MaximumPayload
	}
	negotiatedCapabilities := request.Capabilities & relayCapabilities
	registerChallenge := ""
	if request.Role == "server" && negotiatedCapabilities&capabilityDeviceCodeRoute != 0 {
		challenge, err := generateRegisterChallenge()
		if err != nil {
			return fmt.Errorf("generate registration challenge: %w", err)
		}
		registerChallenge = challenge
	}
	var serverTimeUnix int64
	if negotiatedCapabilities&capabilityServerTime != 0 {
		serverTimeUnix = time.Now().Unix()
	}
	responsePayload, err := json.Marshal(helloResponse{
		ProtocolVersion:   applicationProtocolVersion,
		BuildVersion:      relayBuildVersion,
		Capabilities:      negotiatedCapabilities,
		Nonce:             request.Nonce,
		MaximumPayload:    negotiatedMaximumPayload,
		RegisterChallenge: registerChallenge,
		ServerTimeUnix:    serverTimeUnix,
	})
	if err != nil {
		return fmt.Errorf("encode HELLO response: %w", err)
	}
	if err := currentEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypeHelloOK,
		RequestID: message.RequestID,
		Payload:   responsePayload,
	}); err != nil {
		return err
	}
	currentEndpoint.helloComplete = true
	currentEndpoint.helloRole = request.Role
	currentEndpoint.registerChallenge = registerChallenge
	currentEndpoint.capabilities = negotiatedCapabilities
	currentEndpoint.maximumPayload = negotiatedMaximumPayload
	return nil
}

func generateRegisterChallenge() (string, error) {
	var raw [32]byte
	if _, err := rand.Read(raw[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(raw[:]), nil
}

func (server *Server) handleRegister(currentEndpoint *endpoint, message protocol.Message) error {
	if currentEndpoint.helloRole != "server" {
		server.sendError(currentEndpoint, message.RequestID, "ROLE_MISMATCH", "only a server HELLO role can register")
		return errCloseRequested
	}
	if currentEndpoint.capabilities&capabilityBackendFiles == 0 &&
		currentEndpoint.capabilities&server.requiredTransportCapability() == 0 {
		server.sendError(
			currentEndpoint,
			message.RequestID,
			"INCOMPATIBLE_CAPABILITY",
			"server endpoint does not support the configured data transport",
		)
		return errCloseRequested
	}
	if currentEndpoint.known && !currentEndpoint.serverRole {
		server.sendError(currentEndpoint, message.RequestID, "ALREADY_REGISTERED", "endpoint already completed registration")
		return nil
	}
	if message.RequestID <= currentEndpoint.lastRegisterRequestID {
		server.sendError(currentEndpoint, message.RequestID, "INVALID_REGISTER_REQUEST",
			"REGISTER requires a new, increasing request ID")
		return nil
	}
	if currentEndpoint.known && !currentEndpoint.allowRegisterRotation(time.Now()) {
		server.sendError(currentEndpoint, message.RequestID, "RATE_LIMITED", "too many token rotations; retry later")
		return nil
	}
	authenticationKey := currentEndpoint.addressKey + "|register"
	if allowed, _ := server.admission.authenticationAllowed(authenticationKey); !allowed {
		server.sendError(currentEndpoint, message.RequestID, "RATE_LIMITED", "too many authentication failures; retry later")
		return errCloseRequested
	}

	credential, err := decodeRegisterCredential(
		message.Payload,
		server.config,
		time.Now(),
		currentEndpoint.registerChallenge,
		message.RequestID,
	)
	if err != nil {
		server.admission.recordAuthenticationFailure(authenticationKey)
		server.sendError(currentEndpoint, message.RequestID, "INVALID_TOKEN", err.Error())
		return nil
	}
	if currentEndpoint.known && (currentEndpoint.usesDeviceCode != credential.hasDevicePublicKey ||
		(credential.hasDevicePublicKey && currentEndpoint.devicePublicKey != credential.devicePublicKey)) {
		server.admission.recordAuthenticationFailure(authenticationKey)
		server.sendError(currentEndpoint, message.RequestID, "DEVICE_OWNERSHIP_MISMATCH",
			"connection cannot change registered device identity")
		return nil
	}
	if credential.hasDevicePublicKey {
		// Invalidate the one-time verifier challenge immediately after signature verification.
		currentEndpoint.registerChallenge = ""
		owned, persistErr, err := server.deviceOwners.bindOrVerifyWithWarning(
			credential.value,
			credential.devicePublicKey,
			time.Now(),
		)
		if err != nil {
			return fmt.Errorf("persist device ownership: %w", err)
		}
		if persistErr != nil {
			server.logger.Printf("endpoint %d device ownership metadata save warning: %v", currentEndpoint.id, persistErr)
		}
		if !owned {
			server.admission.recordAuthenticationFailure(authenticationKey)
			server.sendError(currentEndpoint, message.RequestID, "DEVICE_OWNERSHIP_MISMATCH",
				"device code is bound to a different device identity")
			return nil
		}
	}
	var replacedID uint64
	var replacedPeers []session.Peer
	var revokedRoutes [][16]byte
	if currentEndpoint.known {
		err = server.sessions.RotateToken(
			currentEndpoint.id,
			credential.value,
			credential.expiresAt,
			credential.maximumUses,
		)
	} else if credential.hasDevicePublicKey {
		ownerKey := hex.EncodeToString(credential.devicePublicKey[:])
		// Hold dataMutex across session takeover and dataRoutes detachment so a
		// concurrent offerDataRoute cannot publish an orphaned UDP route after revocation.
		server.dataMutex.Lock()
		replacedID, replacedPeers, err = server.sessions.RegisterOrReplaceOwnerToken(
			ownerKey,
			credential.value,
			currentEndpoint.id,
			credential.expiresAt,
			credential.maximumUses,
		)
		if err == nil && replacedID != 0 {
			revokedRoutes = server.detachDataRoutesLocked(replacedPeers)
		}
		server.dataMutex.Unlock()
	} else {
		err = server.sessions.RegisterToken(
			credential.value,
			currentEndpoint.id,
			credential.expiresAt,
			credential.maximumUses,
		)
	}
	if err != nil {
		if errors.Is(err, session.ErrDuplicateKey) {
			server.admission.recordAuthenticationFailure(authenticationKey)
			server.sendError(currentEndpoint, message.RequestID, "DUPLICATE_TOKEN", "pairing token is already registered")
			return nil
		}
		return fmt.Errorf("register endpoint: %w", err)
	}
	if replacedID != 0 {
		server.logger.Printf("endpoint %d superseded stale registration of endpoint %d", currentEndpoint.id, replacedID)
		server.revokeDataRouteIDs(revokedRoutes)
		server.notifyAndClosePeersAsync(replacedPeers, true)
		if oldValue, exists := server.endpoints.Load(replacedID); exists {
			oldValue.(*endpoint).close()
		}
	}
	server.admission.recordAuthenticationSuccess(authenticationKey)

	currentEndpoint.known = true
	currentEndpoint.serverRole = true
	currentEndpoint.usesDeviceCode = credential.hasDevicePublicKey
	currentEndpoint.devicePublicKey = credential.devicePublicKey
	currentEndpoint.registeredAt = time.Now()
	currentEndpoint.lastRegisterRequestID = message.RequestID
	var registerOkPayload []byte
	if credential.hasDevicePublicKey {
		nextChallenge, err := generateRegisterChallenge()
		if err != nil {
			return fmt.Errorf("generate next registration challenge: %w", err)
		}
		encoded, err := json.Marshal(registerOkResponse{NextChallenge: nextChallenge})
		if err != nil {
			return fmt.Errorf("encode REGISTER_OK challenge: %w", err)
		}
		currentEndpoint.registerChallenge = nextChallenge
		registerOkPayload = encoded
	}
	return currentEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypeRegisterOK,
		RequestID: message.RequestID,
		Payload:   registerOkPayload,
	})
}

func (server *Server) handleConnect(currentEndpoint *endpoint, message protocol.Message) error {
	currentEndpoint.routeMutex.Lock()
	defer currentEndpoint.routeMutex.Unlock()
	if currentEndpoint.helloRole != "client" {
		server.sendPairFailed(currentEndpoint, message.RequestID, "ROLE_MISMATCH", "only a client HELLO role can connect")
		return errCloseRequested
	}
	filesOnly := requestsFilesOnly(currentEndpoint.capabilities)
	if !filesOnly && currentEndpoint.capabilities&server.requiredTransportCapability() == 0 {
		server.sendPairFailed(
			currentEndpoint,
			message.RequestID,
			"INCOMPATIBLE_CAPABILITY",
			"client endpoint does not support the configured data transport",
		)
		return errCloseRequested
	}
	if currentEndpoint.known {
		server.sendError(currentEndpoint, message.RequestID, "ALREADY_REGISTERED", "endpoint already completed registration")
		return nil
	}
	authenticationKey := currentEndpoint.addressKey + "|connect"
	if allowed, _ := server.admission.authenticationAllowed(authenticationKey); !allowed {
		server.sendPairFailed(currentEndpoint, message.RequestID, "RATE_LIMITED", "too many authentication failures; retry later")
		return errCloseRequested
	}

	credential, err := decodeConnectCredential(message.Payload, server.config)
	if err != nil {
		server.admission.recordAuthenticationFailure(authenticationKey)
		server.sendPairFailed(currentEndpoint, message.RequestID, "INVALID_TOKEN", err.Error())
		return nil
	}

	if !server.admission.acquireSession(currentEndpoint.addressKey) {
		server.sendPairFailed(currentEndpoint, message.RequestID, "CAPACITY_LIMIT", "source IP session capacity is currently full")
		return nil
	}
	admitted := false
	defer func() {
		if !admitted {
			server.admission.releaseSession(currentEndpoint.addressKey)
		}
	}()
	var serverEndpoint *endpoint
	var useKCP bool
	var rdpBackend byte
	errIncompatible := errors.New("paired endpoints do not share a data transport")
	errBackend := errors.New("endpoints do not share an allowed desktop backend")
	errFiles := errors.New("the requested host does not support remote file sessions")
	sessionID, _, err := server.sessions.PairWithValidator(credential.value, currentEndpoint.id, func(serverID uint64) error {
		serverValue, exists := server.endpoints.Load(serverID)
		if !exists {
			return session.ErrNotFound
		}
		serverEndpoint = serverValue.(*endpoint)
		if filesOnly {
			if serverEndpoint.capabilities&capabilityBackendFiles == 0 {
				return errFiles
			}
			rdpBackend = rdpBackendFiles
			currentEndpoint.sessionBackend.Store(uint32(rdpBackend))
			return nil
		}
		if requestsFilesOnly(serverEndpoint.capabilities) {
			return errBackend
		}
		common := currentEndpoint.capabilities & serverEndpoint.capabilities & server.requiredTransportCapability()
		if common == 0 {
			return errIncompatible
		}
		useKCP = common&capabilityKCPData != 0
		commonBackends := currentEndpoint.capabilities & serverEndpoint.capabilities
		if commonBackends&capabilityBackendAgreement != 0 {
			switch {
			case commonBackends&capabilityBackendLoopback != 0:
				rdpBackend = rdpBackendLoopback
			case commonBackends&capabilityBackendDirect != 0:
				rdpBackend = rdpBackendDirect
			default:
				return errBackend
			}
		}
		// Publish the selected mode before the manager exposes the session to the Host.
		currentEndpoint.sessionBackend.Store(uint32(rdpBackend))
		return nil
	})
	if err != nil {
		if errors.Is(err, errBackend) || errors.Is(err, errFiles) {
			server.sendPairFailed(currentEndpoint, message.RequestID, "INCOMPATIBLE_BACKEND", err.Error())
			return nil
		}
		if errors.Is(err, errIncompatible) {
			server.sendPairFailed(currentEndpoint, message.RequestID, "INCOMPATIBLE_CAPABILITY", err.Error())
			return nil
		}
		if errors.Is(err, session.ErrNotFound) {
			server.admission.recordAuthenticationFailure(authenticationKey)
			server.sendPairFailed(currentEndpoint, message.RequestID, "SERVER_UNAVAILABLE", "requested server is not available")
			return nil
		}
		if errors.Is(err, session.ErrSessionLimit) {
			server.sendPairFailed(currentEndpoint, message.RequestID, "CAPACITY_LIMIT", "relay session capacity is currently full")
			return nil
		}
		return fmt.Errorf("pair endpoint: %w", err)
	}
	admitted = true

	currentEndpoint.known = true
	currentEndpoint.sessionAdmitted = true
	currentEndpoint.paired.Store(true)
	serverEndpoint.paired.Store(true)
	if err := serverEndpoint.connection.SetReadDeadline(time.Now().Add(server.config.IdleTimeout)); err != nil {
		return fmt.Errorf("extend paired server deadline: %w", err)
	}

	pairMessage := pairResponse(message.RequestID, sessionID, rdpBackend)
	if useKCP {
		if err := server.offerDataRoute(serverEndpoint, currentEndpoint, sessionID); err != nil {
			if errors.Is(err, errCloseRequested) {
				return errCloseRequested
			}
			return fmt.Errorf("offer data route: %w", err)
		}
	}
	if err := serverEndpoint.send(server.config, pairMessage); err != nil {
		return fmt.Errorf("notify server endpoint: %w", err)
	}
	if err := currentEndpoint.send(server.config, pairMessage); err != nil {
		return fmt.Errorf("notify client endpoint: %w", err)
	}
	server.logger.Printf("paired endpoints %d and %d", serverEndpoint.id, currentEndpoint.id)
	return nil
}

func (server *Server) requiredTransportCapability() uint64 {
	if server.config.DataRegistry != nil {
		return capabilityKCPData | capabilityTLSTCPFallback
	}
	return capabilityTLSTCPFallback
}

func isFileSessionMessage(messageType protocol.MessageType) bool {
	switch messageType {
	case protocol.TypeFileOffer, protocol.TypeFileAccept, protocol.TypeFileChunk,
		protocol.TypeFileAck, protocol.TypeFileFinish, protocol.TypeFileVerify,
		protocol.TypeFileCancel, protocol.TypeFileListRequest, protocol.TypeFileListResult,
		protocol.TypeFilePullRequest, protocol.TypeTaskError, protocol.TypeKeyCommit,
		protocol.TypeKeyReveal, protocol.TypeKeyConfirmation, protocol.TypeKeyReject,
		protocol.TypeStreaming:
		return true
	default:
		return false
	}
}

func (server *Server) handleTunnelData(currentEndpoint *endpoint, message protocol.Message) error {
	peerID, exists := server.sessions.Peer(currentEndpoint.id, message.SessionID)
	if !exists {
		if currentEndpoint.paired.Load() {
			server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "message does not belong to an active session")
		} else {
			server.sendError(currentEndpoint, message.RequestID, "NOT_PAIRED", "endpoint has no active session")
		}
		if !currentEndpoint.known {
			return errCloseRequested
		}
		return nil
	}

	peerValue, exists := server.endpoints.Load(peerID)
	if !exists {
		return errors.New("paired endpoint is unavailable")
	}
	peerEndpoint := peerValue.(*endpoint)
	clientEndpoint := currentEndpoint
	if currentEndpoint.serverRole {
		clientEndpoint = peerEndpoint
	}
	if _, active := server.sessions.Peer(currentEndpoint.id, message.SessionID); !active {
		server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "session was replaced or closed")
		return nil
	}
	if clientEndpoint.sessionBackend.Load() == uint32(rdpBackendFiles) && !isFileSessionMessage(message.Type) {
		server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "message is unavailable in a remote file session")
		return nil
	}
	if err := server.enqueueForward(peerEndpoint, currentEndpoint, clientEndpoint, message); err != nil {
		if currentEndpoint.serverRole {
			if !errors.Is(err, errCloseRequested) {
				server.logger.Printf("closing tunnel to endpoint %d: %v", peerEndpoint.id, err)
			}
			peerEndpoint.close()
			return nil
		}
		return fmt.Errorf("forward tunnel data: %w", err)
	}
	return nil
}

func (server *Server) handleTransportRestart(currentEndpoint *endpoint, message protocol.Message) error {
	// v1, TLS/TCP, bounded reason (binding/timeout/socket/stalled), reserved.
	if message.RequestID == 0 || len(message.Payload) != 4 || message.Payload[0] != 1 ||
		message.Payload[1] != 1 || message.Payload[2] < 1 || message.Payload[2] > 4 || message.Payload[3] != 0 {
		server.sendError(currentEndpoint, message.RequestID, "INVALID_RESTART", "invalid transport restart request")
		return nil
	}
	peerID, exists := server.sessions.Peer(currentEndpoint.id, message.SessionID)
	if !exists {
		server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "restart session is not active")
		return nil
	}
	peerValue, exists := server.endpoints.Load(peerID)
	if !exists {
		return errors.New("restart peer is unavailable")
	}
	peerEndpoint := peerValue.(*endpoint)
	clientEndpoint := currentEndpoint
	if currentEndpoint.serverRole {
		clientEndpoint = peerEndpoint
	}
	clientEndpoint.routeMutex.Lock()
	defer clientEndpoint.routeMutex.Unlock()
	if _, active := server.sessions.Peer(currentEndpoint.id, message.SessionID); !active {
		server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "restart session was already replaced")
		return nil
	}
	if clientEndpoint.sessionBackend.Load() == uint32(rdpBackendFiles) {
		server.sendError(currentEndpoint, message.RequestID, "NOT_AUTHORIZED", "a remote file session has no desktop transport to restart")
		return nil
	}
	needed := capabilityTLSTCPFallback | capabilityTransportRestart
	if currentEndpoint.capabilities&peerEndpoint.capabilities&needed != needed {
		server.sendError(currentEndpoint, message.RequestID, "INCOMPATIBLE_CAPABILITY", "both endpoints must permit TLS restart")
		return nil
	}
	server.dataMutex.Lock()
	_, hasKCPRoute := server.dataRoutes[message.SessionID]
	if !hasKCPRoute {
		server.dataMutex.Unlock()
		server.sendError(currentEndpoint, message.RequestID, "RESTART_LIMIT", "only an existing KCP session can fall back once")
		return nil
	}
	newSessionID, err := server.sessions.ReplaceSession(currentEndpoint.id, message.SessionID)
	var revokedRoutes [][16]byte
	if err == nil {
		revokedRoutes = server.detachDataRoutesLocked([]session.Peer{{SessionID: message.SessionID}})
	}
	server.dataMutex.Unlock()
	if err != nil {
		return fmt.Errorf("replace transport session: %w", err)
	}
	server.revokeDataRouteIDs(revokedRoutes)
	resetPayload := append(append([]byte{}, message.Payload...), newSessionID[:]...)
	reset := protocol.Message{
		Type: protocol.TypeSessionReset, RequestID: message.RequestID,
		SessionID: message.SessionID, Payload: resetPayload,
	}
	// Serialize against all data for this Viewer. Neither peer may receive new
	// session data until both reset notices have preceded the new PAIR_OK.
	for _, receiver := range []*endpoint{currentEndpoint, peerEndpoint} {
		if err := receiver.send(server.config, reset); err != nil {
			clientEndpoint.close()
			if currentEndpoint.serverRole {
				return nil
			}
			return err
		}
	}
	pair := pairResponse(message.RequestID, newSessionID, byte(clientEndpoint.sessionBackend.Load()))
	for _, receiver := range []*endpoint{currentEndpoint, peerEndpoint} {
		if err := receiver.send(server.config, pair); err != nil {
			clientEndpoint.close()
			if currentEndpoint.serverRole {
				return nil
			}
			return err
		}
	}
	server.logger.Printf("restarted data transport for endpoint %d", clientEndpoint.id)
	return nil
}

func (server *Server) renewDataLease(clientEndpoint *endpoint, heartbeat protocol.Message) error {
	if clientEndpoint.serverRole || server.config.DataRegistry == nil {
		return nil
	}
	clientEndpoint.routeMutex.Lock()
	defer clientEndpoint.routeMutex.Unlock()
	peerID, active := server.sessions.Peer(clientEndpoint.id, heartbeat.SessionID)
	if !active {
		return nil
	}
	peerValue, exists := server.endpoints.Load(peerID)
	if !exists {
		return nil
	}
	peerEndpoint := peerValue.(*endpoint)
	if clientEndpoint.capabilities&peerEndpoint.capabilities&capabilityDataLease == 0 {
		return nil
	}
	server.dataMutex.Lock()
	routeID, exists := server.dataRoutes[heartbeat.SessionID]
	server.dataMutex.Unlock()
	if !exists {
		return nil
	}
	generation, expiresAt, renewed := server.config.DataRegistry.Renew(routeID, server.config.DataRouteTTL)
	if !renewed {
		return nil
	}
	payload := make([]byte, 32)
	copy(payload, routeID[:])
	binary.BigEndian.PutUint64(payload[16:24], generation)
	binary.BigEndian.PutUint64(payload[24:32], uint64(expiresAt))
	lease := protocol.Message{
		Type: protocol.TypeDataLease, RequestID: heartbeat.RequestID, SessionID: heartbeat.SessionID, Payload: payload,
	}
	if err := peerEndpoint.send(server.config, lease); err != nil {
		clientEndpoint.close()
		return err
	}
	return clientEndpoint.send(server.config, lease)
}

func (server *Server) closeParticipant(currentEndpoint *endpoint, message protocol.Message) error {
	// Flush recently enqueued frames (such as TypeKeyReject) before removing the session route.
	waitTimeout := closePendingWaitTimeout
	if server.config.WriteTimeout > 0 && server.config.WriteTimeout < waitTimeout {
		waitTimeout = server.config.WriteTimeout
	}
	currentEndpoint.waitForPending(waitTimeout)
	peerID, exists := server.sessions.Peer(currentEndpoint.id, message.SessionID)
	if !exists {
		server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "session is not active")
		return nil
	}
	peerValue, exists := server.endpoints.Load(peerID)
	if !exists {
		return nil
	}
	peerEndpoint := peerValue.(*endpoint)
	peerEndpoint.routeMutex.Lock()
	if _, active := server.sessions.Peer(currentEndpoint.id, message.SessionID); !active {
		peerEndpoint.routeMutex.Unlock()
		server.sendError(currentEndpoint, message.RequestID, "SESSION_MISMATCH", "session was already replaced")
		return nil
	}
	// Revoke routing before acknowledging the close; the Server's other sessions remain registered.
	server.dataMutex.Lock()
	server.sessions.Remove(peerID)
	revokedRoutes := server.detachDataRoutesLocked([]session.Peer{{SessionID: message.SessionID}})
	server.dataMutex.Unlock()
	peerEndpoint.routeMutex.Unlock()

	server.revokeDataRouteIDs(revokedRoutes)
	server.notifyAndClosePeerAsync(peerEndpoint, message, true)
	return currentEndpoint.send(server.config, message)
}

func (server *Server) sendError(currentEndpoint *endpoint, requestID uint64, code string, message string) {
	payload, err := json.Marshal(ErrorResponse{Code: code, Message: message})
	if err != nil {
		return
	}
	_ = currentEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypeError,
		RequestID: requestID,
		Payload:   payload,
	})
}

func (server *Server) sendPairFailed(currentEndpoint *endpoint, requestID uint64, code string, message string) {
	payload, err := json.Marshal(ErrorResponse{Code: code, Message: message})
	if err != nil {
		return
	}
	_ = currentEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypePairFailed,
		RequestID: requestID,
		Payload:   payload,
	})
}

func (server *Server) cleanupEndpoint(currentEndpoint *endpoint) {
	waitTimeout := server.config.WriteTimeout
	if waitTimeout > closeNotifyTimeout {
		waitTimeout = closeNotifyTimeout
	}
	currentEndpoint.waitForPending(waitTimeout)
	if !currentEndpoint.serverRole {
		currentEndpoint.routeMutex.Lock()
		defer currentEndpoint.routeMutex.Unlock()
	}
	if currentEndpoint.sessionAdmitted {
		server.admission.releaseSession(currentEndpoint.addressKey)
		currentEndpoint.sessionAdmitted = false
	}
	server.dataMutex.Lock()
	peers := server.sessions.Remove(currentEndpoint.id)
	revokedRoutes := server.detachDataRoutesLocked(peers)
	server.dataMutex.Unlock()
	server.endpoints.Delete(currentEndpoint.id)
	currentEndpoint.close()

	server.revokeDataRouteIDs(revokedRoutes)
	server.notifyAndClosePeersAsync(peers, currentEndpoint.serverRole)
}

func (server *Server) notifyAndClosePeersAsync(peers []session.Peer, closePeers bool) {
	for _, peer := range peers {
		peerValue, exists := server.endpoints.Load(peer.EndpointID)
		if !exists {
			continue
		}
		peerEndpoint := peerValue.(*endpoint)
		server.notifyAndClosePeerAsync(peerEndpoint, protocol.Message{
			Type:      protocol.TypeClose,
			SessionID: peer.SessionID,
		}, closePeers)
	}
}

func (server *Server) notifyAndClosePeerAsync(peerEndpoint *endpoint, message protocol.Message, closePeer bool) {
	server.waitGroup.Add(1)
	go func() {
		defer server.waitGroup.Done()
		timeout := closeNotifyTimeout
		if server.config.WriteTimeout > 0 && server.config.WriteTimeout < timeout {
			timeout = server.config.WriteTimeout
		}
		_ = peerEndpoint.sendWithTimeout(server.config, timeout, message)
		if closePeer {
			peerEndpoint.close()
		}
	}()
}

func (server *Server) offerDataRoute(
	serverEndpoint *endpoint,
	clientEndpoint *endpoint,
	sessionID [16]byte,
) error {
	serverCredential, clientCredential, err := server.config.DataRegistry.Create(server.config.DataRouteTTL)
	if err != nil {
		return err
	}
	if server.beforeOfferPublish != nil {
		server.beforeOfferPublish()
	}
	// Verify session ownership and publish the UDP route under the same dataMutex
	// boundary used by session revocation so takeover/cleanup cannot miss this route.
	server.dataMutex.Lock()
	peerID, active := server.sessions.Peer(clientEndpoint.id, sessionID)
	if active && peerID == serverEndpoint.id {
		server.dataRoutes[sessionID] = serverCredential.RouteID
	} else {
		active = false
	}
	server.dataMutex.Unlock()
	if !active {
		server.config.DataRegistry.Revoke(serverCredential.RouteID)
		return errCloseRequested
	}

	expiresAt := time.Now().Add(server.config.DataRouteTTL).Unix()
	keyRotation := serverEndpoint.capabilities&clientEndpoint.capabilities&capabilityKeyRotation != 0
	serverOffer, err := server.encodeDataOffer(serverCredential, expiresAt, keyRotation)
	if err != nil {
		server.revokeDataRoute(sessionID)
		return err
	}
	clientOffer, err := server.encodeDataOffer(clientCredential, expiresAt, keyRotation)
	if err != nil {
		server.revokeDataRoute(sessionID)
		return err
	}
	if err := serverEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypeDataOffer,
		SessionID: sessionID,
		Payload:   serverOffer,
	}); err != nil {
		server.revokeDataRoute(sessionID)
		return err
	}
	if err := clientEndpoint.send(server.config, protocol.Message{
		Type:      protocol.TypeDataOffer,
		SessionID: sessionID,
		Payload:   clientOffer,
	}); err != nil {
		server.revokeDataRoute(sessionID)
		return err
	}
	return nil
}

func (server *Server) encodeDataOffer(credential dataplane.BindingCredential, expiresAt int64, keyRotation bool) ([]byte, error) {
	return dataplane.EncodeOffer(dataplane.Offer{
		Address:         server.config.DataAddress,
		RouteID:         credential.RouteID,
		Generation:      credential.Generation,
		ConversationID:  credential.ConversationID,
		Role:            credential.Role,
		BindingKey:      credential.BindingKey,
		ExpiresAtUnix:   expiresAt,
		MaximumDatagram: dataplane.MaximumDatagramSize,
		KeyRotation:     keyRotation,
	})
}

func (server *Server) detachDataRoutesLocked(peers []session.Peer) [][16]byte {
	if server.config.DataRegistry == nil || len(peers) == 0 {
		return nil
	}
	var routeIDs [][16]byte
	for _, peer := range peers {
		routeID, exists := server.dataRoutes[peer.SessionID]
		if !exists {
			continue
		}
		delete(server.dataRoutes, peer.SessionID)
		routeIDs = append(routeIDs, routeID)
	}
	return routeIDs
}

func (server *Server) revokeDataRouteIDs(routeIDs [][16]byte) {
	if server.config.DataRegistry == nil {
		return
	}
	for _, routeID := range routeIDs {
		server.config.DataRegistry.Revoke(routeID)
	}
}

func (server *Server) revokeDataRoute(sessionID [16]byte) {
	if server.config.DataRegistry == nil {
		return
	}
	server.dataMutex.Lock()
	routeID, exists := server.dataRoutes[sessionID]
	if exists {
		delete(server.dataRoutes, sessionID)
	}
	server.dataMutex.Unlock()
	if exists {
		server.config.DataRegistry.Revoke(routeID)
	}
}

func (server *Server) closeAllEndpoints() {
	server.endpoints.Range(func(_, value any) bool {
		value.(*endpoint).close()
		return true
	})
}

func (currentEndpoint *endpoint) ensureWriterLock() chan struct{} {
	currentEndpoint.writerLockOnce.Do(func() {
		currentEndpoint.writerLock = make(chan struct{}, 1)
	})
	return currentEndpoint.writerLock
}

func (currentEndpoint *endpoint) lockWriterBefore(deadline time.Time) bool {
	lock := currentEndpoint.ensureWriterLock()
	select {
	case lock <- struct{}{}:
		return true
	default:
	}
	remaining := time.Until(deadline)
	if remaining <= 0 {
		return false
	}
	timer := time.NewTimer(remaining)
	defer timer.Stop()
	select {
	case lock <- struct{}{}:
		return true
	case <-timer.C:
		return false
	}
}

func (currentEndpoint *endpoint) send(config Config, message protocol.Message) error {
	return currentEndpoint.sendWithTimeout(config, config.WriteTimeout, message)
}

func (currentEndpoint *endpoint) sendWithTimeout(config Config, timeout time.Duration, message protocol.Message) error {
	deadline := time.Now().Add(timeout)
	if !currentEndpoint.lockWriterBefore(deadline) {
		return context.DeadlineExceeded
	}
	defer func() { <-currentEndpoint.writerLock }()

	if !time.Now().Before(deadline) {
		return context.DeadlineExceeded
	}
	if err := currentEndpoint.connection.SetWriteDeadline(deadline); err != nil {
		return err
	}
	maximumPayload := config.MaximumPayload
	if currentEndpoint.maximumPayload != 0 {
		maximumPayload = currentEndpoint.maximumPayload
	}
	return protocol.Write(currentEndpoint.connection, message, maximumPayload)
}

func (currentEndpoint *endpoint) allowRegisterRotation(now time.Time) bool {
	if currentEndpoint.lastRegisterRefill.IsZero() {
		currentEndpoint.registerTokens = registerRotationBurst
		currentEndpoint.lastRegisterRefill = now
	} else {
		elapsed := now.Sub(currentEndpoint.lastRegisterRefill).Seconds()
		if elapsed > 0 {
			currentEndpoint.registerTokens += elapsed * (registerRotationsPerMinute / 60.0)
			if currentEndpoint.registerTokens > registerRotationBurst {
				currentEndpoint.registerTokens = registerRotationBurst
			}
			currentEndpoint.lastRegisterRefill = now
		}
	}
	if currentEndpoint.registerTokens < 1.0 {
		return false
	}
	currentEndpoint.registerTokens--
	return true
}

func (currentEndpoint *endpoint) close() {
	currentEndpoint.closeOnce.Do(func() {
		currentEndpoint.forwardMutex.Lock()
		currentEndpoint.forwardClosed = true
		if currentEndpoint.forwardQueue != nil {
			currentEndpoint.forwardQueue.close()
		}
		currentEndpoint.forwardMutex.Unlock()
		_ = currentEndpoint.connection.Close()
	})
}

func (currentEndpoint *endpoint) readDeadline(config Config) time.Time {
	deadline := time.Now().Add(config.IdleTimeout)
	if !currentEndpoint.known {
		authDeadline := time.Now().Add(preAuthTimeout)
		if authDeadline.Before(deadline) {
			return authDeadline
		}
		return deadline
	}
	if currentEndpoint.paired.Load() || currentEndpoint.registeredAt.IsZero() {
		return deadline
	}

	pairDeadline := currentEndpoint.registeredAt.Add(config.PairTimeout)
	if pairDeadline.Before(deadline) {
		return pairDeadline
	}
	return deadline
}

func (currentEndpoint *endpoint) pairExpired(config Config) bool {
	return currentEndpoint.known &&
		!currentEndpoint.paired.Load() &&
		!currentEndpoint.registeredAt.IsZero() &&
		!time.Now().Before(currentEndpoint.registeredAt.Add(config.PairTimeout))
}

func isExpectedNetworkClose(err error) bool {
	if errors.Is(err, net.ErrClosed) {
		return true
	}
	var networkError net.Error
	return errors.As(err, &networkError) && networkError.Timeout()
}

func isLoopbackListenAddress(address string) bool {
	host, _, err := net.SplitHostPort(address)
	if err != nil {
		return false
	}
	host = strings.Trim(host, "[]")
	if strings.EqualFold(host, "localhost") {
		return true
	}
	ipAddress := net.ParseIP(host)
	return ipAddress != nil && ipAddress.IsLoopback()
}

func isNetworkTimeout(err error) bool {
	var networkError net.Error
	return errors.As(err, &networkError) && networkError.Timeout()
}
