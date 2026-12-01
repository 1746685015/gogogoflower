/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify committed ECDH, manual authentication, and confirmation MACs.
 */

#include "remote/key_exchange.h"

#include "remote/crypto_hash.h"
#include "remote/hkdf_sha256.h"
#include "remote/spake2_p256.h"
#include "remote/udp_envelope.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
		offer.routeId[index] = static_cast<std::uint8_t>(0x20U + index);
	for (std::size_t index = 0; index < offer.bindingKey.size(); ++index)
		offer.bindingKey[index] = static_cast<std::uint8_t>(
			(role == remote::RDSDataEndpointRole::ServerDataEndpointRole
				? 0x40U
				: 0x80U) + index);
	return offer;
}

remote::RDSRelaySessionId TestSessionId()
{
	remote::RDSRelaySessionId sessionId{};
	for (std::size_t index = 0; index < sessionId.size(); ++index)
		sessionId[index] = static_cast<std::uint8_t>(index + 1U);
	return sessionId;
}

void AppendUint16(std::uint16_t value, std::vector<std::uint8_t> *output)
{
	output->push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
	output->push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void AppendUint32(std::uint32_t value, std::vector<std::uint8_t> *output)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		output->push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
	}
}

void AppendUint64(std::uint64_t value, std::vector<std::uint8_t> *output)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		output->push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
	}
}

bool ReplaceCommitment(
	const remote::RDSRelaySessionId &sessionId,
	const remote::RDSDataOffer &offer,
	std::uint16_t keyEpoch,
	const std::vector<std::uint8_t> &reveal,
	std::vector<std::uint8_t> *commit)
{
	constexpr std::array<std::uint8_t, 26> label = {
		'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
		'k', 'e', 'y', '-', 'c', 'o', 'm', 'm', 'i', 't', '-', 'v', '2'
	};
	if (commit == nullptr || commit->size() != 40U)
		return false;
	std::vector<std::uint8_t> input(label.begin(), label.end());
	input.push_back(remote::DATA_OFFER_VERSION);
	input.push_back(remote::UDP_ENVELOPE_VERSION);
	AppendUint16(remote::RELAY_PROTOCOL_VERSION, &input);
	AppendUint16(offer.maximumDatagram, &input);
	input.insert(input.end(), sessionId.begin(), sessionId.end());
	input.insert(input.end(), offer.routeId.begin(), offer.routeId.end());
	AppendUint64(offer.generation, &input);
	AppendUint32(offer.conversationId, &input);
	AppendUint16(keyEpoch, &input);
	input.insert(input.end(), reveal.begin(), reveal.end());
	remote::RDSSha256Digest digest{};
	if (remote::ComputeSha256(input.data(), input.size(), &digest)
		!= remote::RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		return false;
	}
	std::copy(digest.begin(), digest.end(), commit->begin() + 8);
	return true;
}

struct RDSExchangeMessages
{
	std::vector<std::uint8_t> serverCommit;
	std::vector<std::uint8_t> clientCommit;
	std::vector<std::uint8_t> serverReveal;
	std::vector<std::uint8_t> clientReveal;
};

bool ReachAuthenticationCodes(
	remote::RDSKeyExchange *server,
	remote::RDSKeyExchange *client,
	RDSExchangeMessages *messages,
	std::wstring *serverCode,
	std::wstring *clientCode)
{
	if (server == nullptr || client == nullptr || messages == nullptr
		|| serverCode == nullptr || clientCode == nullptr)
		return false;
	const remote::RDSRelaySessionId sessionId = TestSessionId();
	return server->initialize(
		sessionId,
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole),
		1,
		&messages->serverCommit)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client->initialize(
			sessionId,
			TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole),
			1,
			&messages->clientCommit)
				== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& server->receiveCommit(messages->clientCommit, &messages->serverReveal)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client->receiveCommit(messages->serverCommit, &messages->clientReveal)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& server->receiveReveal(messages->clientReveal, serverCode)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client->receiveReveal(messages->serverReveal, clientCode)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

