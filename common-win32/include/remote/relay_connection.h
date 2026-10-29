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
	DisconnectedRelayEventType
};

struct RDSRelayEvent
{
	RDSRelayEvent();
	RDSRelayEvent(RDSRelayEventType eventType, const std::wstring &eventMessage);

	RDSRelayEventType type;
	std::wstring message;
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

class IRDSRelayInvitationObserver
{
public:
	virtual ~IRDSRelayInvitationObserver();
	virtual void onRelayInvitation(const std::vector<std::uint8_t> &invitation) = 0;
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
		const std::wstring &key);
	void stop();
	bool isRunning() const;
	void setDataObserver(IRDSRelayDataObserver *observer);
	void setInvitationObserver(IRDSRelayInvitationObserver *observer);
	int sendTunnelData(const std::vector<std::uint8_t> &data);
	int sendInvitation(const std::vector<std::uint8_t> &invitation);

private:
	class RDSRelayConnectionData;

	RDSRelayConnection(const RDSRelayConnection &) = delete;
	RDSRelayConnection &operator=(const RDSRelayConnection &) = delete;

	std::unique_ptr<RDSRelayConnectionData> m_data;
};
}

#endif // REMOTE_RELAY_CONNECTION_H_

