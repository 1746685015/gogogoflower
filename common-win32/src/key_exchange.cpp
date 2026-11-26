/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement committed P-256 ECDH with manual short-code authentication.
 */

#include "remote/key_exchange.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

#include "remote/crypto_hash.h"
#include "remote/device_identity.h"
#include "remote/hkdf_sha256.h"

namespace
{

constexpr std::uint8_t KEY_EXCHANGE_VERSION = 2;
constexpr std::size_t KEY_EXCHANGE_NONCE_SIZE = 32;
constexpr std::size_t KEY_EXCHANGE_PUBLIC_KEY_SIZE = 65;
constexpr std::size_t KEY_EXCHANGE_COMMIT_SIZE = 40;
constexpr std::size_t KEY_EXCHANGE_EPHEMERAL_REVEAL_SIZE = 105;
constexpr std::size_t KEY_EXCHANGE_IDENTITY_KEY_OFFSET =
	KEY_EXCHANGE_EPHEMERAL_REVEAL_SIZE;
constexpr std::size_t KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET =
	KEY_EXCHANGE_IDENTITY_KEY_OFFSET + remote::DEVICE_IDENTITY_PUBLIC_KEY_SIZE;
constexpr std::size_t KEY_EXCHANGE_REVEAL_SIZE =
	KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET + remote::DEVICE_IDENTITY_SIGNATURE_SIZE;
constexpr std::size_t KEY_EXCHANGE_CONFIRMATION_SIZE = 40;
constexpr std::size_t KEY_EXCHANGE_DERIVED_SIZE = 36;
constexpr std::array<std::uint8_t, 4> KEY_COMMIT_MAGIC = {'R', 'K', 'C', '2'};
constexpr std::array<std::uint8_t, 4> KEY_REVEAL_MAGIC = {'R', 'K', 'R', '2'};
constexpr std::array<std::uint8_t, 4> KEY_CONFIRMATION_MAGIC = {'R', 'K', 'A', '2'};
constexpr std::array<std::uint8_t, 26> KEY_COMMIT_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'e', 'y', '-', 'c', 'o', 'm', 'm', 'i', 't', '-', 'v', '2'
};
constexpr std::array<std::uint8_t, 30> KEY_TRANSCRIPT_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'e', 'y', '-', 't', 'r', 'a', 'n', 's', 'c', 'r', 'i', 'p', 't', '-', 'v', '2'
};
constexpr std::array<std::uint8_t, 29> KEY_HANDSHAKE_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'e', 'y', '-', 'h', 'a', 'n', 'd', 's', 'h', 'a', 'k', 'e', '-', 'v', '2'
};
constexpr std::array<std::uint8_t, 27> KEY_CONFIRM_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'e', 'y', '-', 'c', 'o', 'n', 'f', 'i', 'r', 'm', '-', 'v', '2'
};
constexpr std::array<std::uint8_t, 28> KEY_IDENTITY_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'e', 'y', '-', 'i', 'd', 'e', 'n', 't', 'i', 't', 'y', '-', 'v', '2'
};

