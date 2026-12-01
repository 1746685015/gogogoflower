/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement AES-256-GCM framing, direction keys, and replay rejection.
 */

#include "remote/aead_codec.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <vector>

#include "remote/crypto_hash.h"
#include "remote/hkdf_sha256.h"

namespace
{

constexpr std::array<std::uint8_t, 24> AEAD_KEY_SCHEDULE_LABEL = {
	'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-',
	'k', 'c', 'p', '-', 'a', 'e', 'a', 'd', '-', 'v', '1'
};
constexpr std::size_t AEAD_DERIVED_MATERIAL_SIZE =
	(remote::AEAD_KEY_SIZE * 2U) + (remote::AEAD_NONCE_PREFIX_SIZE * 2U);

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
		reset();
	}

	void reset()
	{
		if (value != nullptr)
			BCryptCloseAlgorithmProvider(value, 0);
		value = nullptr;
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

class RDSReplayWindow final
{
public:
	RDSReplayWindow()
		: m_highestSequence(0)
		, m_seen{0, 0}
	{
	}

	bool canAccept(std::uint64_t sequence) const
	{
		if (sequence == 0)
			return false;
		if (m_highestSequence == 0 || sequence > m_highestSequence)
			return true;
		const std::uint64_t distance = m_highestSequence - sequence;
		if (distance >= remote::AEAD_REPLAY_WINDOW_SIZE)
			return false;
		const std::size_t word = static_cast<std::size_t>(distance / 64U);
		const std::size_t bit = static_cast<std::size_t>(distance % 64U);
		return (m_seen[word] & (std::uint64_t{1} << bit)) == 0;
	}

	void accept(std::uint64_t sequence)
	{
		if (m_highestSequence == 0 || sequence > m_highestSequence)
		{
			const std::uint64_t distance = m_highestSequence == 0
				? remote::AEAD_REPLAY_WINDOW_SIZE
				: sequence - m_highestSequence;
			shift(distance);
			m_highestSequence = sequence;
			m_seen[0] |= 1U;
			return;
		}

		const std::uint64_t distance = m_highestSequence - sequence;
		const std::size_t word = static_cast<std::size_t>(distance / 64U);
		const std::size_t bit = static_cast<std::size_t>(distance % 64U);
		m_seen[word] |= std::uint64_t{1} << bit;
	}

private:
	void shift(std::uint64_t distance)
	{
		if (distance >= remote::AEAD_REPLAY_WINDOW_SIZE)
		{
			m_seen = {0, 0};
			return;
		}
		if (distance >= 64U)
		{
			m_seen[1] = m_seen[0] << (distance - 64U);
			m_seen[0] = 0;
			return;
		}
		if (distance == 0)
			return;
		m_seen[1] = (m_seen[1] << distance)
			| (m_seen[0] >> (64U - distance));
		m_seen[0] <<= distance;
	}

	std::uint64_t m_highestSequence;
	std::array<std::uint64_t, 2> m_seen;
};

bool InitializeAesKey(
	BCRYPT_ALG_HANDLE algorithm,
	const remote::RDSAeadKey &keyBytes,
	std::vector<std::uint8_t> *keyObject,
	RDSKeyHandle *key)
{
	if (algorithm == nullptr || keyObject == nullptr || key == nullptr)
		return false;
	ULONG objectSize = 0;
	ULONG resultSize = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
		algorithm,
		BCRYPT_OBJECT_LENGTH,
		reinterpret_cast<PUCHAR>(&objectSize),
		sizeof(objectSize),
		&resultSize,
		0)))
		return false;
	keyObject->assign(objectSize, 0);
	return BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
		algorithm,
		&key->value,
		keyObject->data(),
		static_cast<ULONG>(keyObject->size()),
		const_cast<PUCHAR>(keyBytes.data()),
		static_cast<ULONG>(keyBytes.size()),
		0));
}

bool SupportsRequiredTagLength(BCRYPT_ALG_HANDLE algorithm)
{
	BCRYPT_AUTH_TAG_LENGTHS_STRUCT tagLengths = {};
	ULONG resultSize = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
		algorithm,
		BCRYPT_AUTH_TAG_LENGTH,
		reinterpret_cast<PUCHAR>(&tagLengths),
		sizeof(tagLengths),
		&resultSize,
		0)))
		return false;
	if (remote::AEAD_TAG_SIZE < tagLengths.dwMinLength
		|| remote::AEAD_TAG_SIZE > tagLengths.dwMaxLength)
		return false;
	return tagLengths.dwIncrement == 0
		|| (remote::AEAD_TAG_SIZE - tagLengths.dwMinLength)
			% tagLengths.dwIncrement == 0;
}

