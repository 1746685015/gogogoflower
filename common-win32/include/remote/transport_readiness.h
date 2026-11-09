/*
 * File: transport_readiness.h
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Gate RDP startup on matching local and peer KCP readiness.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TRANSPORT_READINESS_H_
#define REMOTE_TRANSPORT_READINESS_H_

#include <chrono>
#include <cstdint>
#include <vector>

#include "remote/data_offer.h"
#include "remote/relay_protocol.h"

namespace remote
{
constexpr std::uint64_t TRANSPORT_READY_REQUEST_ID = 2;
constexpr std::uint32_t TRANSPORT_READY_TIMEOUT_SECONDS = 15;
constexpr std::uint32_t VIEWER_READY_TIMEOUT_SECONDS = 30;

class RDSTransportReadiness final
{
public:
	RDSTransportReadiness();
	bool init(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer,
		std::uint16_t keyEpoch);
	bool initTls(const RDSRelaySessionId &sessionId, RDSDataEndpointRole role);
	bool isInitialized() const;
	bool isLocalReady() const;
	bool isReady() const;
	bool hasExpired(std::chrono::steady_clock::time_point now) const;
	bool markLocalReady(std::vector<std::uint8_t> *payload);
	bool receivePeerReady(const std::vector<std::uint8_t> &payload);
	bool beginViewerStartup();
	bool isViewerReady() const;
	bool isStreaming() const;
	bool markViewerReady(std::vector<std::uint8_t> *payload);
	bool receiveViewerReady(const std::vector<std::uint8_t> &payload);
	bool markStreaming(std::vector<std::uint8_t> *payload);
	bool receiveStreaming(const std::vector<std::uint8_t> &payload);

private:
	void encodeContext(const char *magic, std::vector<std::uint8_t> *payload) const;
	bool matchesPeerContext(const char *magic, const std::vector<std::uint8_t> &payload) const;
	RDSRelaySessionId m_sessionId;
	RDSUdpRouteId m_routeId;
	std::uint64_t m_generation;
	std::uint16_t m_keyEpoch;
	RDSDataEndpointRole m_role;
	bool m_initialized;
	bool m_localReady;
	bool m_peerReady;
	std::chrono::steady_clock::time_point m_deadline;
	bool m_viewerStarting;
	bool m_viewerReady;
	bool m_streaming;
	std::chrono::steady_clock::time_point m_viewerDeadline;
};
}

#endif // REMOTE_TRANSPORT_READINESS_H_
