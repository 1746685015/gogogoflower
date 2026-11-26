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

bool TestReceiveLossKeepsReorderedDatagrams()
{
	const auto offer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	remote::RDSAeadKeyMaterial senderKeys;
	remote::RDSAeadKeyMaterial receiverKeys;
	if (!BuildTestKeyPair(offer, &senderKeys, &receiverKeys))
		return false;
	remote::RDSAeadCodec sender;
	remote::RDSKcpChannel receiver(offer, 1000U, receiverKeys);
	if (sender.init(senderKeys) != remote::RDSAeadResult::SuccessAeadResult || !Activate(&receiver, offer))
		return false;
	std::vector<std::uint8_t> delayed;
	for (std::uint64_t sequence = 10; sequence <= 76; ++sequence)
	{
		if (sequence == 11)
			continue;
		remote::RDSUdpEnvelope data;
		data.type = remote::RDSUdpPacketType::DataUdpPacketType;
		data.sequence = sequence;
		data.routeId = offer.routeId;
		data.generation = offer.generation;
		data.payload.resize(24, 0);
		for (std::size_t index = 0; index < 4; ++index)
			data.payload[index] = static_cast<std::uint8_t>(offer.conversationId >> (8U * index));
		data.payload[4] = 82; // KCP ACK, with no application payload.
		std::vector<std::uint8_t> packet;
		if (sender.encrypt(&data) != remote::RDSAeadResult::SuccessAeadResult
			|| remote::EncodeUdpEnvelope(data, &packet) != remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		{
			return false;
		}
		if (sequence == 12)
		{
			delayed = std::move(packet);
			continue;
		}
		if (receiver.inputPacket(packet) != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
			return false;
		if (sequence == 13 && receiver.inputPacket(delayed) != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
			return false;
	}
	const auto metrics = receiver.metrics();
	return metrics.settledDatagrams == 3 && metrics.missingDatagrams == 1;
}

bool TestKeyRotationWithLostControlPackets()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	serverOffer.keyRotation = true;
	clientOffer.keyRotation = true;
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeyPair(serverOffer, &serverKeys, &clientKeys))
		return false;
	remote::RDSKcpConfiguration configuration;
	configuration.keyUpdateIntervalMilliseconds = 5000;
	remote::RDSKcpChannel server(serverOffer, 100, serverKeys, configuration);
	remote::RDSKcpChannel client(clientOffer, 500, clientKeys, configuration);
	if (!Activate(&server, serverOffer) || !Activate(&client, clientOffer))
		return false;
	bool droppedUpdate = false;
	bool droppedAck = false;
	auto forward = [&](remote::RDSKcpChannel *source, remote::RDSKcpChannel *destination)
	{
		std::vector<std::uint8_t> packet;
		while (source->takeOutputPacket(&packet))
		{
			remote::RDSUdpEnvelope envelope;
			if (remote::DecodeUdpEnvelope(packet, &envelope) != remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
				return false;
			if (envelope.type == remote::RDSUdpPacketType::KeyUpdateUdpPacketType && !droppedUpdate)
			{
				droppedUpdate = true;
				continue;
			}
			if (envelope.type == remote::RDSUdpPacketType::KeyUpdateAckUdpPacketType && !droppedAck)
			{
				droppedAck = true;
				continue;
			}
			if (destination->inputPacket(packet) != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
				return false;
		}
		return true;
	};
	std::vector<std::uint8_t> sent;
	std::vector<std::uint8_t> received;
	std::array<std::uint8_t, 1024> storage{};
	for (std::uint32_t now = 0; now <= 17000; now += 10)
	{
		if (now % 1000 == 0)
		{
			const std::array<std::uint8_t, 2> payload = {42, static_cast<std::uint8_t>(now / 1000)};
			if (server.write(payload.data(), payload.size()) != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
				return false;
			sent.insert(sent.end(), payload.begin(), payload.end());
		}
		if (server.update(now) != remote::RDSKcpChannelResult::SuccessKcpChannelResult || !forward(&server, &client)
			|| client.update(now) != remote::RDSKcpChannelResult::SuccessKcpChannelResult || !forward(&client, &server))
		{
			return false;
		}
		std::size_t count = 0;
		const auto read = client.read(storage.data(), storage.size(), &count);
		if (read == remote::RDSKcpChannelResult::SuccessKcpChannelResult)
			received.insert(received.end(), storage.begin(), storage.begin() + count);
		else if (read != remote::RDSKcpChannelResult::NoDataKcpChannelResult)
			return false;
	}
	return droppedUpdate && droppedAck && received == sent && server.metrics().transmitKeyEpoch >= 6
		&& client.metrics().receiveKeyEpoch == server.metrics().transmitKeyEpoch;
}

bool TestKeyRotationByteLimitAndTimeout()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	serverOffer.keyRotation = true;
	clientOffer.keyRotation = true;
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeyPair(serverOffer, &serverKeys, &clientKeys))
		return false;
	remote::RDSKcpConfiguration configuration;
	configuration.keyUpdateByteLimit = 1;
	remote::RDSKcpChannel server(serverOffer, 100, serverKeys, configuration);
	remote::RDSKcpChannel client(clientOffer, 500, clientKeys, configuration);
	remote::RDSKcpChannel isolated(serverOffer, 1000, serverKeys, configuration);
	if (!Activate(&server, serverOffer) || !Activate(&client, clientOffer) || !Activate(&isolated, serverOffer))
		return false;
	const std::array<std::uint8_t, 2> message = {1, 2};
	if (server.write(message.data(), message.size()) != remote::RDSKcpChannelResult::SuccessKcpChannelResult
		|| isolated.write(message.data(), message.size()) != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
	{
		return false;
	}
	std::uint64_t serverSequence = 99;
	std::uint64_t clientSequence = 499;
	std::size_t maximumPacket = 0;
	for (std::uint32_t now = 0; now < 200; now += 10)
	{
		if (server.update(now) != remote::RDSKcpChannelResult::SuccessKcpChannelResult
			|| !Forward(&server, &client, &serverSequence, &maximumPacket)
			|| client.update(now) != remote::RDSKcpChannelResult::SuccessKcpChannelResult
			|| !Forward(&client, &server, &clientSequence, &maximumPacket))
		{
			return false;
		}
		if (server.metrics().transmitKeyEpoch > 3)
			break;
	}
	if (server.metrics().transmitKeyEpoch != 4)
	{
		std::cerr << "Byte-limit epoch = " << server.metrics().transmitKeyEpoch << '\n';
		return false;
	}
	// Keep draining output while withholding every peer acknowledgement.
	for (std::uint32_t now = 0; now <= 15100; now += 10)
	{
		const auto result = isolated.update(now);
		if (result == remote::RDSKcpChannelResult::ProtocolErrorKcpChannelResult)
		{
			return now >= 15000 && isolated.state() == remote::RDSKcpChannelState::FailedKcpChannelState;
		}
		if (result != remote::RDSKcpChannelResult::SuccessKcpChannelResult)
			return false;
		std::vector<std::uint8_t> ignored;
		while (isolated.takeOutputPacket(&ignored))
		{
		}
	}
	return false;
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
	if (!TestReceiveLossKeepsReorderedDatagrams())
	{
		std::cerr << "KCP loss sampling counted a reordered datagram as missing.\n";
		return 1;
	}
	if (!TestKeyRotationWithLostControlPackets())
	{
		std::cerr << "KCP key rotation with loss failed.\n";
		return 1;
	}
	if (!TestKeyRotationByteLimitAndTimeout())
	{
		std::cerr << "KCP key rotation byte limit or timeout failed.\n";
		return 1;
	}
	std::cout << "KCP channel tests passed.\n";
	return 0;
}
