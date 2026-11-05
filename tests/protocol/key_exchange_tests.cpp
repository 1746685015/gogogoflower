/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify committed ECDH, manual authentication, and confirmation MACs.
 */

#include "remote/key_exchange.h"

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

} // namespace

int main()
{
	if (!TestSuccessfulExchange())
	{
		std::cerr << "Successful key exchange test failed.\n";
		return 1;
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
	std::cout << "Key exchange tests passed.\n";
	return 0;
}