std::array<std::uint8_t, remote::AEAD_NONCE_SIZE> BuildNonce(
	const remote::RDSAeadNoncePrefix &prefix,
	std::uint64_t sequence)
{
	std::array<std::uint8_t, remote::AEAD_NONCE_SIZE> nonce{};
	std::copy(prefix.begin(), prefix.end(), nonce.begin());
	WriteUint64(sequence, nonce.data() + prefix.size());
	return nonce;
}

bool BuildAuthenticatedHeader(
	const remote::RDSUdpEnvelope &envelope,
	std::array<std::uint8_t, remote::UDP_ENVELOPE_HEADER_SIZE> *header)
{
	if (header == nullptr)
		return false;
	std::vector<std::uint8_t> packet;
	if (remote::EncodeUdpEnvelope(envelope, &packet)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		return false;
	std::copy_n(packet.data(), header->size(), header->data());
	return true;
}

bool IsProtectedPacket(remote::RDSUdpPacketType type)
{
	return type == remote::RDSUdpPacketType::DataUdpPacketType
		|| type == remote::RDSUdpPacketType::KeyUpdateUdpPacketType
		|| type == remote::RDSUdpPacketType::KeyUpdateAckUdpPacketType;
}

} // namespace

namespace remote
{

RDSAeadKeyMaterial::RDSAeadKeyMaterial()
	: m_keyEpoch(0)
	, m_transmitKey()
	, m_transmitNoncePrefix()
	, m_receiveKey()
	, m_receiveNoncePrefix()
{
}

RDSAeadKeyMaterial::~RDSAeadKeyMaterial()
{
	clear();
}

RDSAeadKeyMaterial::RDSAeadKeyMaterial(RDSAeadKeyMaterial &&other) noexcept
	: m_keyEpoch(other.m_keyEpoch)
	, m_transmitKey(other.m_transmitKey)
	, m_transmitNoncePrefix(other.m_transmitNoncePrefix)
	, m_receiveKey(other.m_receiveKey)
	, m_receiveNoncePrefix(other.m_receiveNoncePrefix)
{
	other.clear();
}

RDSAeadKeyMaterial &RDSAeadKeyMaterial::operator=(
	RDSAeadKeyMaterial &&other) noexcept
{
	if (this == &other)
		return *this;
	clear();
	m_keyEpoch = other.m_keyEpoch;
	m_transmitKey = other.m_transmitKey;
	m_transmitNoncePrefix = other.m_transmitNoncePrefix;
	m_receiveKey = other.m_receiveKey;
	m_receiveNoncePrefix = other.m_receiveNoncePrefix;
	other.clear();
	return *this;
}

void RDSAeadKeyMaterial::clear()
{
	ClearSensitiveBytes(m_transmitKey.data(), m_transmitKey.size());
	ClearSensitiveBytes(m_receiveKey.data(), m_receiveKey.size());
	ClearSensitiveBytes(
		m_transmitNoncePrefix.data(),
		m_transmitNoncePrefix.size());
	ClearSensitiveBytes(m_receiveNoncePrefix.data(), m_receiveNoncePrefix.size());
	m_keyEpoch = 0;
}

RDSAeadResult RDSAeadKeyMaterial::set(
	std::uint16_t keyEpochValue,
	const RDSAeadKey &transmitKeyValue,
	const RDSAeadNoncePrefix &transmitNoncePrefixValue,
	const RDSAeadKey &receiveKeyValue,
	const RDSAeadNoncePrefix &receiveNoncePrefixValue)
{
	if (keyEpochValue == 0)
		return RDSAeadResult::InvalidArgumentAeadResult;
	ClearSensitiveBytes(m_transmitKey.data(), m_transmitKey.size());
	ClearSensitiveBytes(m_receiveKey.data(), m_receiveKey.size());
	ClearSensitiveBytes(
		m_transmitNoncePrefix.data(),
		m_transmitNoncePrefix.size());
	ClearSensitiveBytes(m_receiveNoncePrefix.data(), m_receiveNoncePrefix.size());
	m_keyEpoch = keyEpochValue;
	m_transmitKey = transmitKeyValue;
	m_transmitNoncePrefix = transmitNoncePrefixValue;
	m_receiveKey = receiveKeyValue;
	m_receiveNoncePrefix = receiveNoncePrefixValue;
	return RDSAeadResult::SuccessAeadResult;
}

bool RDSAeadKeyMaterial::isConfigured() const
{
	return m_keyEpoch != 0;
}

std::uint16_t RDSAeadKeyMaterial::keyEpoch() const
{
	return m_keyEpoch;
}

const RDSAeadKey &RDSAeadKeyMaterial::transmitKey() const
{
	return m_transmitKey;
}

const RDSAeadNoncePrefix &RDSAeadKeyMaterial::transmitNoncePrefix() const
{
	return m_transmitNoncePrefix;
}

const RDSAeadKey &RDSAeadKeyMaterial::receiveKey() const
{
	return m_receiveKey;
}

const RDSAeadNoncePrefix &RDSAeadKeyMaterial::receiveNoncePrefix() const
{
	return m_receiveNoncePrefix;
}

RDSAeadResult DeriveAeadKeyMaterial(
	const std::uint8_t *sharedSecret,
	std::size_t sharedSecretLength,
	const std::uint8_t *transcriptHash,
	std::size_t transcriptHashLength,
	const RDSRelaySessionId &sessionId,
	const RDSUdpRouteId &routeId,
	std::uint64_t generation,
	std::uint32_t conversationId,
	RDSDataEndpointRole role,
	std::uint16_t keyEpoch,
	RDSAeadKeyMaterial *keyMaterial)
{
	if (sharedSecret == nullptr || sharedSecretLength < SHA256_DIGEST_SIZE
		|| transcriptHash == nullptr || transcriptHashLength != SHA256_DIGEST_SIZE
		|| sessionId == RDSRelaySessionId() || routeId == RDSUdpRouteId()
		|| generation == 0 || conversationId == 0 || keyEpoch == 0
		|| keyMaterial == nullptr
		|| (role != RDSDataEndpointRole::ServerDataEndpointRole
			&& role != RDSDataEndpointRole::ClientDataEndpointRole))
		return RDSAeadResult::InvalidArgumentAeadResult;

	std::vector<std::uint8_t> info;
	info.reserve(
		AEAD_KEY_SCHEDULE_LABEL.size() + sessionId.size() + routeId.size()
		+ sizeof(generation) + sizeof(conversationId) + sizeof(keyEpoch));
	info.insert(info.end(), AEAD_KEY_SCHEDULE_LABEL.begin(), AEAD_KEY_SCHEDULE_LABEL.end());
	info.insert(info.end(), sessionId.begin(), sessionId.end());
	info.insert(info.end(), routeId.begin(), routeId.end());
	std::array<std::uint8_t, sizeof(generation)> encodedGeneration{};
	WriteUint64(generation, encodedGeneration.data());
	info.insert(info.end(), encodedGeneration.begin(), encodedGeneration.end());
	std::array<std::uint8_t, sizeof(conversationId)> encodedConversation{};
	WriteUint32(conversationId, encodedConversation.data());
	info.insert(info.end(), encodedConversation.begin(), encodedConversation.end());
	std::array<std::uint8_t, sizeof(keyEpoch)> encodedEpoch{};
	WriteUint16(keyEpoch, encodedEpoch.data());
	info.insert(info.end(), encodedEpoch.begin(), encodedEpoch.end());

	std::array<std::uint8_t, AEAD_DERIVED_MATERIAL_SIZE> derived{};
	const RDSHkdfResult derivationResult = DeriveHkdfSha256(
		sharedSecret,
		sharedSecretLength,
		transcriptHash,
		transcriptHashLength,
		info.data(),
		info.size(),
		derived.data(),
		derived.size());
	if (derivationResult != RDSHkdfResult::SuccessHkdfResult)
		return derivationResult == RDSHkdfResult::InvalidArgumentHkdfResult
			? RDSAeadResult::InvalidArgumentAeadResult
			: RDSAeadResult::CryptoProviderErrorAeadResult;

	RDSAeadKey serverToClientKey{};
	RDSAeadKey clientToServerKey{};
	RDSAeadNoncePrefix serverToClientNonce{};
	RDSAeadNoncePrefix clientToServerNonce{};
	std::size_t offset = 0;
	std::copy_n(derived.data() + offset, serverToClientKey.size(), serverToClientKey.data());
	offset += serverToClientKey.size();
	std::copy_n(derived.data() + offset, clientToServerKey.size(), clientToServerKey.data());
	offset += clientToServerKey.size();
	std::copy_n(
		derived.data() + offset,
		serverToClientNonce.size(),
		serverToClientNonce.data());
	offset += serverToClientNonce.size();
	std::copy_n(
		derived.data() + offset,
		clientToServerNonce.size(),
		clientToServerNonce.data());

	RDSAeadResult result = RDSAeadResult::SuccessAeadResult;
	if (role == RDSDataEndpointRole::ServerDataEndpointRole)
	{
		result = keyMaterial->set(
			keyEpoch,
			serverToClientKey,
			serverToClientNonce,
			clientToServerKey,
			clientToServerNonce);
	}
	else
	{
		result = keyMaterial->set(
			keyEpoch,
			clientToServerKey,
			clientToServerNonce,
			serverToClientKey,
			serverToClientNonce);
	}

	ClearSensitiveBytes(derived.data(), derived.size());
	ClearSensitiveBytes(serverToClientKey.data(), serverToClientKey.size());
	ClearSensitiveBytes(clientToServerKey.data(), clientToServerKey.size());
	ClearSensitiveBytes(serverToClientNonce.data(), serverToClientNonce.size());
	ClearSensitiveBytes(clientToServerNonce.data(), clientToServerNonce.size());
	return result;
}

class RDSAeadCodec::RDSAeadCodecData
{
public:
	RDSAeadCodecData();
	~RDSAeadCodecData();

