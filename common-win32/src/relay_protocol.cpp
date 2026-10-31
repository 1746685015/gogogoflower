/*
 * File: relay_protocol.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Encode and decode Relay protocol frames.
 * SPDX-License-Identifier: MIT
 */

#include "remote/relay_protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace
{
constexpr std::array<std::uint8_t, 4> RELAY_MAGIC = {'R', 'D', 'S', '1'};

void WriteUint16(std::uint16_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint32(std::uint32_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
	destination[2] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[3] = static_cast<std::uint8_t>(value & 0xFFU);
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

std::uint32_t ReadUint32(const std::uint8_t *source)
{
	return (static_cast<std::uint32_t>(source[0]) << 24U)
		| (static_cast<std::uint32_t>(source[1]) << 16U)
		| (static_cast<std::uint32_t>(source[2]) << 8U)
		| static_cast<std::uint32_t>(source[3]);
}

std::uint64_t ReadUint64(const std::uint8_t *source)
{
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint64_t>(source[index]);
	return value;
}

bool IsKnownMessageType(remote::RDSRelayMessageType type)
{
	const std::uint16_t numericType = static_cast<std::uint16_t>(type);
	return numericType >= static_cast<std::uint16_t>(
		remote::RDSRelayMessageType::RegisterRelayMessageType)
		&& numericType <= static_cast<std::uint16_t>(
			remote::RDSRelayMessageType::DiagnosticResultRelayMessageType);
}
}

namespace remote
{
RDSRelayHeader::RDSRelayHeader()
	: type(RDSRelayMessageType::ErrorRelayMessageType)
	, requestId(0)
	, sessionId()
	, payloadLength(0)
{
}

RDSRelayFrame::RDSRelayFrame()
	: type(RDSRelayMessageType::ErrorRelayMessageType)
	, requestId(0)
	, sessionId()
	, payload()
{
}

RDSRelayProtocolResult EncodeRelayFrame(
	const RDSRelayFrame &frame,
	std::uint32_t maximumPayload,
	std::vector<std::uint8_t> *encodedFrame)
{
	if (encodedFrame == nullptr)
		return RDSRelayProtocolResult::InvalidArgumentRelayProtocolResult;
	encodedFrame->clear();
	if (!IsKnownMessageType(frame.type))
		return RDSRelayProtocolResult::UnknownTypeRelayProtocolResult;
	if (frame.payload.size() > maximumPayload
		|| frame.payload.size() > std::numeric_limits<std::uint32_t>::max())
		return RDSRelayProtocolResult::PayloadTooLargeRelayProtocolResult;

	encodedFrame->resize(RELAY_HEADER_SIZE + frame.payload.size());
	std::copy(RELAY_MAGIC.begin(), RELAY_MAGIC.end(), encodedFrame->begin());
	WriteUint16(RELAY_PROTOCOL_VERSION, encodedFrame->data() + 4);
	WriteUint16(static_cast<std::uint16_t>(frame.type), encodedFrame->data() + 6);
	WriteUint32(static_cast<std::uint32_t>(frame.payload.size()), encodedFrame->data() + 8);
	WriteUint64(frame.requestId, encodedFrame->data() + 12);
	std::copy(frame.sessionId.begin(), frame.sessionId.end(), encodedFrame->begin() + 20);
	std::copy(frame.payload.begin(), frame.payload.end(), encodedFrame->begin() + RELAY_HEADER_SIZE);
	return RDSRelayProtocolResult::SuccessRelayProtocolResult;
}

RDSRelayProtocolResult DecodeRelayHeader(
	const std::array<std::uint8_t, RELAY_HEADER_SIZE> &encodedHeader,
	std::uint32_t maximumPayload,
	RDSRelayHeader *header)
{
	if (header == nullptr)
		return RDSRelayProtocolResult::InvalidArgumentRelayProtocolResult;
	if (!std::equal(RELAY_MAGIC.begin(), RELAY_MAGIC.end(), encodedHeader.begin()))
		return RDSRelayProtocolResult::InvalidMagicRelayProtocolResult;
	if (ReadUint16(encodedHeader.data() + 4) != RELAY_PROTOCOL_VERSION)
		return RDSRelayProtocolResult::InvalidVersionRelayProtocolResult;

	const RDSRelayMessageType type =
		static_cast<RDSRelayMessageType>(ReadUint16(encodedHeader.data() + 6));
	if (!IsKnownMessageType(type))
		return RDSRelayProtocolResult::UnknownTypeRelayProtocolResult;

	const std::uint32_t payloadLength = ReadUint32(encodedHeader.data() + 8);
	if (payloadLength > maximumPayload)
		return RDSRelayProtocolResult::PayloadTooLargeRelayProtocolResult;

	header->type = type;
	header->requestId = ReadUint64(encodedHeader.data() + 12);
	std::copy(encodedHeader.begin() + 20, encodedHeader.end(), header->sessionId.begin());
	header->payloadLength = payloadLength;
	return RDSRelayProtocolResult::SuccessRelayProtocolResult;
}

RDSRelayProtocolResult DecodeRelayFrame(
	const std::vector<std::uint8_t> &encodedFrame,
	std::uint32_t maximumPayload,
	RDSRelayFrame *frame)
{
	if (frame == nullptr)
		return RDSRelayProtocolResult::InvalidArgumentRelayProtocolResult;
	if (encodedFrame.size() < RELAY_HEADER_SIZE)
		return RDSRelayProtocolResult::TruncatedFrameRelayProtocolResult;

	std::array<std::uint8_t, RELAY_HEADER_SIZE> encodedHeader = {};
	std::copy_n(encodedFrame.begin(), RELAY_HEADER_SIZE, encodedHeader.begin());
	RDSRelayHeader header;
	const RDSRelayProtocolResult result = DecodeRelayHeader(
		encodedHeader,
		maximumPayload,
		&header);
	if (result != RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return result;
	if (encodedFrame.size() != RELAY_HEADER_SIZE + header.payloadLength)
		return RDSRelayProtocolResult::TruncatedFrameRelayProtocolResult;

	frame->type = header.type;
	frame->requestId = header.requestId;
	frame->sessionId = header.sessionId;
	frame->payload.assign(encodedFrame.begin() + RELAY_HEADER_SIZE, encodedFrame.end());
	return RDSRelayProtocolResult::SuccessRelayProtocolResult;
}
}
