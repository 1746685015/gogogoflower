/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify direction keys, AES-GCM authentication, and replay rejection.
 */

#include "remote/aead_codec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <vector>

namespace
{

struct RDSTestKeyPair
{
	remote::RDSAeadKeyMaterial server;
	remote::RDSAeadKeyMaterial client;
};

bool BuildTestKeys(RDSTestKeyPair *keys)
{
	if (keys == nullptr)
		return false;
	std::array<std::uint8_t, 32> sharedSecret{};
	std::array<std::uint8_t, 32> transcriptHash{};
	remote::RDSRelaySessionId sessionId{};
	remote::RDSUdpRouteId routeId{};
	for (std::size_t index = 0; index < sharedSecret.size(); ++index)
	{
		sharedSecret[index] = static_cast<std::uint8_t>(index + 1U);
		transcriptHash[index] = static_cast<std::uint8_t>(0xA0U + index);
	}
	for (std::size_t index = 0; index < sessionId.size(); ++index)
	{
		sessionId[index] = static_cast<std::uint8_t>(0x10U + index);
		routeId[index] = static_cast<std::uint8_t>(0x40U + index);
	}
	return remote::DeriveAeadKeyMaterial(
		sharedSecret.data(),
		sharedSecret.size(),
		transcriptHash.data(),
		transcriptHash.size(),
		sessionId,
		routeId,
		0x0102030405060708ULL,
		0x11223344U,
		remote::RDSDataEndpointRole::ServerDataEndpointRole,
		7,
		&keys->server) == remote::RDSAeadResult::SuccessAeadResult
		&& remote::DeriveAeadKeyMaterial(
			sharedSecret.data(),
			sharedSecret.size(),
			transcriptHash.data(),
			transcriptHash.size(),
			sessionId,
			routeId,
			0x0102030405060708ULL,
			0x11223344U,
			remote::RDSDataEndpointRole::ClientDataEndpointRole,
			7,
			&keys->client) == remote::RDSAeadResult::SuccessAeadResult;
}

remote::RDSUdpEnvelope TestEnvelope(std::uint64_t sequence)
{
	remote::RDSUdpEnvelope envelope;
	envelope.type = remote::RDSUdpPacketType::DataUdpPacketType;
	for (std::size_t index = 0; index < envelope.routeId.size(); ++index)
		envelope.routeId[index] = static_cast<std::uint8_t>(0x40U + index);
	envelope.generation = 0x0102030405060708ULL;
	envelope.sequence = sequence;
	envelope.payload = {0x10U, 0x20U, 0x30U, 0x40U, 0x50U};
	return envelope;
}

bool TestDirectionSeparation(const RDSTestKeyPair &keys)
{
	return keys.server.transmitKey() == keys.client.receiveKey()
		&& keys.server.receiveKey() == keys.client.transmitKey()
		&& keys.server.transmitNoncePrefix()
			== keys.client.receiveNoncePrefix()
		&& keys.server.receiveNoncePrefix()
			== keys.client.transmitNoncePrefix()
		&& keys.server.transmitKey() != keys.server.receiveKey();
}

bool TestRoundTripAndReplay(const RDSTestKeyPair &keys)
{
	remote::RDSAeadCodec server;
	remote::RDSAeadCodec client;
	if (server.init(keys.server) != remote::RDSAeadResult::SuccessAeadResult
		|| client.init(keys.client) != remote::RDSAeadResult::SuccessAeadResult)
		return false;

	const std::vector<std::uint8_t> expected = TestEnvelope(1).payload;
	remote::RDSUdpEnvelope protectedEnvelope = TestEnvelope(1);
	if (server.encrypt(&protectedEnvelope) != remote::RDSAeadResult::SuccessAeadResult
		|| protectedEnvelope.flags != 7
		|| protectedEnvelope.payload == expected
		|| protectedEnvelope.payload.size() != expected.size() + remote::AEAD_TAG_SIZE)
		return false;
	const remote::RDSUdpEnvelope replay = protectedEnvelope;
	if (client.decrypt(&protectedEnvelope) != remote::RDSAeadResult::SuccessAeadResult
		|| protectedEnvelope.flags != 0 || protectedEnvelope.payload != expected)
		return false;
	remote::RDSUdpEnvelope duplicate = replay;
	return client.decrypt(&duplicate)
		== remote::RDSAeadResult::ReplayRejectedAeadResult;
}

bool TestTamperAndEpoch(const RDSTestKeyPair &keys)
{
	remote::RDSAeadCodec server;
	remote::RDSAeadCodec client;
	if (server.init(keys.server) != remote::RDSAeadResult::SuccessAeadResult
		|| client.init(keys.client) != remote::RDSAeadResult::SuccessAeadResult)
		return false;

	remote::RDSUdpEnvelope packet = TestEnvelope(10);
	if (server.encrypt(&packet) != remote::RDSAeadResult::SuccessAeadResult)
		return false;
	remote::RDSUdpEnvelope tamperedPayload = packet;
	tamperedPayload.payload[0] ^= 1U;
	if (client.decrypt(&tamperedPayload)
		!= remote::RDSAeadResult::AuthenticationFailedAeadResult)
		return false;
	remote::RDSUdpEnvelope tamperedHeader = packet;
	tamperedHeader.routeId[0] ^= 1U;
	if (client.decrypt(&tamperedHeader)
		!= remote::RDSAeadResult::AuthenticationFailedAeadResult)
		return false;
	remote::RDSUdpEnvelope wrongEpoch = packet;
	wrongEpoch.flags = 8;
	return client.decrypt(&wrongEpoch)
		== remote::RDSAeadResult::WrongKeyEpochAeadResult;
}

bool TestOutOfOrderWindow(const RDSTestKeyPair &keys)
{
	remote::RDSAeadCodec server;
	remote::RDSAeadCodec client;
	if (server.init(keys.server) != remote::RDSAeadResult::SuccessAeadResult
		|| client.init(keys.client) != remote::RDSAeadResult::SuccessAeadResult)
		return false;

	remote::RDSUdpEnvelope sequence100 = TestEnvelope(100);
	remote::RDSUdpEnvelope sequence98 = TestEnvelope(98);
	remote::RDSUdpEnvelope sequence250 = TestEnvelope(250);
	remote::RDSUdpEnvelope sequence110 = TestEnvelope(110);
	if (server.encrypt(&sequence98) != remote::RDSAeadResult::SuccessAeadResult
		|| server.encrypt(&sequence100) != remote::RDSAeadResult::SuccessAeadResult
		|| server.encrypt(&sequence110) != remote::RDSAeadResult::SuccessAeadResult
		|| server.encrypt(&sequence250) != remote::RDSAeadResult::SuccessAeadResult)
		return false;
	if (client.decrypt(&sequence100) != remote::RDSAeadResult::SuccessAeadResult
		|| client.decrypt(&sequence98) != remote::RDSAeadResult::SuccessAeadResult
		|| client.decrypt(&sequence250) != remote::RDSAeadResult::SuccessAeadResult)
		return false;
	return client.decrypt(&sequence110)
		== remote::RDSAeadResult::ReplayRejectedAeadResult;
}

bool TestRejectsNonceReuse(const RDSTestKeyPair &keys)
{
	remote::RDSAeadCodec server;
	if (server.init(keys.server) != remote::RDSAeadResult::SuccessAeadResult)
		return false;
	remote::RDSUdpEnvelope first = TestEnvelope(50);
	remote::RDSUdpEnvelope duplicate = TestEnvelope(50);
	remote::RDSUdpEnvelope older = TestEnvelope(49);
	return server.encrypt(&first) == remote::RDSAeadResult::SuccessAeadResult
		&& server.encrypt(&duplicate)
			== remote::RDSAeadResult::NonceReuseRejectedAeadResult
		&& server.encrypt(&older)
			== remote::RDSAeadResult::NonceReuseRejectedAeadResult;
}

bool TestIndependentAesGcmVector()
{
	remote::RDSAeadKey transmitKey{};
	remote::RDSAeadKey receiveKey{};
	remote::RDSAeadNoncePrefix transmitNonce = {0xA0U, 0xA1U, 0xA2U, 0xA3U};
	remote::RDSAeadNoncePrefix receiveNonce = {0xB0U, 0xB1U, 0xB2U, 0xB3U};
	for (std::size_t index = 0; index < transmitKey.size(); ++index)
	{
		transmitKey[index] = static_cast<std::uint8_t>(index);
		receiveKey[index] = static_cast<std::uint8_t>(0x80U + index);
	}
	remote::RDSAeadKeyMaterial material;
	if (material.set(
		0x1234U,
		transmitKey,
		transmitNonce,
		receiveKey,
		receiveNonce) != remote::RDSAeadResult::SuccessAeadResult)
		return false;
	remote::RDSAeadCodec codec;
	if (codec.init(material) != remote::RDSAeadResult::SuccessAeadResult)
		return false;

	remote::RDSUdpEnvelope envelope;
	for (std::size_t index = 0; index < envelope.routeId.size(); ++index)
		envelope.routeId[index] = static_cast<std::uint8_t>(index);
	envelope.generation = 0x0102030405060708ULL;
	envelope.sequence = 0x1112131415161718ULL;
	envelope.payload = {0xDEU, 0xADU, 0xBEU, 0xEFU, 0x01U};
	const std::vector<std::uint8_t> expected = {
		0xDCU, 0x27U, 0x78U, 0x0CU, 0x7DU,
		0xB8U, 0xF3U, 0xF5U, 0xFDU, 0x5FU, 0x2BU, 0x36U, 0x9DU,
		0x8FU, 0xA5U, 0x91U, 0xE9U, 0x27U, 0x49U, 0xE2U, 0x77U
	};
	return codec.encrypt(&envelope) == remote::RDSAeadResult::SuccessAeadResult
		&& envelope.flags == 0x1234U && envelope.payload == expected;
}

} // namespace

int main()
{
	RDSTestKeyPair keys;
	if (!BuildTestKeys(&keys))
	{
		std::cerr << "AEAD key derivation failed.\n";
		return 1;
	}
	if (!TestDirectionSeparation(keys))
	{
		std::cerr << "AEAD direction separation failed.\n";
		return 2;
	}
	if (!TestRoundTripAndReplay(keys))
	{
		std::cerr << "AEAD round-trip or replay test failed.\n";
		return 3;
	}
	if (!TestTamperAndEpoch(keys))
	{
		std::cerr << "AEAD tamper or key-epoch test failed.\n";
		return 4;
	}
	if (!TestOutOfOrderWindow(keys))
	{
		std::cerr << "AEAD replay-window test failed.\n";
		return 5;
	}
	if (!TestRejectsNonceReuse(keys))
	{
		std::cerr << "AEAD nonce-reuse rejection test failed.\n";
		return 6;
	}
	if (!TestIndependentAesGcmVector())
	{
		std::cerr << "Independent AES-GCM vector test failed.\n";
		return 7;
	}
	std::cout << "AEAD codec tests passed.\n";
	return 0;
}