	RDSAeadResult init(const RDSAeadKeyMaterial &keyMaterial);
	bool isInitialized() const;
	std::uint16_t keyEpoch() const;
	RDSAeadResult encrypt(RDSUdpEnvelope *envelope);
	RDSAeadResult decrypt(RDSUdpEnvelope *envelope);

private:
	RDSAeadCodecData(const RDSAeadCodecData &) = delete;
	RDSAeadCodecData &operator=(const RDSAeadCodecData &) = delete;

	RDSAlgorithmHandle m_algorithm;
	RDSKeyHandle m_transmitKey;
	RDSKeyHandle m_receiveKey;
	std::vector<std::uint8_t> m_transmitKeyObject;
	std::vector<std::uint8_t> m_receiveKeyObject;
	RDSAeadNoncePrefix m_transmitNoncePrefix;
	RDSAeadNoncePrefix m_receiveNoncePrefix;
	std::uint16_t m_keyEpoch;
	std::uint64_t m_lastTransmitSequence;
	RDSReplayWindow m_replayWindow;
};

RDSAeadCodec::RDSAeadCodecData::RDSAeadCodecData()
	: m_algorithm()
	, m_transmitKey()
	, m_receiveKey()
	, m_transmitKeyObject()
	, m_receiveKeyObject()
	, m_transmitNoncePrefix()
	, m_receiveNoncePrefix()
	, m_keyEpoch(0)
	, m_lastTransmitSequence(0)
	, m_replayWindow()
{
}

RDSAeadCodec::RDSAeadCodecData::~RDSAeadCodecData()
{
	m_transmitKey.reset();
	m_receiveKey.reset();
	ClearSensitiveBytes(m_transmitKeyObject.data(), m_transmitKeyObject.size());
	ClearSensitiveBytes(m_receiveKeyObject.data(), m_receiveKeyObject.size());
	ClearSensitiveBytes(
		m_transmitNoncePrefix.data(),
		m_transmitNoncePrefix.size());
	ClearSensitiveBytes(m_receiveNoncePrefix.data(), m_receiveNoncePrefix.size());
	m_keyEpoch = 0;
	m_lastTransmitSequence = 0;
}

RDSAeadResult RDSAeadCodec::RDSAeadCodecData::init(
	const RDSAeadKeyMaterial &keyMaterial)
{
	if (!keyMaterial.isConfigured() || isInitialized())
		return RDSAeadResult::InvalidArgumentAeadResult;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		&m_algorithm.value,
		BCRYPT_AES_ALGORITHM,
		nullptr,
		0)))
		return RDSAeadResult::CryptoProviderErrorAeadResult;
	wchar_t chainingMode[] = BCRYPT_CHAIN_MODE_GCM;
	if (!BCRYPT_SUCCESS(BCryptSetProperty(
		m_algorithm.value,
		BCRYPT_CHAINING_MODE,
		reinterpret_cast<PUCHAR>(chainingMode),
		sizeof(chainingMode),
		0))
		|| !SupportsRequiredTagLength(m_algorithm.value)
		|| !InitializeAesKey(
			m_algorithm.value,
			keyMaterial.transmitKey(),
			&m_transmitKeyObject,
			&m_transmitKey)
		|| !InitializeAesKey(
			m_algorithm.value,
			keyMaterial.receiveKey(),
			&m_receiveKeyObject,
			&m_receiveKey))
	{
		m_transmitKey.reset();
		m_receiveKey.reset();
		ClearSensitiveBytes(m_transmitKeyObject.data(), m_transmitKeyObject.size());
		ClearSensitiveBytes(m_receiveKeyObject.data(), m_receiveKeyObject.size());
		m_transmitKeyObject.clear();
		m_receiveKeyObject.clear();
		m_algorithm.reset();
		return RDSAeadResult::CryptoProviderErrorAeadResult;
	}
	m_transmitNoncePrefix = keyMaterial.transmitNoncePrefix();
	m_receiveNoncePrefix = keyMaterial.receiveNoncePrefix();
	m_keyEpoch = keyMaterial.keyEpoch();
	return RDSAeadResult::SuccessAeadResult;
}