bool TestSuccessfulExchange()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	RDSExchangeMessages messages;
	std::wstring serverCode;
	std::wstring clientCode;
	if (!ReachAuthenticationCodes(
		&server,
		&client,
		&messages,
		&serverCode,
		&clientCode)
		|| serverCode.size() != 6U || serverCode != clientCode)
		return false;
	std::wstring serverPeerFingerprint;
	std::wstring clientPeerFingerprint;
	if (server.peerIdentityFingerprint(&serverPeerFingerprint)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.peerIdentityFingerprint(&clientPeerFingerprint)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| serverPeerFingerprint.size() != 64U
		|| clientPeerFingerprint.size() != 64U)
	{
		return false;
	}

	std::vector<std::uint8_t> serverConfirmation;
	std::vector<std::uint8_t> clientConfirmation;
	if (server.confirmAuthenticationCode(true, &serverConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.confirmAuthenticationCode(true, &clientConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| server.receiveConfirmation(clientConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.receiveConfirmation(serverConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| server.state() != remote::RDSKeyExchangeState::ReadyKeyExchangeState
		|| client.state() != remote::RDSKeyExchangeState::ReadyKeyExchangeState)
		return false;

	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	return server.takeKeyMaterial(&serverKeys)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client.takeKeyMaterial(&clientKeys)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& serverKeys.transmitKey() == clientKeys.receiveKey()
		&& serverKeys.receiveKey() == clientKeys.transmitKey()
		&& serverKeys.transmitNoncePrefix()
			== clientKeys.receiveNoncePrefix()
		&& serverKeys.receiveNoncePrefix()
			== clientKeys.transmitNoncePrefix();
}

bool TestPeerConfirmationBeforeLocalApproval()
{
	for (bool serverFirst : {true, false})
	{
		remote::RDSKeyExchange server;
		remote::RDSKeyExchange client;
		RDSExchangeMessages messages;
		std::wstring serverCode;
		std::wstring clientCode;
		if (!ReachAuthenticationCodes(&server, &client, &messages, &serverCode, &clientCode))
			return false;
		remote::RDSKeyExchange &first = serverFirst ? server : client;
		remote::RDSKeyExchange &second = serverFirst ? client : server;
		std::vector<std::uint8_t> firstConfirmation;
		std::vector<std::uint8_t> secondConfirmation;
		if (first.confirmAuthenticationCode(true, &firstConfirmation)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| second.receiveConfirmation(firstConfirmation)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| second.state() != remote::RDSKeyExchangeState::WaitingForUserConfirmationKeyExchangeState
			|| second.confirmAuthenticationCode(true, &secondConfirmation)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| second.state() != remote::RDSKeyExchangeState::ReadyKeyExchangeState
			|| first.receiveConfirmation(secondConfirmation)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| first.state() != remote::RDSKeyExchangeState::ReadyKeyExchangeState)
		{
			return false;
		}
	}
	return true;
}

bool TestCommitmentRejectsChangedReveal()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	const remote::RDSRelaySessionId sessionId = TestSessionId();
	std::vector<std::uint8_t> serverCommit;
	std::vector<std::uint8_t> clientCommit;
	std::vector<std::uint8_t> serverReveal;
	std::vector<std::uint8_t> clientReveal;
	if (server.initialize(
		sessionId,
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole),
		1,
		&serverCommit) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.initialize(
			sessionId,
			TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole),
			1,
			&clientCommit) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| server.receiveCommit(clientCommit, &serverReveal)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.receiveCommit(serverCommit, &clientReveal)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return false;
	clientReveal.back() ^= 1U;
	std::wstring code;
	return server.receiveReveal(clientReveal, &code)
		== remote::RDSKeyExchangeResult::CommitmentMismatchKeyExchangeResult
		&& server.state() == remote::RDSKeyExchangeState::FailedKeyExchangeState;
}

bool TestRejectsForgedConfirmation()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	RDSExchangeMessages messages;
	std::wstring serverCode;
	std::wstring clientCode;
	if (!ReachAuthenticationCodes(
		&server,
		&client,
		&messages,
		&serverCode,
		&clientCode))
		return false;
	std::vector<std::uint8_t> serverConfirmation;
	std::vector<std::uint8_t> clientConfirmation;
	if (server.confirmAuthenticationCode(true, &serverConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.confirmAuthenticationCode(true, &clientConfirmation)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return false;
	clientConfirmation.back() ^= 1U;
	return server.receiveConfirmation(clientConfirmation)
		== remote::RDSKeyExchangeResult::AuthenticationFailedKeyExchangeResult
		&& server.state() == remote::RDSKeyExchangeState::FailedKeyExchangeState;
}

bool TestRejectsRecommittedIdentitySubstitution()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	const remote::RDSRelaySessionId sessionId = TestSessionId();
	const remote::RDSDataOffer serverOffer = TestOffer(
		remote::RDSDataEndpointRole::ServerDataEndpointRole);
	const remote::RDSDataOffer clientOffer = TestOffer(
		remote::RDSDataEndpointRole::ClientDataEndpointRole);
	std::vector<std::uint8_t> serverCommit;
	std::vector<std::uint8_t> clientCommit;
	std::vector<std::uint8_t> serverReveal;
	std::vector<std::uint8_t> clientReveal;
	if (server.initialize(sessionId, serverOffer, 1, &serverCommit)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.initialize(sessionId, clientOffer, 1, &clientCommit)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| client.receiveCommit(serverCommit, &clientReveal)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		|| clientReveal.size() <= 105U)
	{
		return false;
	}
	clientReveal[105] ^= 1U;
	if (!ReplaceCommitment(sessionId, clientOffer, 1, clientReveal, &clientCommit)
		|| server.receiveCommit(clientCommit, &serverReveal)
			!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		return false;
	}
	std::wstring authenticationCode;
	return server.receiveReveal(clientReveal, &authenticationCode)
		== remote::RDSKeyExchangeResult::IdentityAuthenticationFailedKeyExchangeResult;
}

bool TestUserRejection()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	RDSExchangeMessages messages;
	std::wstring serverCode;
	std::wstring clientCode;
	if (!ReachAuthenticationCodes(
		&server,
		&client,
		&messages,
		&serverCode,
		&clientCode))
		return false;
	std::vector<std::uint8_t> confirmation;
	return server.confirmAuthenticationCode(false, &confirmation)
		== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& confirmation.empty()
		&& server.state() == remote::RDSKeyExchangeState::RejectedKeyExchangeState;
}

