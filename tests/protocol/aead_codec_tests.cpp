/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify direction keys, AES-GCM authentication, and replay rejection.
 */

#include "remote/aead_codec.h"
#include "remote/rotating_aead_codec.h"

#include <algorithm>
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

bool TestRotationTransition(const RDSTestKeyPair &keys)
{
	remote::RDSRotatingAeadCodec server;
	remote::RDSRotatingAeadCodec client;
	const auto fixture = TestEnvelope(1);
	if (server.init(keys.server, fixture.routeId, fixture.generation) != remote::RDSAeadResult::SuccessAeadResult
		|| client.init(keys.client, fixture.routeId, fixture.generation) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto first = TestEnvelope(1);
	auto late = TestEnvelope(2);
	auto expired = TestEnvelope(3);
	if (server.encrypt(&first) != remote::RDSAeadResult::SuccessAeadResult
		|| server.encrypt(&late) != remote::RDSAeadResult::SuccessAeadResult
		|| server.encrypt(&expired) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto replay = first;
	if (client.decrypt(&first, 1) != remote::RDSAeadResult::SuccessAeadResult
		|| server.advanceTransmitEpoch(9) != remote::RDSAeadResult::WrongKeyEpochAeadResult
		|| server.advanceTransmitEpoch(8) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto next = TestEnvelope(4);
	if (server.encrypt(&next) != remote::RDSAeadResult::SuccessAeadResult || next.flags != 8
		|| client.decrypt(&next, 2) != remote::RDSAeadResult::WrongKeyEpochAeadResult
		|| client.prepareReceiveEpoch(8) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto forged = next;
	forged.payload.back() ^= 1;
	if (client.decrypt(&forged, 3) != remote::RDSAeadResult::AuthenticationFailedAeadResult
		|| client.receiveEpoch() != 7 || client.decrypt(&next, 4) != remote::RDSAeadResult::SuccessAeadResult
		|| client.receiveEpoch() != 8 || client.decrypt(&replay, 5) != remote::RDSAeadResult::ReplayRejectedAeadResult
		|| client.decrypt(&late, 100) != remote::RDSAeadResult::SuccessAeadResult
		|| client.prepareReceiveEpoch(9) != remote::RDSAeadResult::WrongKeyEpochAeadResult
		|| client.decrypt(&expired, 3004) != remote::RDSAeadResult::WrongKeyEpochAeadResult
		|| client.prepareReceiveEpoch(9) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto reused = TestEnvelope(3);
	return server.encrypt(&reused) == remote::RDSAeadResult::NonceReuseRejectedAeadResult;
}

bool TestIndependentRotationVector()
{
	remote::RDSAeadKey key{};
	for (std::size_t index = 0; index < key.size(); ++index)
		key[index] = static_cast<std::uint8_t>(index);
	remote::RDSAeadKeyMaterial material;
	material.set(0x1234, key, {0xA0, 0xA1, 0xA2, 0xA3}, {}, {});
	remote::RDSUdpEnvelope envelope;
	for (std::size_t index = 0; index < envelope.routeId.size(); ++index)
		envelope.routeId[index] = static_cast<std::uint8_t>(index);
	envelope.generation = 0x0102030405060708ULL;
	envelope.sequence = 0x1112131415161718ULL;
	envelope.payload = {0xDE, 0xAD, 0xBE, 0xEF, 0x01};
	const std::vector<std::uint8_t> expected = {0xFE, 0xD0, 0x84, 0xAF, 0xE6, 0xAE, 0x37,
		0x87, 0x1A, 0x45, 0xDB, 0xBC, 0xE0, 0xA9, 0x58, 0xC9, 0x41, 0x8A, 0x69, 0x5B, 0x28};
	remote::RDSRotatingAeadCodec codec;
	return codec.init(material, envelope.routeId, envelope.generation) == remote::RDSAeadResult::SuccessAeadResult
		&& codec.advanceTransmitEpoch(0x1235) == remote::RDSAeadResult::SuccessAeadResult
		&& codec.encrypt(&envelope) == remote::RDSAeadResult::SuccessAeadResult
		&& envelope.flags == 0x1235 && envelope.payload == expected;
}

bool TestChannelAeadFileSessionEncryption(const RDSTestKeyPair &keys)
{
	remote::RDSChannelAead server;
	remote::RDSChannelAead client;
	if (server.init(keys.server) != remote::RDSAeadResult::SuccessAeadResult
		|| client.init(keys.client) != remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	remote::RDSRelaySessionId sessionId{};
	sessionId[0] = 0x42U;
	sessionId[15] = 0x99U;

	// 1. Secret file chunk must not appear in plaintext on the wire and round-trips cleanly.
	const std::string secret = "TOP-SECRET-FILE-PAYLOAD-9382-DO-NOT-LEAK";
	const std::vector<std::uint8_t> plaintext(secret.begin(), secret.end());
	std::vector<std::uint8_t> ciphertext;
	std::vector<std::uint8_t> decrypted;
	if (server.encrypt(sessionId, remote::RDSRelayMessageType::FileChunkRelayMessageType, 7, plaintext, &ciphertext)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| ciphertext.size() != plaintext.size() + remote::CHANNEL_AEAD_OVERHEAD_SIZE
		|| std::search(ciphertext.begin(), ciphertext.end(), plaintext.begin(), plaintext.end()) != ciphertext.end()
		|| client.decrypt(sessionId, remote::RDSRelayMessageType::FileChunkRelayMessageType, 7, ciphertext, &decrypted)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| decrypted != plaintext)
	{
		return false;
	}

	// 2. Replay of the same ciphertext must be rejected.
	if (client.decrypt(sessionId, remote::RDSRelayMessageType::FileChunkRelayMessageType, 7, ciphertext, &decrypted)
		!= remote::RDSAeadResult::ReplayRejectedAeadResult)
	{
		return false;
	}

	// 3. Empty payload (e.g. FileFinish) must encrypt and decrypt cleanly.
	std::vector<std::uint8_t> emptyCiphertext;
	std::vector<std::uint8_t> emptyPlaintext(1, 0xFFU);
	if (client.encrypt(sessionId, remote::RDSRelayMessageType::FileFinishRelayMessageType, 9, {}, &emptyCiphertext)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| emptyCiphertext.size() != remote::CHANNEL_AEAD_OVERHEAD_SIZE
		|| server.decrypt(sessionId, remote::RDSRelayMessageType::FileFinishRelayMessageType, 9, emptyCiphertext, &emptyPlaintext)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| !emptyPlaintext.empty())
	{
		return false;
	}

	// 4. Tampered tag, wrong messageType, wrong requestId, or wrong sessionId must fail authentication.
	std::vector<std::uint8_t> nextCipher;
	if (server.encrypt(sessionId, remote::RDSRelayMessageType::FileOfferRelayMessageType, 11, plaintext, &nextCipher)
		!= remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	auto tampered = nextCipher;
	tampered.back() ^= 1U;
	remote::RDSRelaySessionId otherSession = sessionId;
	otherSession[1] ^= 1U;
	if (client.decrypt(sessionId, remote::RDSRelayMessageType::FileOfferRelayMessageType, 11, tampered, &decrypted)
			!= remote::RDSAeadResult::AuthenticationFailedAeadResult
		|| client.decrypt(sessionId, remote::RDSRelayMessageType::FileChunkRelayMessageType, 11, nextCipher, &decrypted)
			!= remote::RDSAeadResult::AuthenticationFailedAeadResult
		|| client.decrypt(sessionId, remote::RDSRelayMessageType::FileOfferRelayMessageType, 12, nextCipher, &decrypted)
			!= remote::RDSAeadResult::AuthenticationFailedAeadResult
		|| client.decrypt(otherSession, remote::RDSRelayMessageType::FileOfferRelayMessageType, 11, nextCipher, &decrypted)
			!= remote::RDSAeadResult::AuthenticationFailedAeadResult
		|| client.decrypt(sessionId, remote::RDSRelayMessageType::FileOfferRelayMessageType, 11, nextCipher, &decrypted)
			!= remote::RDSAeadResult::SuccessAeadResult)
	{
		return false;
	}
	return true;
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
	if (!TestRotationTransition(keys) || !TestIndependentRotationVector())
	{
		std::cerr << "AEAD epoch rotation test failed.\n";
		return 8;
	}
	if (!TestChannelAeadFileSessionEncryption(keys))
	{
		std::cerr << "Channel AEAD file-session E2EE test failed.\n";
		return 9;
	}
	std::cout << "AEAD codec tests passed.\n";
	return 0;
}
