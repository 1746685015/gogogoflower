/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify committed ECDH, manual authentication, and confirmation MACs.
 */

#include "remote/key_exchange.h"

#include "remote/crypto_hash.h"
#include "remote/udp_envelope.h"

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
	std::cout << "Key exchange tests passed.\n";
	return 0;
}