bool TestRotationFeatureBoundToCommitment()
{
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	serverOffer.keyRotation = true;
	std::vector<std::uint8_t> serverCommit;
	std::vector<std::uint8_t> clientCommit;
	std::vector<std::uint8_t> serverReveal;
	std::vector<std::uint8_t> clientReveal;
	std::wstring authenticationCode;
	return server.initialize(TestSessionId(), serverOffer, 1, &serverCommit)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client.initialize(TestSessionId(), clientOffer, 1, &clientCommit)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& server.receiveCommit(clientCommit, &serverReveal) == remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& client.receiveCommit(serverCommit, &clientReveal) == remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& server.receiveReveal(clientReveal, &authenticationCode)
			== remote::RDSKeyExchangeResult::CommitmentMismatchKeyExchangeResult;
}

bool TestDeviceAccessBinding(bool matching)
{
	using Result = remote::RDSKeyExchangeResult;
	remote::RDSSha256Digest serverBinding{};
	remote::RDSSha256Digest clientBinding{};
	serverBinding[0] = 1;
	clientBinding[0] = matching ? 1 : 2;
	remote::RDSKeyExchange server;
	remote::RDSKeyExchange client;
	RDSExchangeMessages messages;
	std::wstring serverCode;
	std::wstring clientCode;
	std::vector<std::uint8_t> clientConfirmation;

	if (server.initializeWithAccessBinding(TestSessionId(),
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 1, serverBinding, &messages.serverCommit)
			!= Result::SuccessKeyExchangeResult
		|| client.initializeWithAccessBinding(TestSessionId(),
			TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole), 1, clientBinding, &messages.clientCommit)
			!= Result::SuccessKeyExchangeResult
		|| server.receiveCommit(messages.clientCommit, &messages.serverReveal) != Result::SuccessKeyExchangeResult
		|| client.receiveCommit(messages.serverCommit, &messages.clientReveal) != Result::SuccessKeyExchangeResult
		|| server.receiveReveal(messages.clientReveal, &serverCode) != Result::SuccessKeyExchangeResult
		|| client.receiveReveal(messages.serverReveal, &clientCode) != Result::SuccessKeyExchangeResult
		|| client.confirmAuthenticationCode(true, &clientConfirmation) != Result::SuccessKeyExchangeResult)
	{
		return false;
	}
	const Result result = server.receiveConfirmation(clientConfirmation);
	if (!matching)
		return result == Result::AuthenticationFailedKeyExchangeResult
			&& server.state() != remote::RDSKeyExchangeState::ReadyKeyExchangeState;
	std::vector<std::uint8_t> serverConfirmation;
	return result == Result::SuccessKeyExchangeResult
		&& server.confirmAuthenticationCode(true, &serverConfirmation) == Result::SuccessKeyExchangeResult
		&& client.receiveConfirmation(serverConfirmation) == Result::SuccessKeyExchangeResult
		&& server.state() == remote::RDSKeyExchangeState::ReadyKeyExchangeState
		&& client.state() == remote::RDSKeyExchangeState::ReadyKeyExchangeState;
}

