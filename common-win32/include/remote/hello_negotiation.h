/*
 * File: hello_negotiation.h
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Encode and validate Relay application capability negotiation.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_HELLO_NEGOTIATION_H_
#define REMOTE_HELLO_NEGOTIATION_H_

#include <cstdint>
#include <string>
#include <vector>

namespace remote
{
constexpr std::uint16_t HELLO_APPLICATION_PROTOCOL_VERSION = 2;
constexpr std::uint64_t HELLO_CAPABILITY_KCP_DATA = 1ULL << 0U;
constexpr std::uint64_t HELLO_CAPABILITY_TLS_TCP_FALLBACK = 1ULL << 1U;
constexpr std::uint64_t HELLO_CAPABILITY_DIRECT_STREAM = 1ULL << 2U;
constexpr std::uint64_t HELLO_CAPABILITY_E2E_AEAD = 1ULL << 3U;
constexpr std::uint64_t HELLO_CAPABILITY_DEVICE_IDENTITY_V2 = 1ULL << 4U;
constexpr std::uint64_t HELLO_CAPABILITY_MULTI_VIEWER = 1ULL << 5U;
constexpr std::uint64_t HELLO_CAPABILITY_TASK_CHANNELS = 1ULL << 6U;
constexpr std::uint64_t HELLO_CAPABILITY_TRANSPORT_READY = 1ULL << 7U;
constexpr std::uint64_t HELLO_CAPABILITY_STREAM_STARTUP = 1ULL << 8U;
constexpr std::uint64_t HELLO_CAPABILITY_TRANSPORT_RESTART = 1ULL << 9U;
constexpr std::uint64_t HELLO_CAPABILITY_DATA_LEASE = 1ULL << 10U;
constexpr std::uint64_t HELLO_CAPABILITY_LOOPBACK_BRIDGE = 1ULL << 11U;
constexpr std::uint64_t HELLO_CAPABILITY_KEY_ROTATION = 1ULL << 12U;
constexpr std::uint64_t HELLO_CAPABILITY_BACKEND_AGREEMENT = 1ULL << 13U;
constexpr std::uint64_t HELLO_CAPABILITY_BACKEND_DIRECT = 1ULL << 14U;
constexpr std::uint64_t HELLO_CAPABILITY_BACKEND_LOOPBACK = 1ULL << 15U;
constexpr std::uint64_t HELLO_CAPABILITY_BACKEND_FILES = 1ULL << 16U;
constexpr std::uint64_t HELLO_CAPABILITY_DEVICE_CODE_ROUTE = 1ULL << 17U;
constexpr std::uint64_t HELLO_CAPABILITY_SERVER_TIME = 1ULL << 18U;
constexpr std::uint64_t HELLO_ENDPOINT_CAPABILITIES =
	HELLO_CAPABILITY_KCP_DATA | HELLO_CAPABILITY_TLS_TCP_FALLBACK
	| HELLO_CAPABILITY_DIRECT_STREAM | HELLO_CAPABILITY_E2E_AEAD
	| HELLO_CAPABILITY_DEVICE_IDENTITY_V2 | HELLO_CAPABILITY_MULTI_VIEWER
	| HELLO_CAPABILITY_TASK_CHANNELS | HELLO_CAPABILITY_TRANSPORT_READY | HELLO_CAPABILITY_STREAM_STARTUP
	| HELLO_CAPABILITY_TRANSPORT_RESTART | HELLO_CAPABILITY_DATA_LEASE | HELLO_CAPABILITY_LOOPBACK_BRIDGE
	| HELLO_CAPABILITY_KEY_ROTATION | HELLO_CAPABILITY_DEVICE_CODE_ROUTE | HELLO_CAPABILITY_SERVER_TIME;
constexpr std::uint64_t HELLO_REQUIRED_CAPABILITIES =
	HELLO_CAPABILITY_DIRECT_STREAM | HELLO_CAPABILITY_E2E_AEAD
	| HELLO_CAPABILITY_DEVICE_IDENTITY_V2 | HELLO_CAPABILITY_TRANSPORT_READY | HELLO_CAPABILITY_STREAM_STARTUP;

enum class RDSHelloNegotiationResult
{
	SuccessHelloNegotiationResult = 0,
	InvalidArgumentHelloNegotiationResult,
	InvalidJsonHelloNegotiationResult,
	IncompatibleVersionHelloNegotiationResult,
	MissingCapabilityHelloNegotiationResult,
	NonceMismatchHelloNegotiationResult,
	PayloadLimitHelloNegotiationResult
};

RDSHelloNegotiationResult EncodeHelloRequest(
	bool serverRole,
	const std::string &nonce,
	std::uint32_t maximumPayload,
	std::vector<std::uint8_t> *payload);
RDSHelloNegotiationResult EncodeHelloRequest(
	bool serverRole,
	const std::string &nonce,
	std::uint32_t maximumPayload,
	std::uint64_t capabilities,
	std::vector<std::uint8_t> *payload);
RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload);
RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities);
RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities,
	std::string *registerChallenge);
RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities,
	std::string *registerChallenge,
	std::int64_t *serverTimeUnix);
bool ParseRegisterOkChallenge(
	const std::vector<std::uint8_t> &payload,
	std::string *nextChallenge);
}

#endif // REMOTE_HELLO_NEGOTIATION_H_
