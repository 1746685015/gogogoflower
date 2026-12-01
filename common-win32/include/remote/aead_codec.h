/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Protect KCP datagrams with direction-separated AES-256-GCM keys.
 */

#ifndef REMOTE_AEAD_CODEC_H_
#define REMOTE_AEAD_CODEC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "remote/data_offer.h"
#include "remote/relay_protocol.h"
#include "remote/udp_envelope.h"

namespace remote
{

constexpr std::size_t AEAD_KEY_SIZE = 32;
constexpr std::size_t AEAD_NONCE_PREFIX_SIZE = 4;
constexpr std::size_t AEAD_NONCE_SIZE = 12;
constexpr std::size_t AEAD_TAG_SIZE = 16;
constexpr std::size_t AEAD_REPLAY_WINDOW_SIZE = 128;
using RDSAeadKey = std::array<std::uint8_t, AEAD_KEY_SIZE>;
using RDSAeadNoncePrefix = std::array<std::uint8_t, AEAD_NONCE_PREFIX_SIZE>;

enum class RDSAeadResult
{
	SuccessAeadResult = 0,
	InvalidArgumentAeadResult,
	NotInitializedAeadResult,
	WrongKeyEpochAeadResult,
	NonceReuseRejectedAeadResult,
	ReplayRejectedAeadResult,
	AuthenticationFailedAeadResult,
	CryptoProviderErrorAeadResult
};

class RDSAeadKeyMaterial final
{
public:
	RDSAeadKeyMaterial();
	~RDSAeadKeyMaterial();
	RDSAeadKeyMaterial(RDSAeadKeyMaterial &&other) noexcept;
	RDSAeadKeyMaterial &operator=(RDSAeadKeyMaterial &&other) noexcept;

	RDSAeadResult set(
		std::uint16_t keyEpoch,
		const RDSAeadKey &transmitKey,
		const RDSAeadNoncePrefix &transmitNoncePrefix,
		const RDSAeadKey &receiveKey,
		const RDSAeadNoncePrefix &receiveNoncePrefix);
	bool isConfigured() const;
	std::uint16_t keyEpoch() const;
	const RDSAeadKey &transmitKey() const;
	const RDSAeadNoncePrefix &transmitNoncePrefix() const;
	const RDSAeadKey &receiveKey() const;
	const RDSAeadNoncePrefix &receiveNoncePrefix() const;
	void clear();

private:
	RDSAeadKeyMaterial(const RDSAeadKeyMaterial &) = delete;
	RDSAeadKeyMaterial &operator=(const RDSAeadKeyMaterial &) = delete;

	std::uint16_t m_keyEpoch;
	RDSAeadKey m_transmitKey;
	RDSAeadNoncePrefix m_transmitNoncePrefix;
	RDSAeadKey m_receiveKey;
	RDSAeadNoncePrefix m_receiveNoncePrefix;
};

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
	RDSAeadKeyMaterial *keyMaterial);

class RDSAeadCodec final
{
public:
	RDSAeadCodec();
	~RDSAeadCodec();

	RDSAeadResult init(const RDSAeadKeyMaterial &keyMaterial);
	bool isInitialized() const;
	std::uint16_t keyEpoch() const;
	RDSAeadResult encrypt(RDSUdpEnvelope *envelope);
	RDSAeadResult decrypt(RDSUdpEnvelope *envelope);

private:
	class RDSAeadCodecData;

	RDSAeadCodec(const RDSAeadCodec &) = delete;
	RDSAeadCodec &operator=(const RDSAeadCodec &) = delete;

	std::unique_ptr<RDSAeadCodecData> m_data;
};

constexpr std::size_t CHANNEL_AEAD_OVERHEAD_SIZE = 4 + 8 + AEAD_TAG_SIZE;

// Ordered per-session AES-256-GCM cipher for end-to-end encrypted Relay task payloads (e.g., file sessions).
class RDSChannelAead final
{
public:
	RDSChannelAead();
	~RDSChannelAead();

	RDSAeadResult init(const RDSAeadKeyMaterial &keyMaterial);
	bool isInitialized() const;
	RDSAeadResult encrypt(
		const RDSRelaySessionId &sessionId,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &plaintext,
		std::vector<std::uint8_t> *ciphertext);
	RDSAeadResult decrypt(
		const RDSRelaySessionId &sessionId,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &ciphertext,
		std::vector<std::uint8_t> *plaintext);

private:
	class RDSChannelAeadData;

	RDSChannelAead(const RDSChannelAead &) = delete;
	RDSChannelAead &operator=(const RDSChannelAead &) = delete;

	std::unique_ptr<RDSChannelAeadData> m_data;
};

} // namespace remote

#endif // REMOTE_AEAD_CODEC_H_