bool TestSpake2PrimitivesAndFileSession()
{
	remote::RDSSpake2Point m{};
	remote::RDSSpake2Point n{};
	if (!remote::GetSpake2Generators(&m, &n))
		return false;
	// Verify RFC 9382 Section 4 P-256 M (even Y, prefix 0x02) and N (odd Y, prefix 0x03) X coordinates.
	if (m[0] != 0x04U || m[1] != 0x88U || m[2] != 0x6eU || m[32] != 0x2fU || (m[64] & 1U) != 0U)
		return false;
	if (n[0] != 0x04U || n[1] != 0xd8U || n[2] != 0xbbU || n[32] != 0x49U || (n[64] & 1U) != 1U)
		return false;

	remote::RDSSha256Digest secretA{};
	remote::RDSSha256Digest secretB{};
	secretA[0] = 0x42U;
	secretB[0] = 0x43U;
	remote::RDSSpake2Scalar wA{};
	remote::RDSSpake2Scalar wB{};
	if (!remote::DeriveSpake2PasswordScalar(secretA, &wA)
		|| !remote::DeriveSpake2PasswordScalar(secretB, &wB)
		|| wA == wB)
	{
		return false;
	}
	remote::RDSSpake2Scalar x{};
	remote::RDSSpake2Scalar y{};
	remote::RDSSpake2Point pA{};
	remote::RDSSpake2Point pB{};
	if (!remote::GenerateSpake2Share(remote::RDSSpake2Role::ClientSpake2Role, wA, &x, &pA)
		|| !remote::GenerateSpake2Share(remote::RDSSpake2Role::ServerSpake2Role, wA, &y, &pB))
	{
		return false;
	}
	remote::RDSSpake2Point zClient{};
	remote::RDSSpake2Point zServer{};
	if (!remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ClientSpake2Role, x, wA, pB, &zClient)
		|| !remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ServerSpake2Role, y, wA, pA, &zServer)
		|| zClient != zServer)
	{
		return false;
	}
	remote::RDSSpake2Point zWrong{};
	if (!remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ServerSpake2Role, y, wB, pA, &zWrong)
		|| zWrong == zClient)
	{
		return false;
	}
	// Reject off-curve points.
	remote::RDSSpake2Point invalidPoint = pA;
	invalidPoint[64] ^= 1U;
	if (remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ServerSpake2Role, y, wA, invalidPoint, &zWrong))
		return false;

	// Verify file-only SPAKE2 key exchange succeeds with matching secret and fails with mismatched secret.
	for (bool matching : {true, false})
	{
		using Result = remote::RDSKeyExchangeResult;
		remote::RDSKeyExchange server;
		remote::RDSKeyExchange client;
		std::vector<std::uint8_t> serverCommit;
		std::vector<std::uint8_t> clientCommit;
		std::vector<std::uint8_t> serverReveal;
		std::vector<std::uint8_t> clientReveal;
		std::wstring serverCode;
		std::wstring clientCode;
		std::vector<std::uint8_t> clientConfirm;
		if (server.initializeFileSession(TestSessionId(), remote::RDSDataEndpointRole::ServerDataEndpointRole,
			secretA, &serverCommit) != Result::SuccessKeyExchangeResult
			|| client.initializeFileSession(TestSessionId(), remote::RDSDataEndpointRole::ClientDataEndpointRole,
				matching ? secretA : secretB, &clientCommit) != Result::SuccessKeyExchangeResult
			|| server.receiveCommit(clientCommit, &serverReveal) != Result::SuccessKeyExchangeResult
			|| client.receiveCommit(serverCommit, &clientReveal) != Result::SuccessKeyExchangeResult
			|| server.receiveReveal(clientReveal, &serverCode) != Result::SuccessKeyExchangeResult
			|| client.receiveReveal(serverReveal, &clientCode) != Result::SuccessKeyExchangeResult
			|| client.confirmAuthenticationCode(true, &clientConfirm) != Result::SuccessKeyExchangeResult)
		{
			return false;
		}
		const Result verify = server.receiveConfirmation(clientConfirm);
		if (matching != (verify == Result::SuccessKeyExchangeResult))
			return false;
	}
	return true;
}