bool RDSAeadCodec::RDSAeadCodecData::isInitialized() const
{
	return m_algorithm.value != nullptr && m_transmitKey.value != nullptr
		&& m_receiveKey.value != nullptr && m_keyEpoch != 0;
}

std::uint16_t RDSAeadCodec::RDSAeadCodecData::keyEpoch() const
{
	return m_keyEpoch;
}

RDSAeadResult RDSAeadCodec::RDSAeadCodecData::encrypt(
	RDSUdpEnvelope *envelope)
{
	if (!isInitialized())
		return RDSAeadResult::NotInitializedAeadResult;
	if (envelope == nullptr || !IsProtectedPacket(envelope->type)
		|| envelope->sequence == 0 || envelope->payload.empty()
		|| envelope->payload.size() > UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE - AEAD_TAG_SIZE
		|| envelope->payload.size() > (std::numeric_limits<ULONG>::max)())
		return RDSAeadResult::InvalidArgumentAeadResult;
	if (envelope->sequence <= m_lastTransmitSequence)
		return RDSAeadResult::NonceReuseRejectedAeadResult;

	RDSUdpEnvelope protectedEnvelope = *envelope;
	protectedEnvelope.flags = m_keyEpoch;
	protectedEnvelope.payload.assign(envelope->payload.size() + AEAD_TAG_SIZE, 0);
	std::array<std::uint8_t, UDP_ENVELOPE_HEADER_SIZE> header{};
	if (!BuildAuthenticatedHeader(protectedEnvelope, &header))
		return RDSAeadResult::InvalidArgumentAeadResult;

	std::vector<std::uint8_t> ciphertext(envelope->payload.size());
	std::array<std::uint8_t, AEAD_TAG_SIZE> tag{};
	std::array<std::uint8_t, AEAD_NONCE_SIZE> nonce = BuildNonce(
		m_transmitNoncePrefix,
		envelope->sequence);
	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authenticationInfo;
	BCRYPT_INIT_AUTH_MODE_INFO(authenticationInfo);
	authenticationInfo.pbNonce = nonce.data();
	authenticationInfo.cbNonce = static_cast<ULONG>(nonce.size());
	authenticationInfo.pbAuthData = header.data();
	authenticationInfo.cbAuthData = static_cast<ULONG>(header.size());
	authenticationInfo.pbTag = tag.data();
	authenticationInfo.cbTag = static_cast<ULONG>(tag.size());
	ULONG encryptedLength = 0;
	const NTSTATUS status = BCryptEncrypt(
		m_transmitKey.value,
		const_cast<PUCHAR>(envelope->payload.data()),
		static_cast<ULONG>(envelope->payload.size()),
		&authenticationInfo,
		nullptr,
		0,
		ciphertext.data(),
		static_cast<ULONG>(ciphertext.size()),
		&encryptedLength,
		0);
	if (!BCRYPT_SUCCESS(status) || encryptedLength != ciphertext.size())
		return RDSAeadResult::CryptoProviderErrorAeadResult;

	protectedEnvelope.payload.assign(ciphertext.begin(), ciphertext.end());
	protectedEnvelope.payload.insert(
		protectedEnvelope.payload.end(),
		tag.begin(),
		tag.end());
	m_lastTransmitSequence = envelope->sequence;
	*envelope = std::move(protectedEnvelope);
	return RDSAeadResult::SuccessAeadResult;
}