void WriteUint16(std::uint16_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint32(std::uint32_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

void WriteUint64(std::uint64_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

std::uint16_t ReadUint16(const std::uint8_t *source)
{
	return static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(source[0]) << 8U)
		| static_cast<std::uint16_t>(source[1]));
}

void ClearSensitiveBytes(std::uint8_t *data, std::size_t length)
{
	if (data != nullptr && length != 0)
		SecureZeroMemory(data, length);
}

struct RDSAlgorithmHandle
{
	RDSAlgorithmHandle()
		: value(nullptr)
	{
	}

	~RDSAlgorithmHandle()
	{
		if (value != nullptr)
			BCryptCloseAlgorithmProvider(value, 0);
	}

	BCRYPT_ALG_HANDLE value;
};

struct RDSKeyHandle
{
	RDSKeyHandle()
		: value(nullptr)
	{
	}

	~RDSKeyHandle()
	{
		reset();
	}

	void reset()
	{
		if (value != nullptr)
			BCryptDestroyKey(value);
		value = nullptr;
	}

	BCRYPT_KEY_HANDLE value;
};

struct RDSSecretHandle
{
	RDSSecretHandle()
		: value(nullptr)
	{
	}

	~RDSSecretHandle()
	{
		if (value != nullptr)
			BCryptDestroySecret(value);
	}

	BCRYPT_SECRET_HANDLE value;
};

remote::RDSDataEndpointRole PeerRole(remote::RDSDataEndpointRole role)
{
	return role == remote::RDSDataEndpointRole::ServerDataEndpointRole
		? remote::RDSDataEndpointRole::ClientDataEndpointRole
		: remote::RDSDataEndpointRole::ServerDataEndpointRole;
}

bool HasMessageHeader(
	const std::vector<std::uint8_t> &message,
	const std::array<std::uint8_t, 4> &magic,
	std::size_t expectedSize,
	remote::RDSDataEndpointRole expectedRole,
	std::uint16_t expectedEpoch)
{
	return message.size() == expectedSize
		&& std::equal(magic.begin(), magic.end(), message.begin())
		&& message[4] == KEY_EXCHANGE_VERSION
		&& message[5] == static_cast<std::uint8_t>(expectedRole)
		&& ReadUint16(message.data() + 6) == expectedEpoch;
}

std::vector<std::uint8_t> BuildProtocolContext(
	const std::uint8_t *label,
	std::size_t labelLength,
	const remote::RDSRelaySessionId &sessionId,
	const remote::RDSDataOffer &offer,
	std::uint16_t keyEpoch)
{
	std::vector<std::uint8_t> context;
	context.reserve(
		labelLength + sessionId.size() + offer.routeId.size()
		+ sizeof(offer.generation) + sizeof(offer.conversationId)
		+ sizeof(keyEpoch) + 6U);
	context.insert(context.end(), label, label + labelLength);
	context.push_back(remote::DATA_OFFER_VERSION);
	context.push_back(remote::UDP_ENVELOPE_VERSION);
	std::array<std::uint8_t, sizeof(remote::RELAY_PROTOCOL_VERSION)> relayVersion{};
	WriteUint16(remote::RELAY_PROTOCOL_VERSION, relayVersion.data());
	context.insert(context.end(), relayVersion.begin(), relayVersion.end());
	std::array<std::uint8_t, sizeof(offer.maximumDatagram)> maximumDatagram{};
	WriteUint16(offer.maximumDatagram, maximumDatagram.data());
	context.insert(context.end(), maximumDatagram.begin(), maximumDatagram.end());
	context.insert(context.end(), sessionId.begin(), sessionId.end());
	context.insert(context.end(), offer.routeId.begin(), offer.routeId.end());
	std::array<std::uint8_t, sizeof(offer.generation)> generation{};
	WriteUint64(offer.generation, generation.data());
	context.insert(context.end(), generation.begin(), generation.end());
	std::array<std::uint8_t, sizeof(offer.conversationId)> conversation{};
	WriteUint32(offer.conversationId, conversation.data());
	context.insert(context.end(), conversation.begin(), conversation.end());
	std::array<std::uint8_t, sizeof(keyEpoch)> epoch{};
	WriteUint16(keyEpoch, epoch.data());
	context.insert(context.end(), epoch.begin(), epoch.end());
	if (offer.keyRotation)
	{
		context.push_back(0);
		context.push_back(1);
	}
	return context;
}

bool GenerateNonce(std::array<std::uint8_t, KEY_EXCHANGE_NONCE_SIZE> *nonce)
{
	return nonce != nullptr && BCRYPT_SUCCESS(BCryptGenRandom(
		nullptr,
		nonce->data(),
		static_cast<ULONG>(nonce->size()),
		BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

std::wstring FormatAuthenticationCode(const std::uint8_t *seed)
{
	const std::uint32_t value =
		(static_cast<std::uint32_t>(seed[0]) << 24U)
		| (static_cast<std::uint32_t>(seed[1]) << 16U)
		| (static_cast<std::uint32_t>(seed[2]) << 8U)
		| static_cast<std::uint32_t>(seed[3]);
	std::wstring code = std::to_wstring(value % 1000000U);
	return std::wstring(6U - code.size(), L'0') + code;
}

} // namespace

namespace remote
{

class RDSKeyExchange::RDSKeyExchangeData
{
public:
	RDSKeyExchangeData();
	~RDSKeyExchangeData();

	RDSKeyExchangeResult initialize(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer,
		std::uint16_t keyEpoch,
		const RDSSha256Digest &accessBinding,
		std::vector<std::uint8_t> *commitMessage,
		bool fileSession = false);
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
	RDSKeyExchangeData(const RDSKeyExchangeData &) = delete;
	RDSKeyExchangeData &operator=(const RDSKeyExchangeData &) = delete;

	RDSKeyExchangeResult generateLocalReveal();
	RDSKeyExchangeResult computeCommitment(
		const std::vector<std::uint8_t> &reveal,
		RDSSha256Digest *commitment) const;
	RDSKeyExchangeResult deriveSecrets(
		const std::vector<std::uint8_t> &peerReveal,
		std::wstring *authenticationCode);
	RDSKeyExchangeResult buildConfirmation(
		RDSDataEndpointRole role,
		std::vector<std::uint8_t> *message) const;
	RDSKeyExchangeResult verifyConfirmation(
		const std::vector<std::uint8_t> &message) const;
	void fail();

	RDSKeyExchangeState m_state;
	RDSRelaySessionId m_sessionId;
	RDSDataOffer m_offer;
	std::uint16_t m_keyEpoch;
	RDSAlgorithmHandle m_algorithm;
	RDSKeyHandle m_localKey;
	std::vector<std::uint8_t> m_localReveal;
	RDSSha256Digest m_peerCommitment;
	bool m_hasPeerCommitment;
	RDSSha256Digest m_transcriptHash;
	RDSSha256Digest m_confirmationKey;
	RDSSha256Digest m_accessBinding;
	RDSAeadKeyMaterial m_keyMaterial;
	std::wstring m_peerIdentityFingerprint;
	bool m_localConfirmed;
	bool m_peerConfirmed;
};

RDSKeyExchange::RDSKeyExchangeData::RDSKeyExchangeData()
	: m_state(RDSKeyExchangeState::UninitializedKeyExchangeState)
	, m_sessionId()
	, m_offer()
	, m_keyEpoch(0)
	, m_algorithm()
	, m_localKey()
	, m_localReveal()
	, m_peerCommitment()
	, m_hasPeerCommitment(false)
	, m_transcriptHash()
	, m_confirmationKey()
	, m_accessBinding()
	, m_keyMaterial()
	, m_peerIdentityFingerprint()
	, m_localConfirmed(false)
	, m_peerConfirmed(false)
{
}

RDSKeyExchange::RDSKeyExchangeData::~RDSKeyExchangeData()
{
	ClearSensitiveBytes(m_confirmationKey.data(), m_confirmationKey.size());
	ClearSensitiveBytes(m_accessBinding.data(), m_accessBinding.size());
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::initialize(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer,
	std::uint16_t keyEpoch,
	const RDSSha256Digest &accessBinding,
	std::vector<std::uint8_t> *commitMessage,
	bool fileSession)
{
	if (m_state != RDSKeyExchangeState::UninitializedKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	std::vector<std::uint8_t> encodedOffer;
	if (sessionId == RDSRelaySessionId() || keyEpoch == 0 || commitMessage == nullptr
		|| (!fileSession && EncodeDataOffer(offer, &encodedOffer) != RDSDataOfferResult::SuccessDataOfferResult))
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	m_sessionId = sessionId;
	m_offer = offer;
	m_keyEpoch = keyEpoch;
	m_accessBinding = accessBinding;

	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		&m_algorithm.value,
		BCRYPT_ECDH_P256_ALGORITHM,
		nullptr,
		0))
		|| !BCRYPT_SUCCESS(BCryptGenerateKeyPair(
			m_algorithm.value,
			&m_localKey.value,
			256,
			0))
		|| !BCRYPT_SUCCESS(BCryptFinalizeKeyPair(m_localKey.value, 0)))
	{
		fail();
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	}
	const RDSKeyExchangeResult revealResult = generateLocalReveal();
	if (revealResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return revealResult;
	}
	RDSSha256Digest commitment{};
	const RDSKeyExchangeResult commitmentResult = computeCommitment(
		m_localReveal,
		&commitment);
	if (commitmentResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return commitmentResult;
	}
	commitMessage->assign(KEY_EXCHANGE_COMMIT_SIZE, 0);
	std::copy(KEY_COMMIT_MAGIC.begin(), KEY_COMMIT_MAGIC.end(), commitMessage->begin());
	(*commitMessage)[4] = KEY_EXCHANGE_VERSION;
	(*commitMessage)[5] = static_cast<std::uint8_t>(m_offer.role);
	WriteUint16(m_keyEpoch, commitMessage->data() + 6);
	std::copy(commitment.begin(), commitment.end(), commitMessage->begin() + 8);
	m_state = RDSKeyExchangeState::WaitingForCommitKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeState RDSKeyExchange::RDSKeyExchangeData::state() const
{
	return m_state;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::generateLocalReveal()
{
	std::array<std::uint8_t, KEY_EXCHANGE_NONCE_SIZE> nonce{};
	if (!GenerateNonce(&nonce))
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;

	ULONG blobSize = 0;
	if (!BCRYPT_SUCCESS(BCryptExportKey(
		m_localKey.value,
		nullptr,
		BCRYPT_ECCPUBLIC_BLOB,
		nullptr,
		0,
		&blobSize,
		0))
		|| blobSize != sizeof(BCRYPT_ECCKEY_BLOB) + 64U)
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	std::vector<std::uint8_t> publicBlob(blobSize);
	if (!BCRYPT_SUCCESS(BCryptExportKey(
		m_localKey.value,
		nullptr,
		BCRYPT_ECCPUBLIC_BLOB,
		publicBlob.data(),
		static_cast<ULONG>(publicBlob.size()),
		&blobSize,
		0)))
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	BCRYPT_ECCKEY_BLOB blobHeader = {};
	std::memcpy(&blobHeader, publicBlob.data(), sizeof(blobHeader));
	if (blobHeader.dwMagic != BCRYPT_ECDH_PUBLIC_P256_MAGIC
		|| blobHeader.cbKey != 32U)
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;

	m_localReveal.assign(KEY_EXCHANGE_REVEAL_SIZE, 0);
	std::copy(KEY_REVEAL_MAGIC.begin(), KEY_REVEAL_MAGIC.end(), m_localReveal.begin());
	m_localReveal[4] = KEY_EXCHANGE_VERSION;
	m_localReveal[5] = static_cast<std::uint8_t>(m_offer.role);
	WriteUint16(m_keyEpoch, m_localReveal.data() + 6);
	std::copy(nonce.begin(), nonce.end(), m_localReveal.begin() + 8);
	m_localReveal[40] = 0x04U;
	std::copy(
		publicBlob.begin() + sizeof(BCRYPT_ECCKEY_BLOB),
		publicBlob.end(),
		m_localReveal.begin() + 41);
	RDSDeviceIdentityPublicKey identityPublicKey{};
	if (LoadDeviceIdentityPublicKey(&identityPublicKey)
		!= RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	}
	std::copy(
		identityPublicKey.begin(),
		identityPublicKey.end(),
		m_localReveal.begin() + KEY_EXCHANGE_IDENTITY_KEY_OFFSET);
	std::vector<std::uint8_t> identityBinding = BuildProtocolContext(
		KEY_IDENTITY_LABEL.data(),
		KEY_IDENTITY_LABEL.size(),
		m_sessionId,
		m_offer,
		m_keyEpoch);
	identityBinding.insert(
		identityBinding.end(),
		m_localReveal.begin(),
		m_localReveal.begin() + KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET);
	RDSDeviceIdentitySignature identitySignature{};
	if (SignDeviceIdentity(
		identityBinding.data(),
		identityBinding.size(),
		&identitySignature) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	}
	std::copy(
		identitySignature.begin(),
		identitySignature.end(),
		m_localReveal.begin() + KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET);
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::computeCommitment(
	const std::vector<std::uint8_t> &reveal,
	RDSSha256Digest *commitment) const
{
	if (commitment == nullptr || reveal.size() != KEY_EXCHANGE_REVEAL_SIZE)
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	std::vector<std::uint8_t> input = BuildProtocolContext(
		KEY_COMMIT_LABEL.data(),
		KEY_COMMIT_LABEL.size(),
		m_sessionId,
		m_offer,
		m_keyEpoch);
	input.insert(input.end(), reveal.begin(), reveal.end());
	return ComputeSha256(input.data(), input.size(), commitment)
		== RDSCryptoHashResult::SuccessCryptoHashResult
		? RDSKeyExchangeResult::SuccessKeyExchangeResult
		: RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::receiveCommit(
	const std::vector<std::uint8_t> &commitMessage,
	std::vector<std::uint8_t> *revealMessage)
{
	if (m_state != RDSKeyExchangeState::WaitingForCommitKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	if (revealMessage == nullptr || !HasMessageHeader(
		commitMessage,
		KEY_COMMIT_MAGIC,
		KEY_EXCHANGE_COMMIT_SIZE,
		PeerRole(m_offer.role),
		m_keyEpoch))
	{
		fail();
		return RDSKeyExchangeResult::InvalidMessageKeyExchangeResult;
	}
	std::copy(
		commitMessage.begin() + 8,
		commitMessage.end(),
		m_peerCommitment.begin());
	m_hasPeerCommitment = true;
	*revealMessage = m_localReveal;
	m_state = RDSKeyExchangeState::WaitingForRevealKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::receiveReveal(
	const std::vector<std::uint8_t> &revealMessage,
	std::wstring *authenticationCode)
{
	if (m_state != RDSKeyExchangeState::WaitingForRevealKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	if (authenticationCode == nullptr || !m_hasPeerCommitment
		|| !HasMessageHeader(
			revealMessage,
			KEY_REVEAL_MAGIC,
			KEY_EXCHANGE_REVEAL_SIZE,
			PeerRole(m_offer.role),
			m_keyEpoch)
		|| revealMessage[40] != 0x04U)
	{
		fail();
		return RDSKeyExchangeResult::InvalidMessageKeyExchangeResult;
	}
	RDSSha256Digest actualCommitment{};
	const RDSKeyExchangeResult commitmentResult = computeCommitment(
		revealMessage,
		&actualCommitment);
	if (commitmentResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return commitmentResult;
	}
	if (!ConstantTimeEqual(
		actualCommitment.data(),
		m_peerCommitment.data(),
		actualCommitment.size()))
	{
		fail();
		return RDSKeyExchangeResult::CommitmentMismatchKeyExchangeResult;
	}
	RDSDeviceIdentityPublicKey peerIdentityPublicKey{};
	std::copy_n(
		revealMessage.begin() + KEY_EXCHANGE_IDENTITY_KEY_OFFSET,
		peerIdentityPublicKey.size(),
		peerIdentityPublicKey.begin());
	RDSDeviceIdentitySignature peerIdentitySignature{};
	std::copy_n(
		revealMessage.begin() + KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET,
		peerIdentitySignature.size(),
		peerIdentitySignature.begin());
	std::vector<std::uint8_t> identityBinding = BuildProtocolContext(
		KEY_IDENTITY_LABEL.data(),
		KEY_IDENTITY_LABEL.size(),
		m_sessionId,
		m_offer,
		m_keyEpoch);
	identityBinding.insert(
		identityBinding.end(),
		revealMessage.begin(),
		revealMessage.begin() + KEY_EXCHANGE_IDENTITY_SIGNATURE_OFFSET);
	if (VerifyDeviceIdentity(
		peerIdentityPublicKey,
		identityBinding.data(),
		identityBinding.size(),
		peerIdentitySignature) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| FormatDeviceIdentityFingerprint(
			peerIdentityPublicKey,
			&m_peerIdentityFingerprint)
			!= RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		fail();
		return RDSKeyExchangeResult::IdentityAuthenticationFailedKeyExchangeResult;
	}
	const RDSKeyExchangeResult result = deriveSecrets(
		revealMessage,
		authenticationCode);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return result;
	}
	m_state = RDSKeyExchangeState::WaitingForUserConfirmationKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::deriveSecrets(
	const std::vector<std::uint8_t> &peerReveal,
	std::wstring *authenticationCode)
{
	BCRYPT_ECCKEY_BLOB blobHeader = {};
	blobHeader.dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
	blobHeader.cbKey = 32U;
	std::vector<std::uint8_t> publicBlob(sizeof(blobHeader) + 64U);
	std::memcpy(publicBlob.data(), &blobHeader, sizeof(blobHeader));
	std::copy(
		peerReveal.begin() + 41,
		peerReveal.begin() + KEY_EXCHANGE_EPHEMERAL_REVEAL_SIZE,
		publicBlob.begin() + sizeof(blobHeader));
	RDSKeyHandle peerKey;
	if (!BCRYPT_SUCCESS(BCryptImportKeyPair(
		m_algorithm.value,
		nullptr,
		BCRYPT_ECCPUBLIC_BLOB,
		&peerKey.value,
		publicBlob.data(),
		static_cast<ULONG>(publicBlob.size()),
		0)))
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	RDSSecretHandle sharedSecretHandle;
	if (!BCRYPT_SUCCESS(BCryptSecretAgreement(
		m_localKey.value,
		peerKey.value,
		&sharedSecretHandle.value,
		0)))
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;

	wchar_t hashAlgorithm[] = BCRYPT_SHA256_ALGORITHM;
	BCryptBuffer hashBuffer = {};
	hashBuffer.cbBuffer = sizeof(hashAlgorithm);
	hashBuffer.BufferType = KDF_HASH_ALGORITHM;
	hashBuffer.pvBuffer = hashAlgorithm;
	BCryptBufferDesc hashParameters = {};
	hashParameters.ulVersion = BCRYPTBUFFER_VERSION;
	hashParameters.cBuffers = 1;
	hashParameters.pBuffers = &hashBuffer;
	RDSSha256Digest sharedSecret{};
	ULONG derivedSize = 0;
	if (!BCRYPT_SUCCESS(BCryptDeriveKey(
		sharedSecretHandle.value,
		BCRYPT_KDF_HASH,
		&hashParameters,
		sharedSecret.data(),
		static_cast<ULONG>(sharedSecret.size()),
		&derivedSize,
		0))
		|| derivedSize != sharedSecret.size())
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;

	std::vector<std::uint8_t> transcript = BuildProtocolContext(
		KEY_TRANSCRIPT_LABEL.data(),
		KEY_TRANSCRIPT_LABEL.size(),
		m_sessionId,
		m_offer,
		m_keyEpoch);
	if (m_offer.role == RDSDataEndpointRole::ServerDataEndpointRole)
	{
		transcript.insert(transcript.end(), m_localReveal.begin(), m_localReveal.end());
		transcript.insert(transcript.end(), peerReveal.begin(), peerReveal.end());
	}
	else
	{
		transcript.insert(transcript.end(), peerReveal.begin(), peerReveal.end());
		transcript.insert(transcript.end(), m_localReveal.begin(), m_localReveal.end());
	}
	if (ComputeSha256(transcript.data(), transcript.size(), &m_transcriptHash)
		!= RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		ClearSensitiveBytes(sharedSecret.data(), sharedSecret.size());
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	}

	const RDSAeadResult keyResult = DeriveAeadKeyMaterial(
		sharedSecret.data(),
		sharedSecret.size(),
		m_transcriptHash.data(),
		m_transcriptHash.size(),
		m_sessionId,
		m_offer.routeId,
		m_offer.generation,
		m_offer.conversationId,
		m_offer.role,
		m_keyEpoch,
		&m_keyMaterial);
	if (keyResult != RDSAeadResult::SuccessAeadResult)
	{
		ClearSensitiveBytes(sharedSecret.data(), sharedSecret.size());
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	}

	std::vector<std::uint8_t> handshakeInfo = BuildProtocolContext(
		KEY_HANDSHAKE_LABEL.data(),
		KEY_HANDSHAKE_LABEL.size(),
		m_sessionId,
		m_offer,
		m_keyEpoch);
	std::array<std::uint8_t, KEY_EXCHANGE_DERIVED_SIZE> handshakeMaterial{};
	const RDSHkdfResult handshakeResult = DeriveHkdfSha256(
		sharedSecret.data(),
		sharedSecret.size(),
		m_transcriptHash.data(),
		m_transcriptHash.size(),
		handshakeInfo.data(),
		handshakeInfo.size(),
		handshakeMaterial.data(),
		handshakeMaterial.size());
	ClearSensitiveBytes(sharedSecret.data(), sharedSecret.size());
	if (handshakeResult != RDSHkdfResult::SuccessHkdfResult)
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	std::copy_n(
		handshakeMaterial.data(),
		m_confirmationKey.size(),
		m_confirmationKey.data());
	*authenticationCode = FormatAuthenticationCode(
		handshakeMaterial.data() + m_confirmationKey.size());
	ClearSensitiveBytes(handshakeMaterial.data(), handshakeMaterial.size());
	m_localKey.reset();
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::buildConfirmation(
	RDSDataEndpointRole role,
	std::vector<std::uint8_t> *message) const
{
	if (message == nullptr)
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	std::vector<std::uint8_t> authenticatedData;
	authenticatedData.reserve(
		KEY_CONFIRM_LABEL.size() + m_transcriptHash.size() + 1U);
	authenticatedData.insert(
		authenticatedData.end(),
		KEY_CONFIRM_LABEL.begin(),
		KEY_CONFIRM_LABEL.end());
	authenticatedData.insert(
		authenticatedData.end(),
		m_transcriptHash.begin(),
		m_transcriptHash.end());
	authenticatedData.push_back(static_cast<std::uint8_t>(role));
	if (m_accessBinding != RDSSha256Digest{})
	{
		RDSSha256Digest accessProof{};
		if (ComputeHmacSha256(m_accessBinding.data(), m_accessBinding.size(),
			authenticatedData.data(), authenticatedData.size(), &accessProof)
			!= RDSCryptoHashResult::SuccessCryptoHashResult)
			return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
		authenticatedData.insert(authenticatedData.end(), accessProof.begin(), accessProof.end());
		ClearSensitiveBytes(accessProof.data(), accessProof.size());
	}
	RDSSha256Digest mac{};
	if (ComputeHmacSha256(
		m_confirmationKey.data(),
		m_confirmationKey.size(),
		authenticatedData.data(),
		authenticatedData.size(),
		&mac) != RDSCryptoHashResult::SuccessCryptoHashResult)
		return RDSKeyExchangeResult::CryptoProviderErrorKeyExchangeResult;
	message->assign(KEY_EXCHANGE_CONFIRMATION_SIZE, 0);
	std::copy(
		KEY_CONFIRMATION_MAGIC.begin(),
		KEY_CONFIRMATION_MAGIC.end(),
		message->begin());
	(*message)[4] = KEY_EXCHANGE_VERSION;
	(*message)[5] = static_cast<std::uint8_t>(role);
	WriteUint16(m_keyEpoch, message->data() + 6);
	std::copy(mac.begin(), mac.end(), message->begin() + 8);
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::confirmAuthenticationCode(
	bool accepted,
	std::vector<std::uint8_t> *confirmationMessage)
{
	if (m_state != RDSKeyExchangeState::WaitingForUserConfirmationKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	if (!accepted)
	{
		m_keyMaterial.clear();
		ClearSensitiveBytes(m_confirmationKey.data(), m_confirmationKey.size());
		m_state = RDSKeyExchangeState::RejectedKeyExchangeState;
		return RDSKeyExchangeResult::SuccessKeyExchangeResult;
	}
	const RDSKeyExchangeResult result = buildConfirmation(
		m_offer.role,
		confirmationMessage);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return result;
	}
	m_localConfirmed = true;
	m_state = m_peerConfirmed
		? RDSKeyExchangeState::ReadyKeyExchangeState
		: RDSKeyExchangeState::WaitingForPeerConfirmationKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::verifyConfirmation(
	const std::vector<std::uint8_t> &message) const
{
	if (!HasMessageHeader(
		message,
		KEY_CONFIRMATION_MAGIC,
		KEY_EXCHANGE_CONFIRMATION_SIZE,
		PeerRole(m_offer.role),
		m_keyEpoch))
		return RDSKeyExchangeResult::InvalidMessageKeyExchangeResult;
	std::vector<std::uint8_t> expected;
	const RDSKeyExchangeResult result = buildConfirmation(
		PeerRole(m_offer.role),
		&expected);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return result;
	return ConstantTimeEqual(
		expected.data() + 8,
		message.data() + 8,
		SHA256_DIGEST_SIZE)
		? RDSKeyExchangeResult::SuccessKeyExchangeResult
		: RDSKeyExchangeResult::AuthenticationFailedKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::receiveConfirmation(
	const std::vector<std::uint8_t> &confirmationMessage)
{
	if (m_state != RDSKeyExchangeState::WaitingForUserConfirmationKeyExchangeState
		&& m_state != RDSKeyExchangeState::WaitingForPeerConfirmationKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	const RDSKeyExchangeResult result = verifyConfirmation(confirmationMessage);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		fail();
		return result;
	}
	m_peerConfirmed = true;
	if (m_localConfirmed)
		m_state = RDSKeyExchangeState::ReadyKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::peerIdentityFingerprint(
	std::wstring *fingerprint) const
{
	if (fingerprint == nullptr)
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	if (m_peerIdentityFingerprint.empty())
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	*fingerprint = m_peerIdentityFingerprint;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

RDSKeyExchangeResult RDSKeyExchange::RDSKeyExchangeData::takeKeyMaterial(
	RDSAeadKeyMaterial *keyMaterial)
{
	if (keyMaterial == nullptr)
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	if (m_state != RDSKeyExchangeState::ReadyKeyExchangeState)
		return RDSKeyExchangeResult::InvalidStateKeyExchangeResult;
	*keyMaterial = std::move(m_keyMaterial);
	ClearSensitiveBytes(m_confirmationKey.data(), m_confirmationKey.size());
	m_state = RDSKeyExchangeState::KeyMaterialTakenKeyExchangeState;
	return RDSKeyExchangeResult::SuccessKeyExchangeResult;
}

void RDSKeyExchange::RDSKeyExchangeData::fail()
{
	m_localKey.reset();
	m_keyMaterial.clear();
	m_peerIdentityFingerprint.clear();
	ClearSensitiveBytes(m_confirmationKey.data(), m_confirmationKey.size());
	m_state = RDSKeyExchangeState::FailedKeyExchangeState;
}

RDSKeyExchange::RDSKeyExchange()
	: m_data(std::make_unique<RDSKeyExchangeData>())
{
}

RDSKeyExchange::~RDSKeyExchange() = default;

RDSKeyExchangeResult RDSKeyExchange::initialize(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer,
	std::uint16_t keyEpoch,
	std::vector<std::uint8_t> *commitMessage)
{
	return m_data->initialize(sessionId, offer, keyEpoch, RDSSha256Digest{}, commitMessage);
}

RDSKeyExchangeResult RDSKeyExchange::initializeWithAccessBinding(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer,
	std::uint16_t keyEpoch,
	const RDSSha256Digest &accessBinding,
	std::vector<std::uint8_t> *commitMessage)
{
	if (accessBinding == RDSSha256Digest{})
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	return m_data->initialize(sessionId, offer, keyEpoch, accessBinding, commitMessage);
}

RDSKeyExchangeResult RDSKeyExchange::initializeFileSession(
	const RDSRelaySessionId &sessionId,
	RDSDataEndpointRole role,
	const RDSSha256Digest &accessBinding,
	std::vector<std::uint8_t> *commitMessage)
{
	if (accessBinding == RDSSha256Digest{} || (role != RDSDataEndpointRole::ServerDataEndpointRole
		&& role != RDSDataEndpointRole::ClientDataEndpointRole))
	{
		return RDSKeyExchangeResult::InvalidArgumentKeyExchangeResult;
	}
	// A file session uses the Relay session ID and a distinct transcript context.
	// No UDP offer or desktop transport is created.
	RDSDataOffer context;
	context.routeId = sessionId;
	context.generation = 1;
	context.conversationId = 0x46494C45U;
	context.role = role;
	context.maximumDatagram = 0;
	return m_data->initialize(sessionId, context, 1, accessBinding, commitMessage, true);
}

RDSKeyExchangeState RDSKeyExchange::state() const
{
	return m_data->state();
}

RDSKeyExchangeResult RDSKeyExchange::receiveCommit(
	const std::vector<std::uint8_t> &commitMessage,
	std::vector<std::uint8_t> *revealMessage)
{
	return m_data->receiveCommit(commitMessage, revealMessage);
}

RDSKeyExchangeResult RDSKeyExchange::receiveReveal(
	const std::vector<std::uint8_t> &revealMessage,
	std::wstring *authenticationCode)
{
	return m_data->receiveReveal(revealMessage, authenticationCode);
}

RDSKeyExchangeResult RDSKeyExchange::confirmAuthenticationCode(
	bool accepted,
	std::vector<std::uint8_t> *confirmationMessage)
{
	return m_data->confirmAuthenticationCode(accepted, confirmationMessage);
}

RDSKeyExchangeResult RDSKeyExchange::receiveConfirmation(
	const std::vector<std::uint8_t> &confirmationMessage)
{
	return m_data->receiveConfirmation(confirmationMessage);
}

RDSKeyExchangeResult RDSKeyExchange::peerIdentityFingerprint(
	std::wstring *fingerprint) const
{
	return m_data->peerIdentityFingerprint(fingerprint);
}

RDSKeyExchangeResult RDSKeyExchange::takeKeyMaterial(
	RDSAeadKeyMaterial *keyMaterial)
{
	return m_data->takeKeyMaterial(keyMaterial);
}

} // namespace remote
