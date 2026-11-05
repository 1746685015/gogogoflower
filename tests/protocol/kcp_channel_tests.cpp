/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify a bidirectional KCP stream over versioned Relay envelopes.
 */

#include "remote/kcp_channel.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <vector>

namespace
{

remote::RDSDataOffer TestOffer(remote::RDSDataEndpointRole role)
{
	remote::RDSDataOffer offer;
	offer.address = "127.0.0.1:50033";
	offer.generation = 0x0102030405060708ULL;
	offer.conversationId = 0x11223344U;
	offer.role = role;
	offer.expiresAtUnix = 1893456000;
	offer.maximumDatagram = 1200;
	for (std::size_t index = 0; index < offer.routeId.size(); ++index)
		offer.routeId[index] = static_cast<std::uint8_t>(index);
	const std::uint8_t base = role == remote::RDSDataEndpointRole::ServerDataEndpointRole
		? 0x20U
		: 0x60U;
	for (std::size_t index = 0; index < offer.bindingKey.size(); ++index)
		offer.bindingKey[index] = static_cast<std::uint8_t>(base + index);
	return offer;
}

bool Activate(
	remote::RDSKcpChannel *channel,
	const remote::RDSDataOffer &offer)
{
	std::vector<std::uint8_t> ready;
	return remote::BuildDataReady(offer, 1, &ready)
			== remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult
		&& channel->inputPacket(ready)
			== remote::RDSKcpChannelResult::SuccessKcpChannelResult
		&& channel->state() == remote::RDSKcpChannelState::ActiveKcpChannelState;
}

bool Forward(
	remote::RDSKcpChannel *source,
	remote::RDSKcpChannel *destination,
	std::uint64_t *previousSequence,
	std::size_t *maximumPacketSize)
{
	std::vector<std::uint8_t> packet;
	while (source->takeOutputPacket(&packet))
	{
		remote::RDSUdpEnvelope envelope;
		if (remote::DecodeUdpEnvelope(packet, &envelope)
			!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
			|| envelope.sequence <= *previousSequence)
			return false;
		*previousSequence = envelope.sequence;
		*maximumPacketSize = (std::max)(*maximumPacketSize, packet.size());
		if (destination->inputPacket(packet)
			!= remote::RDSKcpChannelResult::SuccessKcpChannelResult)
			return false;
	}
	return true;
}

bool TestBidirectionalChannel()
{
	const remote::RDSDataOffer serverOffer =
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	const remote::RDSDataOffer clientOffer =
		TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	remote::RDSKcpChannel server(serverOffer, 100U);
	remote::RDSKcpChannel client(clientOffer, 500U);
	if (!Activate(&server, serverOffer) || !Activate(&client, clientOffer))
		return false;

	std::vector<std::uint8_t> expected(32U * 1024U);
	for (std::size_t index = 0; index < expected.size(); ++index)
		expected[index] = static_cast<std::uint8_t>((index * 31U) & 0xFFU);
	if (server.write(expected.data(), expected.size())
		!= remote::RDSKcpChannelResult::SuccessKcpChannelResult)
		return false;

	std::uint64_t serverSequence = 99;
	std::uint64_t clientSequence = 499;
	std::size_t maximumPacketSize = 0;
	std::vector<std::uint8_t> received;
	std::array<std::uint8_t, 173> buffer{};
	for (std::uint32_t now = 0; now <= 10000U; now += 5U)
	{
		if (server.update(now)
			!= remote::RDSKcpChannelResult::SuccessKcpChannelResult
			|| !Forward(&server, &client, &serverSequence, &maximumPacketSize)
			|| client.update(now)
				!= remote::RDSKcpChannelResult::SuccessKcpChannelResult
			|| !Forward(&client, &server, &clientSequence, &maximumPacketSize))
			return false;

		for (;;)
		{
			std::size_t bytesRead = 0;
			const remote::RDSKcpChannelResult result =
				client.read(buffer.data(), buffer.size(), &bytesRead);
			if (result == remote::RDSKcpChannelResult::NoDataKcpChannelResult)
				break;
			if (result != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
				return false;
			received.insert(received.end(), buffer.begin(), buffer.begin() + bytesRead);
		}
		if (received == expected)
			break;
	}
	return received == expected
		&& maximumPacketSize <= remote::UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE;
}

bool TestRejectsForgedReady()
{
	const remote::RDSDataOffer offer =
		TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	remote::RDSKcpChannel channel(offer, 1U);
	std::vector<std::uint8_t> ready;
	if (remote::BuildDataReady(offer, 1, &ready)
		!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
		return false;
	ready.back() ^= 1U;
	return channel.inputPacket(ready)
		== remote::RDSKcpChannelResult::AuthenticationFailedKcpChannelResult
		&& channel.state()
			== remote::RDSKcpChannelState::WaitingForReadyKcpChannelState;
}

} // namespace

int main()
{
	if (!TestBidirectionalChannel())
	{
		std::cerr << "KCP channel byte-stream test failed.\n";
		return 1;
	}
	if (!TestRejectsForgedReady())
	{
		std::cerr << "KCP channel forged-ready test failed.\n";
		return 1;
	}
	std::cout << "KCP channel tests passed.\n";
	return 0;
}
