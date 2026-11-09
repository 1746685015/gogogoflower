/*
 * File: transport_readiness.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Validate the bounded Direct COM/KCP readiness control message.
 * SPDX-License-Identifier: MIT
 */

#include "remote/transport_readiness.h"

#include <algorithm>
#include <array>

namespace
{
constexpr std::size_t READY_PAYLOAD_SIZE = 52;
constexpr char READY_MAGIC[] = "RTR2";
constexpr char VIEWER_READY_MAGIC[] = "RVR2";
constexpr char STREAMING_MAGIC[] = "RSS2";
constexpr std::uint8_t READY_VERSION = 1;
constexpr std::uint8_t DIRECT_COM_BACKEND = 1;
}

namespace remote
{
RDSTransportReadiness::RDSTransportReadiness()
	: m_sessionId()
	, m_routeId()
	, m_generation(0)
	, m_keyEpoch(0)
	, m_role(RDSDataEndpointRole::UnknownDataEndpointRole)
	, m_initialized(false)
	, m_localReady(false)
	, m_peerReady(false)
	, m_deadline()
	, m_viewerStarting(false)
	, m_viewerReady(false)
	, m_streaming(false)
	, m_viewerDeadline()
{
}

bool RDSTransportReadiness::init(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer,
	std::uint16_t keyEpoch)
{
	if (m_initialized || sessionId == RDSRelaySessionId() || keyEpoch == 0
		|| offer.routeId == RDSUdpRouteId() || offer.generation == 0
		|| (offer.role != RDSDataEndpointRole::ServerDataEndpointRole
			&& offer.role != RDSDataEndpointRole::ClientDataEndpointRole))
	{
		return false;
	}
	m_sessionId = sessionId;
	m_routeId = offer.routeId;
	m_generation = offer.generation;
	m_keyEpoch = keyEpoch;
	m_role = offer.role;
	m_initialized = true;
	m_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(TRANSPORT_READY_TIMEOUT_SECONDS);
	return true;
}

bool RDSTransportReadiness::isInitialized() const
{
	return m_initialized;
}

bool RDSTransportReadiness::initTls(const RDSRelaySessionId &sessionId, RDSDataEndpointRole role)
{
	if (m_initialized || sessionId == RDSRelaySessionId()
		|| (role != RDSDataEndpointRole::ServerDataEndpointRole
			&& role != RDSDataEndpointRole::ClientDataEndpointRole))
	{
		return false;
	}
	m_sessionId = sessionId;
	m_generation = 1;
	m_role = role;
	m_initialized = true;
	m_localReady = true;
	m_peerReady = true;
	return true;
}

bool RDSTransportReadiness::isLocalReady() const
{
	return m_localReady;
}

bool RDSTransportReadiness::isReady() const
{
	return m_initialized && m_localReady && m_peerReady;
}

bool RDSTransportReadiness::hasExpired(std::chrono::steady_clock::time_point now) const
{
	return m_initialized && ((!isReady() && now >= m_deadline)
		|| (m_viewerStarting && !m_streaming && now >= m_viewerDeadline));
}

bool RDSTransportReadiness::markLocalReady(std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || !m_initialized || m_localReady || hasExpired(std::chrono::steady_clock::now()))
		return false;
	encodeContext(READY_MAGIC, payload);
	m_localReady = true;
	return true;
}

void RDSTransportReadiness::encodeContext(const char *magic, std::vector<std::uint8_t> *payload) const
{
	payload->assign(READY_PAYLOAD_SIZE, 0);
	std::copy_n(magic, 4U, payload->begin());
	(*payload)[4] = READY_VERSION;
	(*payload)[5] = DIRECT_COM_BACKEND;
	(*payload)[6] = static_cast<std::uint8_t>(m_role);
	(*payload)[8] = static_cast<std::uint8_t>(m_keyEpoch >> 8U);
	(*payload)[9] = static_cast<std::uint8_t>(m_keyEpoch & 0xFFU);
	for (std::size_t index = 0; index < sizeof(m_generation); ++index)
		(*payload)[12U + index] = static_cast<std::uint8_t>(m_generation >> ((7U - index) * 8U));
	std::copy(m_sessionId.begin(), m_sessionId.end(), payload->begin() + 20);
	std::copy(m_routeId.begin(), m_routeId.end(), payload->begin() + 36);
}