bool TestRfc9382FullKeyScheduleAndUpgradeCompatibility()
{
	// 1. Independently verify RFC 9382 Section 3.3 / 3.4 / 4 key schedule:
	//    TT = len(A)||A || len(B)||B || len(pA)||pA || len(pB)||pB || len(K)||K || len(w)||w
	//    Ke || Ka = SHA-256(TT)
	//    KcA || KcB = HKDF-SHA256(salt=nil, IKM=Ka, info="ConfirmationKeys"||AAD, L=32)
	//    cA = HMAC-SHA256(KcA, TT), cB = HMAC-SHA256(KcB, TT)
	const std::vector<std::uint8_t> idA = {'c', 'l', 'i', 'e', 'n', 't'};
	const std::vector<std::uint8_t> idB = {'s', 'e', 'r', 'v', 'e', 'r'};
	const std::vector<std::uint8_t> aad = {'c', 't', 'x', '-', '1'};
	remote::RDSSha256Digest secret{};
	secret[0] = 0x5aU;
	remote::RDSSpake2Scalar w{};
	remote::RDSSpake2Scalar x{};
	remote::RDSSpake2Scalar y{};
	remote::RDSSpake2Point pA{};
	remote::RDSSpake2Point pB{};
	remote::RDSSpake2Point K{};
	if (!remote::DeriveSpake2PasswordScalar(secret, &w)
		|| !remote::GenerateSpake2Share(remote::RDSSpake2Role::ClientSpake2Role, w, &x, &pA)
		|| !remote::GenerateSpake2Share(remote::RDSSpake2Role::ServerSpake2Role, w, &y, &pB)
		|| !remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ClientSpake2Role, x, w, pB, &K))
	{
		return false;
	}
	remote::RDSSpake2KeySchedule schedule{};
	if (!remote::DeriveSpake2KeySchedule(
		idA.data(), idA.size(), idB.data(), idB.size(), pA, pB, K, w, aad.data(), aad.size(), &schedule))
	{
		return false;
	}

	auto appendLenPrefixed = [](const std::uint8_t *ptr, std::size_t len, std::vector<std::uint8_t> *out) {
		const std::uint64_t n = static_cast<std::uint64_t>(len);
		for (int i = 0; i < 8; ++i)
			out->push_back(static_cast<std::uint8_t>((n >> (i * 8)) & 0xffU));
		out->insert(out->end(), ptr, ptr + len);
	};
	std::vector<std::uint8_t> tt;
	appendLenPrefixed(idA.data(), idA.size(), &tt);
	appendLenPrefixed(idB.data(), idB.size(), &tt);
	appendLenPrefixed(pA.data(), pA.size(), &tt);
	appendLenPrefixed(pB.data(), pB.size(), &tt);
	appendLenPrefixed(K.data(), K.size(), &tt);
	appendLenPrefixed(w.data(), w.size(), &tt);

	remote::RDSSha256Digest expectedTtHash{};
	if (remote::ComputeSha256(tt.data(), tt.size(), &expectedTtHash)
		!= remote::RDSCryptoHashResult::SuccessCryptoHashResult
		|| expectedTtHash != schedule.transcriptDigest
		|| !std::equal(expectedTtHash.begin(), expectedTtHash.begin() + 16, schedule.encryptionKey.begin())
		|| !std::equal(expectedTtHash.begin() + 16, expectedTtHash.end(), schedule.confirmationRootKey.begin()))
	{
		return false;
	}
	std::vector<std::uint8_t> confirmInfo = {'C','o','n','f','i','r','m','a','t','i','o','n','K','e','y','s'};
	confirmInfo.insert(confirmInfo.end(), aad.begin(), aad.end());
	std::array<std::uint8_t, 32> expectedKc{};
	if (remote::DeriveHkdfSha256(
		schedule.confirmationRootKey.data(), schedule.confirmationRootKey.size(),
		nullptr, 0, confirmInfo.data(), confirmInfo.size(), expectedKc.data(), expectedKc.size())
		!= remote::RDSHkdfResult::SuccessHkdfResult
		|| !std::equal(expectedKc.begin(), expectedKc.begin() + 16, schedule.clientConfirmKey.begin())
		|| !std::equal(expectedKc.begin() + 16, expectedKc.end(), schedule.serverConfirmKey.begin())
		|| schedule.clientConfirmKey == schedule.serverConfirmKey)
	{
		return false;
	}
	remote::RDSSha256Digest expectedCa{};
	remote::RDSSha256Digest expectedCb{};
	if (remote::ComputeHmacSha256(schedule.clientConfirmKey.data(), schedule.clientConfirmKey.size(), tt.data(), tt.size(), &expectedCa)
			!= remote::RDSCryptoHashResult::SuccessCryptoHashResult
		|| remote::ComputeHmacSha256(schedule.serverConfirmKey.data(), schedule.serverConfirmKey.size(), tt.data(), tt.size(), &expectedCb)
			!= remote::RDSCryptoHashResult::SuccessCryptoHashResult
		|| expectedCa != schedule.clientConfirmation
		|| expectedCb != schedule.serverConfirmation
		|| expectedCa == expectedCb)
	{
		return false;
	}

	// Mutating AAD must change confirmation keys and MACs.
	const std::vector<std::uint8_t> aad2 = {'c', 't', 'x', '-', '2'};
	remote::RDSSpake2KeySchedule schedule2{};
	if (!remote::DeriveSpake2KeySchedule(
		idA.data(), idA.size(), idB.data(), idB.size(), pA, pB, K, w, aad2.data(), aad2.size(), &schedule2)
		|| schedule2.clientConfirmation == schedule.clientConfirmation
		|| schedule2.serverConfirmation == schedule.serverConfirmation)
	{
		return false;
	}

	// 2. Version mismatch (v2 RKC2 and legacy v3 RKC3 vs v4 RKC4) must report IncompatibleVersionKeyExchangeResult.
	{
		remote::RDSKeyExchange v4Server;
		remote::RDSKeyExchange v2Client;
		std::vector<std::uint8_t> v4Commit;
		std::vector<std::uint8_t> v2Commit;
		std::vector<std::uint8_t> reveal;
		if (v4Server.initializeWithAccessBinding(
			TestSessionId(), TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 1, secret, &v4Commit)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| v2Client.initialize(
				TestSessionId(), TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole), 1, &v2Commit)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| v4Commit.size() != 40U || v4Commit[0] != 'R' || v4Commit[1] != 'K' || v4Commit[2] != 'C' || v4Commit[3] != '4' || v4Commit[4] != 4
			|| v4Server.receiveCommit(v2Commit, &reveal)
				!= remote::RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult
			|| v2Client.receiveCommit(v4Commit, &reveal)
				!= remote::RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult)
		{
			return false;
		}
		// Simulate previous v3 (RKC3, version 3) client commit sent to v4 server.
		remote::RDSKeyExchange v4ServerForV3;
		std::vector<std::uint8_t> v4Commit2;
		std::vector<std::uint8_t> legacyV3Commit = v2Commit;
		legacyV3Commit[3] = '3';
		legacyV3Commit[4] = 3;
		if (v4ServerForV3.initializeWithAccessBinding(
			TestSessionId(), TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 1, secret, &v4Commit2)
				!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
			|| v4ServerForV3.receiveCommit(legacyV3Commit, &reveal)
				!= remote::RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult)
		{
			return false;
		}
	}

	// 3. Official RFC 9382 Appendix B fixed P256-SHA256-HKDF-HMAC test vectors (shares, K, Ke, Ka, KcA, KcB, cA, cB).
	auto decodeHex = [](const char *hexText, std::uint8_t *out, std::size_t expectedBytes) -> bool {
		if (std::strlen(hexText) != expectedBytes * 2U)
			return false;
		auto nibble = [](char c) -> int {
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		};
		for (std::size_t i = 0; i < expectedBytes; ++i)
		{
			const int hi = nibble(hexText[i * 2U]);
			const int lo = nibble(hexText[i * 2U + 1U]);
			if (hi < 0 || lo < 0)
				return false;
			out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
		}
		return true;
	};
	struct Rfc9382Vector
	{
		const char *idA;
		const char *idB;
		const char *wHex;
		const char *xHex;
		const char *yHex;
		const char *pAHex;
		const char *pBHex;
		const char *kHex;
		const char *keHex;
		const char *kaHex;
		const char *kcAHex;
		const char *kcBHex;
		const char *cAHex;
		const char *cBHex;
	};
	const std::array<Rfc9382Vector, 2> vectors = {{
		{
			"server", "client",
			"2ee57912099d31560b3a44b1184b9b4866e904c49d12ac5042c97dca461b1a5f",
			"43dd0fd7215bdcb482879fca3220c6a968e66d70b1356cac18bb26c84a78d729",
			"dcb60106f276b02606d8ef0a328c02e4b629f84f89786af5befb0bc75b6e66be",
			"04a56fa807caaa53a4d28dbb9853b9815c61a411118a6fe516a8798434751470f9010153ac33d0d5f2047ffdb1a3e42c9b4e6be662766e1eeb4116988ede5f912c",
			"0406557e482bd03097ad0cbaa5df82115460d951e3451962f1eaf4367a420676d09857ccbc522686c83d1852abfa8ed6e4a1155cf8f1543ceca528afb591a1e0b7",
			"0412af7e89717850671913e6b469ace67bd90a4df8ce45c2af19010175e37eed69f75897996d539356e2fa6a406d528501f907e04d97515fbe83db277b715d3325",
			"0e0672dc86f8e45565d338b0540abe69",
			"15bdf72e2b35b5c9e5663168e960a91b",
			"00c12546835755c86d8c0db7851ae86f",
			"a9fa3406c3b781b93d804485430ca27a",
			"58ad4aa88e0b60d5061eb6b5dd93e80d9c4f00d127c65b3b35b1b5281fee38f0",
			"d3e2e547f1ae04f2dbdbf0fc4b79f8ecff2dff314b5d32fe9fcef2fb26dc459b"
		},
		{
			"", "",
			"7bf46c454b4c1b25799527d896508afd5fc62ef4ec59db1efb49113063d70cca",
			"8cef65df64bb2d0f83540c53632de911b5b24b3eab6cc74a97609fd659e95473",
			"d7a66f64074a84652d8d623a92e20c9675c61cb5b4f6a0063e4648a2fdc02d53",
			"04a65b367a3f613cf9f0654b1b28a1e3a8a40387956c8ba6063e8658563890f46ca1ef6a676598889fc28de2950ab8120b79a5ef1ea4c9f44bc98f585634b46d66",
			"04589f13218822710d98d8b2123a079041052d9941b9cf88c6617ddb2fcc0494662eea8ba6b64692dc318250030c6af045cb738bc81ba35b043c3dcb46adf6f58d",
			"041a3c03d51b452537ca2a1fea6110353c6d5ed483c4f0f86f4492ca3f378d40a994b4477f93c64d928edbbcd3e85a7c709b7ea73ee97986ce3d1438e135543772",
			"fc6374762ba5cf11f4b2caa08b2cd1b9",
			"907ae0e26e8d6234318d91583cd74c86",
			"5dbd2f477166b7fb6d61febbd77a5563",
			"7689b4654407a5faeffdc8f18359d8a3",
			"dfb4db8d48ae5a675963ea5e6c19d98d4ea028d8e898dad96ea19a80ade95dca",
			"d0f0609d1613138d354f7e95f19fb556bf52d751947241e8c7118df5ef0ae175"
		}
	}};
	for (const auto &v : vectors)
	{
		remote::RDSSpake2Scalar vw{}, vx{}, vy{};
		remote::RDSSpake2Point expPa{}, expPb{}, expK{}, gotPa{}, gotPb{}, gotKa{}, gotKb{};
		remote::RDSSpake2HalfKey expKe{}, expKaKey{}, expKcA{}, expKcB{};
		remote::RDSSha256Digest expCa{}, expCb{};
		if (!decodeHex(v.wHex, vw.data(), vw.size())
			|| !decodeHex(v.xHex, vx.data(), vx.size())
			|| !decodeHex(v.yHex, vy.data(), vy.size())
			|| !decodeHex(v.pAHex, expPa.data(), expPa.size())
			|| !decodeHex(v.pBHex, expPb.data(), expPb.size())
			|| !decodeHex(v.kHex, expK.data(), expK.size())
			|| !decodeHex(v.keHex, expKe.data(), expKe.size())
			|| !decodeHex(v.kaHex, expKaKey.data(), expKaKey.size())
			|| !decodeHex(v.kcAHex, expKcA.data(), expKcA.size())
			|| !decodeHex(v.kcBHex, expKcB.data(), expKcB.size())
			|| !decodeHex(v.cAHex, expCa.data(), expCa.size())
			|| !decodeHex(v.cBHex, expCb.data(), expCb.size()))
		{
			return false;
		}
		if (!remote::ComputeSpake2ShareWithScalar(remote::RDSSpake2Role::ClientSpake2Role, vx, vw, &gotPa)
			|| !remote::ComputeSpake2ShareWithScalar(remote::RDSSpake2Role::ServerSpake2Role, vy, vw, &gotPb)
			|| gotPa != expPa || gotPb != expPb
			|| !remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ClientSpake2Role, vx, vw, gotPb, &gotKa)
			|| !remote::ComputeSpake2SharedPoint(remote::RDSSpake2Role::ServerSpake2Role, vy, vw, gotPa, &gotKb)
			|| gotKa != expK || gotKb != expK)
		{
			return false;
		}
		remote::RDSSpake2KeySchedule vecSchedule{};
		const std::size_t idALen = std::strlen(v.idA);
		const std::size_t idBLen = std::strlen(v.idB);
		if (!remote::DeriveSpake2KeySchedule(
			reinterpret_cast<const std::uint8_t *>(v.idA), idALen,
			reinterpret_cast<const std::uint8_t *>(v.idB), idBLen,
			gotPa, gotPb, gotKa, vw, nullptr, 0, &vecSchedule)
			|| vecSchedule.encryptionKey != expKe
			|| vecSchedule.confirmationRootKey != expKaKey
			|| vecSchedule.clientConfirmKey != expKcA
			|| vecSchedule.serverConfirmKey != expKcB
			|| vecSchedule.clientConfirmation != expCa
			|| vecSchedule.serverConfirmation != expCb)
		{
			return false;
		}
	}
	return true;
}

} // namespace

