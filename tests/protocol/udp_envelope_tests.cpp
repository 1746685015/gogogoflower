/*
 * File: udp_envelope_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-05
 * Purpose: Verify the C++ UDP envelope codec and the shared Go/C++ golden vector.
 * SPDX-License-Identifier: MIT
 */

#include <array>
#include <cstdint>
#include <iostream>
#include <vector>

#include "remote/udp_envelope.h"

namespace
{
bool TestRoundTrip()
{
	remote::RDSUdpEnvelope input;
	input.type = remote::RDSUdpPacketType::DataUdpPacketType;
	input.flags = 0x0102U;
	input.routeId = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
	input.generation = 0x0102030405060708ULL;
	input.sequence = 0x1112131415161718ULL;
	input.payload = {0xDEU, 0xADU};

	std::vector<std::uint8_t> packet;
	if (remote::EncodeUdpEnvelope(input, &packet)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		return false;
	remote::RDSUdpEnvelope output;
	return remote::DecodeUdpEnvelope(packet, &output)
		== remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		&& output.type == input.type
		&& output.flags == input.flags
		&& output.routeId == input.routeId
		&& output.generation == input.generation
		&& output.sequence == input.sequence
		&& output.payload == input.payload;
}

bool TestGoldenVector()
{
	const std::vector<std::uint8_t> expected = {
		'R', 'D', 'U', '2',
		1, 3, 0x01, 0x02, 0x00, 0x2C, 0x00, 0x02,
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
		1, 2, 3, 4, 5, 6, 7, 8,
		0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
		0xDE, 0xAD
	};

	remote::RDSUdpEnvelope envelope;
	envelope.type = remote::RDSUdpPacketType::DataUdpPacketType;
	envelope.flags = 0x0102U;
	envelope.routeId = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
	envelope.generation = 0x0102030405060708ULL;
	envelope.sequence = 0x1112131415161718ULL;
	envelope.payload = {0xDEU, 0xADU};
	std::vector<std::uint8_t> actual;
	return remote::EncodeUdpEnvelope(envelope, &actual)
		== remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		&& actual == expected;
}

bool TestRejection()
{
	remote::RDSUdpEnvelope envelope;
	envelope.payload.resize(remote::UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE + 1U);
	std::vector<std::uint8_t> packet;
	if (remote::EncodeUdpEnvelope(envelope, &packet)
		!= remote::RDSUdpEnvelopeResult::DatagramTooLargeUdpEnvelopeResult)
		return false;

	packet.assign(remote::UDP_ENVELOPE_HEADER_SIZE, 0);
	remote::RDSUdpEnvelope output;
	return remote::DecodeUdpEnvelope(packet, &output)
		== remote::RDSUdpEnvelopeResult::InvalidMagicUdpEnvelopeResult;
}
}

int main()
{
	if (!TestRoundTrip())
	{
		std::cerr << "UDP envelope round-trip test failed.\n";
		return 1;
	}
	if (!TestGoldenVector())
	{
		std::cerr << "UDP envelope golden-vector test failed.\n";
		return 2;
	}
	if (!TestRejection())
	{
		std::cerr << "UDP envelope rejection test failed.\n";
		return 3;
	}
	std::cout << "UDP envelope tests passed.\n";
	return 0;
}
