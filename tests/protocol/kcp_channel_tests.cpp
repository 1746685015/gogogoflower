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

bool BuildTestKeyPair(
	const remote::RDSDataOffer &offer,
	remote::RDSAeadKeyMaterial *serverKeys,
	remote::RDSAeadKeyMaterial *clientKeys)
{
	if (serverKeys == nullptr || clientKeys == nullptr)
		return false;
	std::array<std::uint8_t, 32> sharedSecret{};
	std::array<std::uint8_t, 32> transcriptHash{};
	remote::RDSRelaySessionId sessionId{};
	for (std::size_t index = 0; index < sharedSecret.size(); ++index)
	{
		sharedSecret[index] = static_cast<std::uint8_t>(index + 1U);
		transcriptHash[index] = static_cast<std::uint8_t>(0x80U + index);
	}
	for (std::size_t index = 0; index < sessionId.size(); ++index)
		sessionId[index] = static_cast<std::uint8_t>(0x30U + index);
	return remote::DeriveAeadKeyMaterial(
		sharedSecret.data(),
		sharedSecret.size(),
		transcriptHash.data(),
		transcriptHash.size(),
		sessionId,
		offer.routeId,
		offer.generation,
		offer.conversationId,
		remote::RDSDataEndpointRole::ServerDataEndpointRole,
		3,
		serverKeys) == remote::RDSAeadResult::SuccessAeadResult
		&& remote::DeriveAeadKeyMaterial(
			sharedSecret.data(),
			sharedSecret.size(),
			transcriptHash.data(),
			transcriptHash.size(),
			sessionId,
			offer.routeId,
			offer.generation,
			offer.conversationId,
			remote::RDSDataEndpointRole::ClientDataEndpointRole,
			3,
			clientKeys) == remote::RDSAeadResult::SuccessAeadResult;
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

bool TestEncryptedChannelRejectsReplay()
{
	const remote::RDSDataOffer serverOffer =
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	const remote::RDSDataOffer clientOffer =
		TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeyPair(serverOffer, &serverKeys, &clientKeys))
	{
		std::cerr << "encrypted stage: derive\n";
		return false;
	}
	remote::RDSKcpChannel server(serverOffer, 1000U, serverKeys);
	remote::RDSKcpChannel client(clientOffer, 2000U, clientKeys);
	if (!Activate(&server, serverOffer) || !Activate(&client, clientOffer))
	{
		std::cerr << "encrypted stage: activate\n";
		return false;
	}

	const std::vector<std::uint8_t> expected = {
		0x10U, 0x20U, 0x30U, 0x40U, 0x50U, 0x60U
	};
	if (server.write(expected.data(), expected.size())
		!= remote::RDSKcpChannelResult::SuccessKcpChannelResult)
	{
		std::cerr << "encrypted stage: write\n";
		return false;
	}
	for (std::uint32_t now = 0;
		now <= 100U && server.pendingOutputPacketCount() == 0;
		now += 5U)
	{
		if (server.update(now)
			!= remote::RDSKcpChannelResult::SuccessKcpChannelResult)
		{
			std::cerr << "encrypted stage: update\n";
			return false;
		}
	}
	std::vector<std::uint8_t> packet;
	if (!server.takeOutputPacket(&packet))
	{
		std::cerr << "encrypted stage: no output\n";
		return false;
	}
	remote::RDSUdpEnvelope encryptedEnvelope;
	if (remote::DecodeUdpEnvelope(packet, &encryptedEnvelope)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		|| encryptedEnvelope.flags != 3
		|| encryptedEnvelope.payload.size() <= remote::AEAD_TAG_SIZE)
	{
		std::cerr << "encrypted stage: envelope\n";
		return false;
	}
	if (client.inputPacket(packet)
		!= remote::RDSKcpChannelResult::SuccessKcpChannelResult)
	{
		std::cerr << "encrypted stage: decrypt/input\n";
		return false;
	}
	if (client.inputPacket(packet)
		!= remote::RDSKcpChannelResult::ReplayRejectedKcpChannelResult)
	{
		std::cerr << "encrypted stage: replay\n";
		return false;
	}

	std::array<std::uint8_t, 32> received{};
	std::size_t bytesRead = 0;
	const remote::RDSKcpChannelResult readResult =
		client.read(received.data(), received.size(), &bytesRead);
	if (readResult != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
		std::cerr << "encrypted stage: read " << static_cast<int>(readResult) << "\n";
	return readResult == remote::RDSKcpChannelResult::SuccessKcpChannelResult
		&& bytesRead == expected.size()
		&& std::equal(expected.begin(), expected.end(), received.begin());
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
	if (!TestEncryptedChannelRejectsReplay())
	{
		std::cerr << "Encrypted KCP channel replay test failed.\n";
		return 1;
	}
	std::cout << "KCP channel tests passed.\n";
	return 0;
}