RDSAeadResult RDSAeadCodec::RDSAeadCodecData::decrypt(
	RDSUdpEnvelope *envelope)
{
	if (!isInitialized())
		return RDSAeadResult::NotInitializedAeadResult;
	if (envelope == nullptr || !IsProtectedPacket(envelope->type)
		|| envelope->sequence == 0 || envelope->payload.size() <= AEAD_TAG_SIZE
		|| envelope->payload.size() > UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE)
		return RDSAeadResult::InvalidArgumentAeadResult;
	if (envelope->flags != m_keyEpoch)
		return RDSAeadResult::WrongKeyEpochAeadResult;
	if (!m_replayWindow.canAccept(envelope->sequence))
		return RDSAeadResult::ReplayRejectedAeadResult;

	std::array<std::uint8_t, UDP_ENVELOPE_HEADER_SIZE> header{};
	if (!BuildAuthenticatedHeader(*envelope, &header))
		return RDSAeadResult::InvalidArgumentAeadResult;
	const std::size_t ciphertextLength = envelope->payload.size() - AEAD_TAG_SIZE;
	if (ciphertextLength > (std::numeric_limits<ULONG>::max)())
		return RDSAeadResult::InvalidArgumentAeadResult;
	std::vector<std::uint8_t> plaintext(ciphertextLength);
	std::array<std::uint8_t, AEAD_TAG_SIZE> tag{};
	std::copy_n(
		envelope->payload.data() + ciphertextLength,
		tag.size(),
		tag.data());
	std::array<std::uint8_t, AEAD_NONCE_SIZE> nonce = BuildNonce(
		m_receiveNoncePrefix,
		envelope->sequence);
	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authenticationInfo;
	BCRYPT_INIT_AUTH_MODE_INFO(authenticationInfo);
	authenticationInfo.pbNonce = nonce.data();
	authenticationInfo.cbNonce = static_cast<ULONG>(nonce.size());
	authenticationInfo.pbAuthData = header.data();
	authenticationInfo.cbAuthData = static_cast<ULONG>(header.size());
	authenticationInfo.pbTag = tag.data();
	authenticationInfo.cbTag = static_cast<ULONG>(tag.size());
	ULONG decryptedLength = 0;
	const NTSTATUS status = BCryptDecrypt(
		m_receiveKey.value,
		envelope->payload.data(),
		static_cast<ULONG>(ciphertextLength),
		&authenticationInfo,
		nullptr,
		0,
		plaintext.data(),
		static_cast<ULONG>(plaintext.size()),
		&decryptedLength,
		0);
	if (!BCRYPT_SUCCESS(status) || decryptedLength != plaintext.size())
	{
		ClearSensitiveBytes(plaintext.data(), plaintext.size());
		return RDSAeadResult::AuthenticationFailedAeadResult;
	}

	m_replayWindow.accept(envelope->sequence);
	envelope->flags = 0;
	envelope->payload = std::move(plaintext);
	return RDSAeadResult::SuccessAeadResult;
}

