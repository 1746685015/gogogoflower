/*
 * File: transport_policy.cpp
 * Created by: Codex
 * Created on: 2026-11-10
 * Purpose: Validate transport configuration and session replacement context.
 * SPDX-License-Identifier: MIT
 */

#include "remote/transport_policy.h"

#include <algorithm>

#include "remote/hello_negotiation.h"

namespace remote
{
bool ParseTransportMode(const std::wstring &text, RDSTransportMode *mode)
{
	if (mode == nullptr)
		return false;
	if (text.empty() || text == L"auto")
		*mode = RDSTransportMode::AutomaticTransportMode;
	else if (text == L"kcp")
		*mode = RDSTransportMode::KcpTransportMode;
	else if (text == L"tcp")
		*mode = RDSTransportMode::TlsTcpTransportMode;
	else
		return false;
	return true;
}

std::uint64_t TransportCapabilities(RDSTransportMode mode)
{
	if (mode == RDSTransportMode::AutomaticTransportMode)
		return HELLO_ENDPOINT_CAPABILITIES;
	if (mode == RDSTransportMode::KcpTransportMode)
		return HELLO_ENDPOINT_CAPABILITIES & ~HELLO_CAPABILITY_TLS_TCP_FALLBACK;
	if (mode == RDSTransportMode::TlsTcpTransportMode)
		return HELLO_ENDPOINT_CAPABILITIES & ~HELLO_CAPABILITY_KCP_DATA;
	return 0;
}

bool EncodeTransportRestart(RDSTransportFailureReason reason, std::vector<std::uint8_t> *payload)
{
	const std::uint8_t code = static_cast<std::uint8_t>(reason);
	if (payload == nullptr || code < 1 || code > 4)
		return false;
	*payload = {1, 1, code, 0};
	return true;
}

bool DecodeSessionReset(
	const std::vector<std::uint8_t> &payload,
	const RDSRelaySessionId &oldSessionId,
	RDSRelaySessionId *newSessionId)
{
	if (newSessionId == nullptr || oldSessionId == RDSRelaySessionId()
		|| payload.size() != 20 || payload[0] != 1 || payload[1] != 1
		|| payload[2] < 1 || payload[2] > 4 || payload[3] != 0)
	{
		return false;
	}
	RDSRelaySessionId replacement = {};
	std::copy(payload.begin() + 4, payload.end(), replacement.begin());
	if (replacement == RDSRelaySessionId() || replacement == oldSessionId)
		return false;
	*newSessionId = replacement;
	return true;
}
}
