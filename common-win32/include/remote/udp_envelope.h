/*
 * File: udp_envelope.h
 * Created by: Codex
 * Created on: 2026-11-05
 * Purpose: Define the versioned UDP data-plane routing envelope.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_UDP_ENVELOPE_H_
#define REMOTE_UDP_ENVELOPE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace remote
{
constexpr std::size_t UDP_ENVELOPE_HEADER_SIZE = 44;
constexpr std::size_t UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE = 1200;
constexpr std::size_t UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE =
	UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE - UDP_ENVELOPE_HEADER_SIZE;
constexpr std::uint8_t UDP_ENVELOPE_VERSION = 1;
using RDSUdpRouteId = std::array<std::uint8_t, 16>;

enum class RDSUdpPacketType : std::uint8_t
{
	DataHelloUdpPacketType = 1,
	DataReadyUdpPacketType,
	DataUdpPacketType,
	RebindChallengeUdpPacketType,
	RebindProofUdpPacketType,
	KeyUpdateUdpPacketType,
	KeyUpdateAckUdpPacketType
};

enum class RDSUdpEnvelopeResult
{
	SuccessUdpEnvelopeResult = 0,
	InvalidArgumentUdpEnvelopeResult,
	InvalidMagicUdpEnvelopeResult,
	InvalidVersionUdpEnvelopeResult,
	UnknownTypeUdpEnvelopeResult,
	DatagramTooLargeUdpEnvelopeResult,
	InvalidLengthUdpEnvelopeResult
};

struct RDSUdpEnvelope
{
	RDSUdpEnvelope();

	RDSUdpPacketType type;
	std::uint16_t flags;
	RDSUdpRouteId routeId;
	std::uint64_t generation;
	std::uint64_t sequence;
	std::vector<std::uint8_t> payload;
};

RDSUdpEnvelopeResult EncodeUdpEnvelope(
	const RDSUdpEnvelope &envelope,
	std::vector<std::uint8_t> *packet);
RDSUdpEnvelopeResult DecodeUdpEnvelope(
	const std::vector<std::uint8_t> &packet,
	RDSUdpEnvelope *envelope);
}

#endif // REMOTE_UDP_ENVELOPE_H_