RDSAeadCodec::RDSAeadCodec()
	: m_data(std::make_unique<RDSAeadCodecData>())
{
}

RDSAeadCodec::~RDSAeadCodec() = default;

RDSAeadResult RDSAeadCodec::init(const RDSAeadKeyMaterial &keyMaterial)
{
	return m_data->init(keyMaterial);
}

bool RDSAeadCodec::isInitialized() const
{
	return m_data->isInitialized();
}

std::uint16_t RDSAeadCodec::keyEpoch() const
{
	return m_data->keyEpoch();
}

RDSAeadResult RDSAeadCodec::encrypt(RDSUdpEnvelope *envelope)
{
	return m_data->encrypt(envelope);
}

RDSAeadResult RDSAeadCodec::decrypt(RDSUdpEnvelope *envelope)
{
	return m_data->decrypt(envelope);
}

namespace
{
constexpr std::array<std::uint8_t, 4> CHANNEL_AEAD_MAGIC = {'R', 'F', 'E', '1'};
constexpr std::size_t CHANNEL_AEAD_HEADER_SIZE = 4 + 8;

std::uint64_t ReadUint64Be(const std::uint8_t *source)
{
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint64_t>(source[index]);
	return value;
}

std::array<std::uint8_t, 38> BuildChannelAad(
	const RDSRelaySessionId &sessionId,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	std::uint64_t sequence)
{
	std::array<std::uint8_t, 38> aad{};
	std::size_t offset = 0;
	std::copy(CHANNEL_AEAD_MAGIC.begin(), CHANNEL_AEAD_MAGIC.end(), aad.begin() + offset);
	offset += CHANNEL_AEAD_MAGIC.size();
	std::copy(sessionId.begin(), sessionId.end(), aad.begin() + offset);
	offset += sessionId.size();
	WriteUint16(static_cast<std::uint16_t>(messageType), aad.data() + offset);
	offset += sizeof(std::uint16_t);
	WriteUint64(requestId, aad.data() + offset);
	offset += sizeof(requestId);
	WriteUint64(sequence, aad.data() + offset);
	return aad;
}
} // namespace

class RDSChannelAead::RDSChannelAeadData
{
public:
	RDSChannelAeadData()
		: m_algorithm()
		, m_transmitKey()
		, m_receiveKey()
		, m_transmitKeyObject()
		, m_receiveKeyObject()
		, m_transmitNoncePrefix()
		, m_receiveNoncePrefix()
		, m_transmitSequence(0)
		, m_lastReceiveSequence(0)
	{
	}

	~RDSChannelAeadData()
	{
		m_transmitKey.reset();
		m_receiveKey.reset();
		ClearSensitiveBytes(m_transmitKeyObject.data(), m_transmitKeyObject.size());
		ClearSensitiveBytes(m_receiveKeyObject.data(), m_receiveKeyObject.size());
		ClearSensitiveBytes(m_transmitNoncePrefix.data(), m_transmitNoncePrefix.size());
		ClearSensitiveBytes(m_receiveNoncePrefix.data(), m_receiveNoncePrefix.size());
		m_transmitSequence = 0;
		m_lastReceiveSequence = 0;
	}

