/*
 * File: transport_policy.h
 * Created by: Codex
 * Created on: 2026-11-10
 * Purpose: Define explicit transport selection and bounded TLS restart messages.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TRANSPORT_POLICY_H_
#define REMOTE_TRANSPORT_POLICY_H_

#include <cstdint>
#include <string>
#include <vector>

#include "remote/relay_protocol.h"

namespace remote
{
enum class RDSTransportMode
{
	AutomaticTransportMode = 0,
	KcpTransportMode,
	TlsTcpTransportMode
};

enum class RDSTransportFailureReason : std::uint8_t
{
	BindingTransportFailureReason = 1,
	TimeoutTransportFailureReason,
	SocketTransportFailureReason,
	StalledTransportFailureReason
};

bool ParseTransportMode(const std::wstring &text, RDSTransportMode *mode);
std::uint64_t TransportCapabilities(RDSTransportMode mode);
bool EncodeTransportRestart(RDSTransportFailureReason reason, std::vector<std::uint8_t> *payload);
bool DecodeSessionReset(
	const std::vector<std::uint8_t> &payload,
	const RDSRelaySessionId &oldSessionId,
	RDSRelaySessionId *newSessionId);
}

#endif // REMOTE_TRANSPORT_POLICY_H_
