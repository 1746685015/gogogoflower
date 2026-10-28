/*
 * File: relay_protocol_tests.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify the C++ Relay protocol codec against the shared wire format.
 * SPDX-License-Identifier: MIT
 */

#include <cstdint>
#include <iostream>
#include <vector>

#include "remote/relay_protocol.h"

namespace
{
bool TestRoundTrip()
{
	remote::RDSRelayFrame input;
	input.type = remote::RDSRelayMessageType::TunnelDataRelayMessageType;
	input.requestId = 0x0102030405060708ULL;
	input.sessionId = {1, 2, 3, 4};
	input.payload = {9, 8, 7, 6, 5};

	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		input,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	if (encoded.size() != remote::RELAY_HEADER_SIZE + input.payload.size())
		return false;
	if (encoded[12] != 0x01 || encoded[19] != 0x08)
		return false;

	remote::RDSRelayFrame output;
	if (remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&output) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	return output.type == input.type
		&& output.requestId == input.requestId
		&& output.sessionId == input.sessionId
		&& output.payload == input.payload;
}

bool TestInvalidMagic()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::PingRelayMessageType;
	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		frame,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	encoded[0] = 'X';

	remote::RDSRelayFrame decoded;
	return remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&decoded) == remote::RDSRelayProtocolResult::InvalidMagicRelayProtocolResult;
}

bool TestPayloadLimit()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::TunnelDataRelayMessageType;
	frame.payload.resize(9);
	std::vector<std::uint8_t> encoded;
	return remote::EncodeRelayFrame(frame, 8, &encoded)
		== remote::RDSRelayProtocolResult::PayloadTooLargeRelayProtocolResult;
}

bool TestTruncatedFrame()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::PingRelayMessageType;
	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		frame,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	encoded.pop_back();

	remote::RDSRelayFrame decoded;
	return remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&decoded) == remote::RDSRelayProtocolResult::TruncatedFrameRelayProtocolResult;
}
}

int main()
{
	if (!TestRoundTrip())
	{
		std::cerr << "Relay protocol round-trip test failed.\n";
		return 1;
	}
	if (!TestInvalidMagic())
	{
		std::cerr << "Relay invalid-magic test failed.\n";
		return 2;
	}
	if (!TestPayloadLimit())
	{
		std::cerr << "Relay payload-limit test failed.\n";
		return 3;
	}
	if (!TestTruncatedFrame())
	{
		std::cerr << "Relay truncated-frame test failed.\n";
		return 4;
	}

	std::cout << "Relay protocol tests passed.\n";
	return 0;
}