	RDSAeadResult init(const RDSAeadKeyMaterial &keyMaterial)
	{
		if (!keyMaterial.isConfigured() || isInitialized())
			return RDSAeadResult::InvalidArgumentAeadResult;
		if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
			&m_algorithm.value,
			BCRYPT_AES_ALGORITHM,
			nullptr,
			0)))
			return RDSAeadResult::CryptoProviderErrorAeadResult;
		wchar_t chainingMode[] = BCRYPT_CHAIN_MODE_GCM;
		if (!BCRYPT_SUCCESS(BCryptSetProperty(
			m_algorithm.value,
			BCRYPT_CHAINING_MODE,
			reinterpret_cast<PUCHAR>(chainingMode),
			sizeof(chainingMode),
			0))
			|| !SupportsRequiredTagLength(m_algorithm.value)
			|| !InitializeAesKey(
				m_algorithm.value,
				keyMaterial.transmitKey(),
				&m_transmitKeyObject,
				&m_transmitKey)
			|| !InitializeAesKey(
				m_algorithm.value,
				keyMaterial.receiveKey(),
				&m_receiveKeyObject,
				&m_receiveKey))
		{
			m_transmitKey.reset();
			m_receiveKey.reset();
			ClearSensitiveBytes(m_transmitKeyObject.data(), m_transmitKeyObject.size());
			ClearSensitiveBytes(m_receiveKeyObject.data(), m_receiveKeyObject.size());
			m_transmitKeyObject.clear();
			m_receiveKeyObject.clear();
			m_algorithm.reset();
			return RDSAeadResult::CryptoProviderErrorAeadResult;
		}
		m_transmitNoncePrefix = keyMaterial.transmitNoncePrefix();
		m_receiveNoncePrefix = keyMaterial.receiveNoncePrefix();
		return RDSAeadResult::SuccessAeadResult;
	}

	bool isInitialized() const
	{
		return m_algorithm.value != nullptr && m_transmitKey.value != nullptr
			&& m_receiveKey.value != nullptr;
	}

	RDSAeadResult encrypt(
		const RDSRelaySessionId &sessionId,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &plaintext,
		std::vector<std::uint8_t> *ciphertext)
	{
		if (!isInitialized())
			return RDSAeadResult::NotInitializedAeadResult;
		if (ciphertext == nullptr || sessionId == RDSRelaySessionId()
			|| plaintext.size() > (std::numeric_limits<ULONG>::max)() - CHANNEL_AEAD_OVERHEAD_SIZE)
			return RDSAeadResult::InvalidArgumentAeadResult;
		if (m_transmitSequence == (std::numeric_limits<std::uint64_t>::max)())
			return RDSAeadResult::NonceReuseRejectedAeadResult;

		const std::uint64_t sequence = m_transmitSequence + 1U;
		auto aad = BuildChannelAad(sessionId, messageType, requestId, sequence);
		auto nonce = BuildNonce(m_transmitNoncePrefix, sequence);
		std::array<std::uint8_t, AEAD_TAG_SIZE> tag{};
		std::vector<std::uint8_t> output(CHANNEL_AEAD_HEADER_SIZE + plaintext.size() + AEAD_TAG_SIZE, 0);
		std::copy(CHANNEL_AEAD_MAGIC.begin(), CHANNEL_AEAD_MAGIC.end(), output.begin());
		WriteUint64(sequence, output.data() + CHANNEL_AEAD_MAGIC.size());

		std::uint8_t dummy = 0;
		PUCHAR inputPointer = plaintext.empty() ? &dummy : const_cast<PUCHAR>(plaintext.data());
		PUCHAR outputPointer = plaintext.empty() ? &dummy : output.data() + CHANNEL_AEAD_HEADER_SIZE;
		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
		BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
		authInfo.pbNonce = nonce.data();
		authInfo.cbNonce = static_cast<ULONG>(nonce.size());
		authInfo.pbAuthData = aad.data();
		authInfo.cbAuthData = static_cast<ULONG>(aad.size());
		authInfo.pbTag = tag.data();
		authInfo.cbTag = static_cast<ULONG>(tag.size());
		ULONG encryptedLength = 0;
		const NTSTATUS status = BCryptEncrypt(
			m_transmitKey.value,
			inputPointer,
			static_cast<ULONG>(plaintext.size()),
			&authInfo,
			nullptr,
			0,
			outputPointer,
			static_cast<ULONG>(plaintext.size()),
			&encryptedLength,
			0);
		if (!BCRYPT_SUCCESS(status) || encryptedLength != plaintext.size())
			return RDSAeadResult::CryptoProviderErrorAeadResult;

		std::copy(tag.begin(), tag.end(), output.begin() + CHANNEL_AEAD_HEADER_SIZE + plaintext.size());
		m_transmitSequence = sequence;
		*ciphertext = std::move(output);
		return RDSAeadResult::SuccessAeadResult;
	}

	RDSAeadResult decrypt(
		const RDSRelaySessionId &sessionId,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &ciphertext,
		std::vector<std::uint8_t> *plaintext)
	{
		if (!isInitialized())
			return RDSAeadResult::NotInitializedAeadResult;
		if (plaintext == nullptr || sessionId == RDSRelaySessionId()
			|| ciphertext.size() < CHANNEL_AEAD_OVERHEAD_SIZE
			|| !std::equal(CHANNEL_AEAD_MAGIC.begin(), CHANNEL_AEAD_MAGIC.end(), ciphertext.begin()))
			return RDSAeadResult::AuthenticationFailedAeadResult;
		const std::uint64_t sequence = ReadUint64Be(ciphertext.data() + CHANNEL_AEAD_MAGIC.size());
		if (sequence == 0 || sequence <= m_lastReceiveSequence)
			return RDSAeadResult::ReplayRejectedAeadResult;

		const std::size_t payloadLength = ciphertext.size() - CHANNEL_AEAD_OVERHEAD_SIZE;
		if (payloadLength > (std::numeric_limits<ULONG>::max)())
			return RDSAeadResult::InvalidArgumentAeadResult;

		auto aad = BuildChannelAad(sessionId, messageType, requestId, sequence);
		auto nonce = BuildNonce(m_receiveNoncePrefix, sequence);
		std::array<std::uint8_t, AEAD_TAG_SIZE> tag{};
		std::copy_n(ciphertext.data() + CHANNEL_AEAD_HEADER_SIZE + payloadLength, tag.size(), tag.data());
		std::vector<std::uint8_t> output(payloadLength);
		std::uint8_t dummy = 0;
		PUCHAR inputPointer = payloadLength == 0 ? &dummy : const_cast<PUCHAR>(ciphertext.data() + CHANNEL_AEAD_HEADER_SIZE);
		PUCHAR outputPointer = payloadLength == 0 ? &dummy : output.data();
		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
		BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
		authInfo.pbNonce = nonce.data();
		authInfo.cbNonce = static_cast<ULONG>(nonce.size());
		authInfo.pbAuthData = aad.data();
		authInfo.cbAuthData = static_cast<ULONG>(aad.size());
		authInfo.pbTag = tag.data();
		authInfo.cbTag = static_cast<ULONG>(tag.size());
		ULONG decryptedLength = 0;
		const NTSTATUS status = BCryptDecrypt(
			m_receiveKey.value,
			inputPointer,
			static_cast<ULONG>(payloadLength),
			&authInfo,
			nullptr,
			0,
			outputPointer,
			static_cast<ULONG>(payloadLength),
			&decryptedLength,
			0);
		if (!BCRYPT_SUCCESS(status) || decryptedLength != payloadLength)
		{
			ClearSensitiveBytes(output.data(), output.size());
			return RDSAeadResult::AuthenticationFailedAeadResult;
		}
		m_lastReceiveSequence = sequence;
		*plaintext = std::move(output);
		return RDSAeadResult::SuccessAeadResult;
	}

