/*
 * File: transport_policy_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-10
 * Purpose: Verify transport restrictions and reject malformed replacement contexts.
 * SPDX-License-Identifier: MIT
 */

#include "remote/transport_policy.h"

#include <iostream>

#include "remote/hello_negotiation.h"

namespace
{
bool TestPolicy()
{
	remote::RDSTransportMode mode = remote::RDSTransportMode::AutomaticTransportMode;
	if (!remote::ParseTransportMode(L"", &mode) || !remote::ParseTransportMode(L"auto", &mode)
		|| remote::TransportCapabilities(mode) != remote::HELLO_ENDPOINT_CAPABILITIES
		|| !remote::ParseTransportMode(L"kcp", &mode)
		|| (remote::TransportCapabilities(mode) & remote::HELLO_CAPABILITY_TLS_TCP_FALLBACK) != 0
		|| !remote::ParseTransportMode(L"tcp", &mode)
		|| (remote::TransportCapabilities(mode) & remote::HELLO_CAPABILITY_KCP_DATA) != 0
		|| remote::ParseTransportMode(L"Auto", &mode) || remote::ParseTransportMode(L"udp", &mode))
	{
		return false;
	}
	std::vector<std::uint8_t> hello;
	return remote::EncodeHelloRequest(false, std::string(64, 'a'), 65536,
		remote::TransportCapabilities(mode), &hello)
		== remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult
		&& remote::EncodeHelloRequest(false, std::string(64, 'a'), 65536,
		remote::HELLO_REQUIRED_CAPABILITIES, &hello)
		== remote::RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
}

bool TestReplacement()
{
	remote::RDSRelaySessionId oldSession = {};
	oldSession[0] = 1;
	remote::RDSRelaySessionId replacement = {};
	replacement[0] = 2;
	std::vector<std::uint8_t> payload;
	if (!remote::EncodeTransportRestart(
		remote::RDSTransportFailureReason::TimeoutTransportFailureReason, &payload))
	{
		return false;
	}
	payload.insert(payload.end(), replacement.begin(), replacement.end());
	remote::RDSRelaySessionId decoded = {};
	if (!remote::DecodeSessionReset(payload, oldSession, &decoded) || decoded != replacement
		|| remote::DecodeSessionReset(payload, replacement, &decoded))
	{
		return false;
	}
	for (std::size_t index = 0; index < 4; ++index)
	{
		auto corrupted = payload;
		corrupted[index] = 255;
		if (remote::DecodeSessionReset(corrupted, oldSession, &decoded))
			return false;
	}
	for (std::size_t length = 0; length < payload.size(); ++length)
	{
		if (remote::DecodeSessionReset(std::vector<std::uint8_t>(payload.begin(), payload.begin() + length),
			oldSession, &decoded))
		{
			return false;
		}
	}
	payload.push_back(0);
	return !remote::DecodeSessionReset(payload, oldSession, &decoded);
}
}

int main()
{
	if (!TestPolicy() || !TestReplacement())
	{
		std::cerr << "Transport policy/replacement validation failed.\n";
		return 1;
	}
	std::cout << "Transport policy tests passed.\n";
	return 0;
}