int main()
{
	if (!TestSuccessfulExchange())
	{
		std::cerr << "Successful key exchange test failed.\n";
		return 1;
	}
	if (!TestPeerConfirmationBeforeLocalApproval())
	{
		std::cerr << "Early peer confirmation test failed.\n";
		return 6;
	}
	if (!TestCommitmentRejectsChangedReveal())
	{
		std::cerr << "Key commitment tamper test failed.\n";
		return 2;
	}
	if (!TestRejectsForgedConfirmation())
	{
		std::cerr << "Key confirmation authentication test failed.\n";
		return 3;
	}
	if (!TestUserRejection())
	{
		std::cerr << "Key exchange user-rejection test failed.\n";
		return 4;
	}
	if (!TestRejectsRecommittedIdentitySubstitution())
	{
		std::cerr << "Recommitted device identity substitution test failed.\n";
		return 5;
	}
	if (!TestRotationFeatureBoundToCommitment())
	{
		std::cerr << "Key rotation feature downgrade was accepted.\n";
		return 7;
	}
	if (!TestDeviceAccessBinding(true) || !TestDeviceAccessBinding(false))
	{
		std::cerr << "Device access password binding test failed.\n";
		return 8;
	}
	if (!TestSpake2PrimitivesAndFileSession())
	{
		std::cerr << "SPAKE2 P-256 primitives or file session PAKE test failed.\n";
		return 9;
	}
	if (!TestRfc9382FullKeyScheduleAndUpgradeCompatibility())
	{
		std::cerr << "RFC 9382 full key schedule or upgrade compatibility test failed.\n";
		return 10;
	}
	std::cout << "Key exchange tests passed.\n";
	return 0;
}
