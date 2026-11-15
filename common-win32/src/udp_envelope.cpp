/*
 * File: udp_envelope.cpp
 * Created by: Codex
 * Created on: 2026-11-05
 * Purpose: Encode and decode the versioned UDP data-plane routing envelope.
 * SPDX-License-Identifier: MIT
 */

#include "remote/udp_envelope.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace
{
constexpr std::array<std::uint8_t, 4> UDP_ENVELOPE_MAGIC = {'R', 'D', 'U', '2'};

void WriteUint16(std::uint16_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint64(std::uint64_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

std::uint16_t ReadUint16(const std::uint8_t *source)
{
	return static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(source[0]) << 8U)
		| static_cast<std::uint16_t>(source[1]));
}

std::uint64_t ReadUint64(const std::uint8_t *source)
{
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint64_t>(source[index]);
	return value;
}

bool IsKnownPacketType(remote::RDSUdpPacketType type)
{
	const std::uint8_t numericType = static_cast<std::uint8_t>(type);
	return numericType >= static_cast<std::uint8_t>(
		remote::RDSUdpPacketType::DataHelloUdpPacketType)
		&& numericType <= static_cast<std::uint8_t>(
			remote::RDSUdpPacketType::KeyUpdateAckUdpPacketType);
}
}

namespace remote
{
RDSUdpEnvelope::RDSUdpEnvelope()
	: type(RDSUdpPacketType::DataUdpPacketType)
	, flags(0)
	, routeId()
	, generation(0)
	, sequence(0)
	, payload()
{
}

RDSUdpEnvelopeResult EncodeUdpEnvelope(
	const RDSUdpEnvelope &envelope,
	std::vector<std::uint8_t> *packet)
{
	if (packet == nullptr)
		return RDSUdpEnvelopeResult::InvalidArgumentUdpEnvelopeResult;
	packet->clear();
	if (!IsKnownPacketType(envelope.type))
		return RDSUdpEnvelopeResult::UnknownTypeUdpEnvelopeResult;
	if (envelope.payload.size() > UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE)
		return RDSUdpEnvelopeResult::DatagramTooLargeUdpEnvelopeResult;

	packet->resize(UDP_ENVELOPE_HEADER_SIZE + envelope.payload.size());
	std::copy(UDP_ENVELOPE_MAGIC.begin(), UDP_ENVELOPE_MAGIC.end(), packet->begin());
	(*packet)[4] = UDP_ENVELOPE_VERSION;
	(*packet)[5] = static_cast<std::uint8_t>(envelope.type);
	WriteUint16(envelope.flags, packet->data() + 6);
	WriteUint16(static_cast<std::uint16_t>(UDP_ENVELOPE_HEADER_SIZE), packet->data() + 8);
	WriteUint16(static_cast<std::uint16_t>(envelope.payload.size()), packet->data() + 10);
	std::copy(envelope.routeId.begin(), envelope.routeId.end(), packet->begin() + 12);
	WriteUint64(envelope.generation, packet->data() + 28);
	WriteUint64(envelope.sequence, packet->data() + 36);
	std::copy(envelope.payload.begin(), envelope.payload.end(), packet->begin() + UDP_ENVELOPE_HEADER_SIZE);
	return RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult;
}

RDSUdpEnvelopeResult DecodeUdpEnvelope(
	const std::vector<std::uint8_t> &packet,
	RDSUdpEnvelope *envelope)
{
	if (envelope == nullptr)
		return RDSUdpEnvelopeResult::InvalidArgumentUdpEnvelopeResult;
	if (packet.size() > UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE)
		return RDSUdpEnvelopeResult::DatagramTooLargeUdpEnvelopeResult;
	if (packet.size() < UDP_ENVELOPE_HEADER_SIZE)
		return RDSUdpEnvelopeResult::InvalidLengthUdpEnvelopeResult;
	if (!std::equal(UDP_ENVELOPE_MAGIC.begin(), UDP_ENVELOPE_MAGIC.end(), packet.begin()))
		return RDSUdpEnvelopeResult::InvalidMagicUdpEnvelopeResult;
	if (packet[4] != UDP_ENVELOPE_VERSION)
		return RDSUdpEnvelopeResult::InvalidVersionUdpEnvelopeResult;

	const RDSUdpPacketType type = static_cast<RDSUdpPacketType>(packet[5]);
	if (!IsKnownPacketType(type))
		return RDSUdpEnvelopeResult::UnknownTypeUdpEnvelopeResult;
	if (ReadUint16(packet.data() + 8) != UDP_ENVELOPE_HEADER_SIZE)
		return RDSUdpEnvelopeResult::InvalidLengthUdpEnvelopeResult;
	const std::size_t payloadLength = ReadUint16(packet.data() + 10);
	if (packet.size() != UDP_ENVELOPE_HEADER_SIZE + payloadLength)
		return RDSUdpEnvelopeResult::InvalidLengthUdpEnvelopeResult;

	envelope->type = type;
	envelope->flags = ReadUint16(packet.data() + 6);
	std::copy(packet.begin() + 12, packet.begin() + 28, envelope->routeId.begin());
	envelope->generation = ReadUint64(packet.data() + 28);
	envelope->sequence = ReadUint64(packet.data() + 36);
	envelope->payload.assign(packet.begin() + UDP_ENVELOPE_HEADER_SIZE, packet.end());
	return RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult;
}
}
