/*
 * File: rotating_aead_codec.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Apply HKDF traffic-key updates with bounded authenticated epoch transitions.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rotating_aead_codec.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <vector>

#include "remote/hkdf_sha256.h"

namespace remote
{
RDSRotatingAeadCodec::RDSRotatingAeadCodec()
	: m_route()
	, m_generation(0)
	, m_transmitMaterial()
	, m_receiveMaterial()
	, m_nextReceiveMaterial()
	, m_transmit()
	, m_receive()
	, m_nextReceive()
	, m_previousReceive()
	, m_previousEpoch(0)
	, m_previousSince(0)
	, m_lastTransmitSequence(0)
	, m_highestReceiveSequence(0)
{
}

RDSRotatingAeadCodec::~RDSRotatingAeadCodec() = default;

RDSAeadResult RDSRotatingAeadCodec::init(
	const RDSAeadKeyMaterial &material, const RDSUdpRouteId &route, std::uint64_t generation)
{
	if (!material.isConfigured() || m_transmit || route == RDSUdpRouteId() || generation == 0)
		return RDSAeadResult::InvalidArgumentAeadResult;
	m_route = route;
	m_generation = generation;
	// Each codec owns only the secret for its direction. Unused direction slots are zeroed.
	m_transmitMaterial.set(material.keyEpoch(), material.transmitKey(), material.transmitNoncePrefix(), {}, {});
	m_receiveMaterial.set(material.keyEpoch(), {}, {}, material.receiveKey(), material.receiveNoncePrefix());
	auto transmit = std::make_unique<RDSAeadCodec>();
	auto receive = std::make_unique<RDSAeadCodec>();
	if (transmit->init(m_transmitMaterial) != RDSAeadResult::SuccessAeadResult
		|| receive->init(m_receiveMaterial) != RDSAeadResult::SuccessAeadResult)
	{
		m_transmitMaterial.clear();
		m_receiveMaterial.clear();
		return RDSAeadResult::CryptoProviderErrorAeadResult;
	}
	m_transmit = std::move(transmit);
	m_receive = std::move(receive);
	return RDSAeadResult::SuccessAeadResult;
}

RDSAeadResult RDSRotatingAeadCodec::deriveNext(
	const RDSAeadKeyMaterial &current, bool transmit, RDSAeadKeyMaterial *next)
{
	if (!current.isConfigured() || current.keyEpoch() == (std::numeric_limits<std::uint16_t>::max)())
		return RDSAeadResult::WrongKeyEpochAeadResult;
	constexpr char UPDATE_LABEL[] = "gogogoflower-kcp-traffic-update-v1";
	std::vector<std::uint8_t> info(UPDATE_LABEL, UPDATE_LABEL + sizeof(UPDATE_LABEL) - 1);
	info.insert(info.end(), m_route.begin(), m_route.end());
	for (int shift = 56; shift >= 0; shift -= 8)
		info.push_back(static_cast<std::uint8_t>(m_generation >> shift));
	const auto epoch = static_cast<std::uint16_t>(current.keyEpoch() + 1);
	info.push_back(static_cast<std::uint8_t>(epoch >> 8));
	info.push_back(static_cast<std::uint8_t>(epoch));
	const auto &key = transmit ? current.transmitKey() : current.receiveKey();
	const auto &prefix = transmit ? current.transmitNoncePrefix() : current.receiveNoncePrefix();
	std::array<std::uint8_t, AEAD_KEY_SIZE + AEAD_NONCE_PREFIX_SIZE> derived{};
	if (DeriveHkdfSha256(key.data(), key.size(), prefix.data(), prefix.size(), info.data(), info.size(),
		derived.data(), derived.size()) != RDSHkdfResult::SuccessHkdfResult)
	{
		SecureZeroMemory(derived.data(), derived.size());
		return RDSAeadResult::CryptoProviderErrorAeadResult;
	}
	RDSAeadKey nextKey{};
	RDSAeadNoncePrefix nextPrefix{};
	std::copy_n(derived.begin(), nextKey.size(), nextKey.begin());
	std::copy_n(derived.begin() + nextKey.size(), nextPrefix.size(), nextPrefix.begin());
	const auto result = transmit ? next->set(epoch, nextKey, nextPrefix, {}, {})
		: next->set(epoch, {}, {}, nextKey, nextPrefix);
	SecureZeroMemory(derived.data(), derived.size());
	SecureZeroMemory(nextKey.data(), nextKey.size());
	SecureZeroMemory(nextPrefix.data(), nextPrefix.size());
	return result;
}

RDSAeadResult RDSRotatingAeadCodec::encrypt(RDSUdpEnvelope *envelope)
{
	if (!m_transmit)
		return RDSAeadResult::NotInitializedAeadResult;
	if (envelope == nullptr || envelope->routeId != m_route || envelope->generation != m_generation)
		return RDSAeadResult::InvalidArgumentAeadResult;
	if (envelope->sequence <= m_lastTransmitSequence)
		return RDSAeadResult::NonceReuseRejectedAeadResult;
	const auto result = m_transmit->encrypt(envelope);
	if (result == RDSAeadResult::SuccessAeadResult)
		m_lastTransmitSequence = envelope->sequence;
	return result;
}

void RDSRotatingAeadCodec::retirePreviousKey(std::uint32_t now)
{
	if (m_previousReceive && now - m_previousSince >= 3000U)
	{
		m_previousReceive.reset();
		m_previousEpoch = 0;
	}
}

RDSAeadResult RDSRotatingAeadCodec::decrypt(RDSUdpEnvelope *envelope, std::uint32_t now)
{
	if (!m_receive)
		return RDSAeadResult::NotInitializedAeadResult;
	if (envelope == nullptr || envelope->routeId != m_route || envelope->generation != m_generation)
		return RDSAeadResult::InvalidArgumentAeadResult;
	retirePreviousKey(now);
	RDSAeadCodec *codec = nullptr;
	bool advance = false;
	if (envelope->flags == receiveEpoch())
		codec = m_receive.get();
	else if (m_previousReceive && envelope->flags == m_previousEpoch)
		codec = m_previousReceive.get();
	else if (m_nextReceive && envelope->flags == m_nextReceiveMaterial.keyEpoch()
		&& envelope->sequence > m_highestReceiveSequence)
	{
		codec = m_nextReceive.get();
		advance = true;
	}
	if (codec == nullptr)
		return RDSAeadResult::WrongKeyEpochAeadResult;
	const auto result = codec->decrypt(envelope);
	if (result != RDSAeadResult::SuccessAeadResult)
		return result;
	m_highestReceiveSequence = (std::max)(m_highestReceiveSequence, envelope->sequence);
	if (advance)
	{
		m_previousEpoch = receiveEpoch();
		m_previousSince = now;
		m_previousReceive = std::move(m_receive);
		m_receive = std::move(m_nextReceive);
		m_receiveMaterial = std::move(m_nextReceiveMaterial);
	}
	return RDSAeadResult::SuccessAeadResult;
}

RDSAeadResult RDSRotatingAeadCodec::prepareReceiveEpoch(std::uint16_t epoch)
{
	if (!m_receive || epoch == 0)
		return RDSAeadResult::InvalidArgumentAeadResult;
	if (epoch == receiveEpoch() || (m_nextReceive && epoch == m_nextReceiveMaterial.keyEpoch()))
		return RDSAeadResult::SuccessAeadResult;
	if (m_previousReceive || epoch != static_cast<unsigned int>(receiveEpoch()) + 1)
		return RDSAeadResult::WrongKeyEpochAeadResult;
	RDSAeadKeyMaterial next;
	auto result = deriveNext(m_receiveMaterial, false, &next);
	if (result != RDSAeadResult::SuccessAeadResult)
		return result;
	auto codec = std::make_unique<RDSAeadCodec>();
	result = codec->init(next);
	if (result == RDSAeadResult::SuccessAeadResult)
	{
		m_nextReceiveMaterial = std::move(next);
		m_nextReceive = std::move(codec);
	}
	return result;
}

RDSAeadResult RDSRotatingAeadCodec::advanceTransmitEpoch(std::uint16_t epoch)
{
	if (!m_transmit || epoch == 0 || epoch != static_cast<unsigned int>(transmitEpoch()) + 1)
		return RDSAeadResult::WrongKeyEpochAeadResult;
	RDSAeadKeyMaterial next;
	auto result = deriveNext(m_transmitMaterial, true, &next);
	if (result != RDSAeadResult::SuccessAeadResult)
		return result;
	auto codec = std::make_unique<RDSAeadCodec>();
	result = codec->init(next);
	if (result == RDSAeadResult::SuccessAeadResult)
	{
		m_transmit = std::move(codec);
		m_transmitMaterial = std::move(next);
	}
	return result;
}

std::uint16_t RDSRotatingAeadCodec::transmitEpoch() const
{
	return m_transmitMaterial.keyEpoch();
}

std::uint16_t RDSRotatingAeadCodec::receiveEpoch() const
{
	return m_receiveMaterial.keyEpoch();
}
}