bool RDSTransportReadiness::receivePeerReady(const std::vector<std::uint8_t> &payload)
{
	if (!matchesPeerContext(READY_MAGIC, payload))
		return false;
	// A duplicate matching ready message cannot advance or reset the barrier.
	m_peerReady = true;
	return true;
}

bool RDSTransportReadiness::matchesPeerContext(
	const char *magic,
	const std::vector<std::uint8_t> &payload) const
{
	if (!m_initialized || hasExpired(std::chrono::steady_clock::now()) || payload.size() != READY_PAYLOAD_SIZE
		|| !std::equal(magic, magic + 4, payload.begin())
		|| payload[4] != READY_VERSION || payload[5] != DIRECT_COM_BACKEND
		|| payload[7] != 0 || payload[10] != 0 || payload[11] != 0)
	{
		return false;
	}
	const RDSDataEndpointRole peerRole = m_role == RDSDataEndpointRole::ServerDataEndpointRole
		? RDSDataEndpointRole::ClientDataEndpointRole
		: RDSDataEndpointRole::ServerDataEndpointRole;
	const std::uint16_t keyEpoch = static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(payload[8]) << 8U) | payload[9]);
	std::uint64_t generation = 0;
	for (std::size_t index = 12; index < 20U; ++index)
		generation = (generation << 8U) | payload[index];
	if (payload[6] != static_cast<std::uint8_t>(peerRole)
		|| keyEpoch != m_keyEpoch || generation != m_generation
		|| !std::equal(m_sessionId.begin(), m_sessionId.end(), payload.begin() + 20)
		|| !std::equal(m_routeId.begin(), m_routeId.end(), payload.begin() + 36))
	{
		return false;
	}
	return true;
}

bool RDSTransportReadiness::beginViewerStartup()
{
	if (!isReady() || m_viewerStarting || hasExpired(std::chrono::steady_clock::now()))
		return false;
	m_viewerStarting = true;
	m_viewerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(VIEWER_READY_TIMEOUT_SECONDS);
	return true;
}

bool RDSTransportReadiness::isViewerReady() const
{
	return m_viewerReady;
}

bool RDSTransportReadiness::isStreaming() const
{
	return m_streaming;
}

bool RDSTransportReadiness::markViewerReady(std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || m_role != RDSDataEndpointRole::ClientDataEndpointRole
		|| !m_viewerStarting || m_viewerReady || hasExpired(std::chrono::steady_clock::now()))
	{
		return false;
	}
	encodeContext(VIEWER_READY_MAGIC, payload);
	m_viewerReady = true;
	return true;
}

bool RDSTransportReadiness::receiveViewerReady(const std::vector<std::uint8_t> &payload)
{
	if (m_role != RDSDataEndpointRole::ServerDataEndpointRole || !m_viewerStarting
		|| !matchesPeerContext(VIEWER_READY_MAGIC, payload))
	{
		return false;
	}
	m_viewerReady = true;
	return true;
}

bool RDSTransportReadiness::markStreaming(std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || m_role != RDSDataEndpointRole::ServerDataEndpointRole
		|| !m_viewerReady || m_streaming || hasExpired(std::chrono::steady_clock::now()))
	{
		return false;
	}
	encodeContext(STREAMING_MAGIC, payload);
	m_streaming = true;
	return true;
}

bool RDSTransportReadiness::receiveStreaming(const std::vector<std::uint8_t> &payload)
{
	if (m_role != RDSDataEndpointRole::ClientDataEndpointRole || !m_viewerReady
		|| !matchesPeerContext(STREAMING_MAGIC, payload))
	{
		return false;
	}
	m_streaming = true;
	return true;
}
}