private:
	RDSChannelAeadData(const RDSChannelAeadData &) = delete;
	RDSChannelAeadData &operator=(const RDSChannelAeadData &) = delete;

	RDSAlgorithmHandle m_algorithm;
	RDSKeyHandle m_transmitKey;
	RDSKeyHandle m_receiveKey;
	std::vector<std::uint8_t> m_transmitKeyObject;
	std::vector<std::uint8_t> m_receiveKeyObject;
	RDSAeadNoncePrefix m_transmitNoncePrefix;
	RDSAeadNoncePrefix m_receiveNoncePrefix;
	std::uint64_t m_transmitSequence;
	std::uint64_t m_lastReceiveSequence;
};

RDSChannelAead::RDSChannelAead()
	: m_data(std::make_unique<RDSChannelAeadData>())
{
}

RDSChannelAead::~RDSChannelAead() = default;

RDSAeadResult RDSChannelAead::init(const RDSAeadKeyMaterial &keyMaterial)
{
	return m_data->init(keyMaterial);
}

bool RDSChannelAead::isInitialized() const
{
	return m_data->isInitialized();
}

RDSAeadResult RDSChannelAead::encrypt(
	const RDSRelaySessionId &sessionId,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const std::vector<std::uint8_t> &plaintext,
	std::vector<std::uint8_t> *ciphertext)
{
	return m_data->encrypt(sessionId, messageType, requestId, plaintext, ciphertext);
}

RDSAeadResult RDSChannelAead::decrypt(
	const RDSRelaySessionId &sessionId,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const std::vector<std::uint8_t> &ciphertext,
	std::vector<std::uint8_t> *plaintext)
{
	return m_data->decrypt(sessionId, messageType, requestId, ciphertext, plaintext);
}

} // namespace remote
