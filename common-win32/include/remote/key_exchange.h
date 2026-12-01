/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Authenticate ephemeral ECDH with commit/reveal and a user-verified SAS.
 */

#ifndef REMOTE_KEY_EXCHANGE_H_
#define REMOTE_KEY_EXCHANGE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "remote/aead_codec.h"
#include "remote/crypto_hash.h"
#include "remote/data_offer.h"
#include "remote/relay_protocol.h"

namespace remote
{

enum class RDSKeyExchangeState
{
	UninitializedKeyExchangeState = 0,
	WaitingForCommitKeyExchangeState,
	WaitingForRevealKeyExchangeState,
	WaitingForUserConfirmationKeyExchangeState,
	WaitingForPeerConfirmationKeyExchangeState,
	ReadyKeyExchangeState,
	RejectedKeyExchangeState,
	FailedKeyExchangeState,
	KeyMaterialTakenKeyExchangeState
};

enum class RDSKeyExchangeResult
{
	SuccessKeyExchangeResult = 0,
	InvalidArgumentKeyExchangeResult,
	InvalidStateKeyExchangeResult,
	InvalidMessageKeyExchangeResult,
	IncompatibleVersionKeyExchangeResult,
	CommitmentMismatchKeyExchangeResult,
	IdentityAuthenticationFailedKeyExchangeResult,
	AuthenticationFailedKeyExchangeResult,
	CryptoProviderErrorKeyExchangeResult
};

class RDSKeyExchange final
{
public:
	RDSKeyExchange();
	~RDSKeyExchange();

	RDSKeyExchangeResult initialize(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer,
		std::uint16_t keyEpoch,
		std::vector<std::uint8_t> *commitMessage);
	RDSKeyExchangeResult initializeWithAccessBinding(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer,
		std::uint16_t keyEpoch,
		const RDSSha256Digest &accessBinding,
		std::vector<std::uint8_t> *commitMessage);
	RDSKeyExchangeResult initializeFileSession(
		const RDSRelaySessionId &sessionId,
		RDSDataEndpointRole role,
		const RDSSha256Digest &accessBinding,
		std::vector<std::uint8_t> *commitMessage);
	RDSKeyExchangeState state() const;
	RDSKeyExchangeResult receiveCommit(
		const std::vector<std::uint8_t> &commitMessage,
		std::vector<std::uint8_t> *revealMessage);
	RDSKeyExchangeResult receiveReveal(
		const std::vector<std::uint8_t> &revealMessage,
		std::wstring *authenticationCode);
	RDSKeyExchangeResult confirmAuthenticationCode(
		bool accepted,
		std::vector<std::uint8_t> *confirmationMessage);
	RDSKeyExchangeResult receiveConfirmation(
		const std::vector<std::uint8_t> &confirmationMessage);
	RDSKeyExchangeResult peerIdentityFingerprint(std::wstring *fingerprint) const;
	RDSKeyExchangeResult takeKeyMaterial(RDSAeadKeyMaterial *keyMaterial);

private:
	class RDSKeyExchangeData;

	RDSKeyExchange(const RDSKeyExchange &) = delete;
	RDSKeyExchange &operator=(const RDSKeyExchange &) = delete;

	std::unique_ptr<RDSKeyExchangeData> m_data;
};

} // namespace remote

#endif // REMOTE_KEY_EXCHANGE_H_
