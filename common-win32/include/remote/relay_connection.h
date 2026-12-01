/*
 * File: relay_connection.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Expose an asynchronous connection to the Go Relay.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RELAY_CONNECTION_H_
#define REMOTE_RELAY_CONNECTION_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "remote/aead_codec.h"
#include "remote/data_offer.h"
#include "remote/rdp_backend.h"
#include "remote/connection_counters.h"
#include "remote/relay_protocol.h"
#include "remote/transport_policy.h"

namespace remote
{
enum class RDSRelayRole
{
	ServerRelayRole,
	ClientRelayRole
};

enum class RDSRelayEventType
{
	ConnectingRelayEventType,
	ConnectedRelayEventType,
	RegisteredRelayEventType,
	PairedRelayEventType,
	StatusRelayEventType,
	ErrorRelayEventType,
	ParticipantDisconnectedRelayEventType,
	SessionResetRelayEventType,
	DisconnectedRelayEventType
};

enum class RDSRelayConnectionStage
{
	IdleRelayConnectionStage = 0,
	TcpConnectingRelayConnectionStage,
	TlsAuthenticatingRelayConnectionStage,
	HelloNegotiatingRelayConnectionStage,
	RegisteringRelayConnectionStage,
	WaitingForPeerRelayConnectionStage,
	PairedRelayConnectionStage,
	ClosingRelayConnectionStage,
	ClosedRelayConnectionStage
};

struct RDSRelayEvent
{
	RDSRelayEvent();
	RDSRelayEvent(RDSRelayEventType eventType, const std::wstring &eventMessage);
	RDSRelayEvent(
		RDSRelayEventType eventType,
		const std::wstring &eventMessage,
		const RDSRelaySessionId &eventSessionId);

	RDSRelayEventType type;
	RDSRelayConnectionStage stage;
	std::wstring message;
	RDSRelaySessionId sessionId;
	std::uint64_t durationMilliseconds;
	int errorCode;
	bool stageCompleted;
	bool retryableConnectionLoss;
	RDSRdpBackend rdpBackend;
};

class IRDSRelayConnectionObserver
{
public:
	virtual ~IRDSRelayConnectionObserver();
	virtual void onRelayEvent(const RDSRelayEvent &event) = 0;
};

class IRDSRelayDataObserver
{
public:
	virtual ~IRDSRelayDataObserver();
	virtual void onRelayData(const std::vector<std::uint8_t> &data) = 0;
};

class IRDSRelayDataOfferObserver
{
public:
	virtual ~IRDSRelayDataOfferObserver();
	virtual void onRelayDataOffer(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer) = 0;
};

class IRDSRelayInvitationObserver
{
public:
	virtual ~IRDSRelayInvitationObserver();
	virtual void onRelayInvitation(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) = 0;
};

class IRDSRelayControlObserver
{
public:
	virtual ~IRDSRelayControlObserver();
	virtual void onRelayControlMessage(
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId) = 0;
};

class IRDSRelayTaskObserver
{
public:
	virtual ~IRDSRelayTaskObserver();
	virtual void onRelayTaskMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) = 0;
};

class RDSRelayConnection
{
public:
	explicit RDSRelayConnection(IRDSRelayConnectionObserver *observer);
	~RDSRelayConnection();

	int start(
		RDSRelayRole role,
		const std::wstring &host,
		std::uint16_t port,
		const std::wstring &token);
	int start(
		RDSRelayRole role,
		const std::wstring &host,
		std::uint16_t port,
		const std::wstring &token,
		RDSRdpBackendPolicy backendPolicy,
		bool monitorLiveness = false);
	void abortIo();
	void stop();
	bool isRunning() const;
	std::uint32_t maximumPayload() const;
	RDSConnectionCounters tcpCounters() const;
	void setDataObserver(
		const RDSRelaySessionId &sessionId,
		IRDSRelayDataObserver *observer);
	void clearDataObserver(
		const RDSRelaySessionId &sessionId,
		IRDSRelayDataObserver *observer);
	void setDataOfferObserver(IRDSRelayDataOfferObserver *observer);
	void setInvitationObserver(IRDSRelayInvitationObserver *observer);
	void setControlObserver(IRDSRelayControlObserver *observer);
	void setTaskObserver(IRDSRelayTaskObserver *observer);
	int rotatePairingToken(const std::wstring &token);
	int closeSession(const RDSRelaySessionId &sessionId);
	int requestTlsFallback(const RDSRelaySessionId &sessionId, RDSTransportFailureReason reason);
	int sendTunnelData(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &data);
	int sendInvitation(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation);
	int sendControlMessage(
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId);
	int sendTaskMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload);
	int setSessionTaskCipher(
		const RDSRelaySessionId &sessionId,
		const RDSAeadKeyMaterial &keyMaterial);
	void clearSessionTaskCipher(const RDSRelaySessionId &sessionId);

private:
	class RDSRelayConnectionData;

	RDSRelayConnection(const RDSRelayConnection &) = delete;
	RDSRelayConnection &operator=(const RDSRelayConnection &) = delete;

	std::unique_ptr<RDSRelayConnectionData> m_data;
};

bool IsRetryableRelayNetworkError(int errorCode);
}

#endif // REMOTE_RELAY_CONNECTION_H_

