/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement HMAC-SHA256 binding and readiness authentication.
 */

#include "remote/data_plane_auth.h"

#include <algorithm>
#include <array>
#include <vector>

#include "remote/crypto_hash.h"

namespace
{

constexpr std::size_t DATA_HELLO_PREFIX_SIZE = 1U + remote::DATA_PLANE_NONCE_SIZE;
constexpr std::size_t DATA_HELLO_PAYLOAD_SIZE =
	DATA_HELLO_PREFIX_SIZE + remote::DATA_PLANE_MAC_SIZE;
constexpr std::size_t DATA_READY_PREFIX_SIZE = 1;
constexpr std::size_t DATA_READY_PAYLOAD_SIZE =
	DATA_READY_PREFIX_SIZE + remote::DATA_PLANE_MAC_SIZE;

bool IsAllZero(const std::uint8_t *data, std::size_t length)
{
	return data == nullptr || std::all_of(
		data,
		data + length,
		[](std::uint8_t value)
		{
			return value == 0;
		});
}

bool IsOfferUsable(const remote::RDSDataOffer &offer)
{
	return (offer.role == remote::RDSDataEndpointRole::ServerDataEndpointRole
			|| offer.role == remote::RDSDataEndpointRole::ClientDataEndpointRole)
		&& offer.generation != 0
		&& offer.conversationId != 0
		&& !IsAllZero(offer.routeId.data(), offer.routeId.size())
		&& !IsAllZero(offer.bindingKey.data(), offer.bindingKey.size());
}

remote::RDSDataPlaneAuthResult BuildAuthenticatedPacket(
	const remote::RDSDataOffer &offer,
	remote::RDSUdpPacketType packetType,
	const std::uint8_t *prefix,
	std::size_t prefixLength,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet)
{
	if (packet == nullptr || prefix == nullptr || prefixLength == 0
		|| sequence == 0 || !IsOfferUsable(offer))
		return remote::RDSDataPlaneAuthResult::InvalidArgumentDataPlaneAuthResult;

	remote::RDSUdpEnvelope envelope;
	envelope.type = packetType;
	envelope.routeId = offer.routeId;
	envelope.generation = offer.generation;
	envelope.sequence = sequence;
	envelope.payload.assign(prefixLength + remote::DATA_PLANE_MAC_SIZE, 0);
	std::copy_n(prefix, prefixLength, envelope.payload.begin());
	if (remote::EncodeUdpEnvelope(envelope, packet)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		return remote::RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;

	std::array<std::uint8_t, remote::DATA_PLANE_MAC_SIZE> digest{};
	const std::size_t authenticatedLength =
		remote::UDP_ENVELOPE_HEADER_SIZE + prefixLength;
	if (remote::ComputeHmacSha256(
		offer.bindingKey.data(),
		offer.bindingKey.size(),
		packet->data(),
		authenticatedLength,
		&digest) != remote::RDSCryptoHashResult::SuccessCryptoHashResult)
		return remote::RDSDataPlaneAuthResult::CryptoErrorDataPlaneAuthResult;
	std::copy(
		digest.begin(),
		digest.end(),
		envelope.payload.begin() + prefixLength);
	if (remote::EncodeUdpEnvelope(envelope, packet)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		return remote::RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;
	return remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult;
}

} // namespace

namespace remote
{

RDSDataPlaneAuthResult BuildDataHello(
	const RDSDataOffer &offer,
	const RDSDataPlaneNonce &nonce,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet)
{
	if (IsAllZero(nonce.data(), nonce.size()))
		return RDSDataPlaneAuthResult::InvalidArgumentDataPlaneAuthResult;
	std::array<std::uint8_t, DATA_HELLO_PREFIX_SIZE> prefix{};
	prefix[0] = static_cast<std::uint8_t>(offer.role);
	std::copy(nonce.begin(), nonce.end(), prefix.begin() + 1);
	return BuildAuthenticatedPacket(
		offer,
		RDSUdpPacketType::DataHelloUdpPacketType,
		prefix.data(),
		prefix.size(),
		sequence,
		packet);
}

RDSDataPlaneAuthResult BuildDataReady(
	const RDSDataOffer &offer,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet)
{
	const std::uint8_t role = static_cast<std::uint8_t>(offer.role);
	return BuildAuthenticatedPacket(
		offer,
		RDSUdpPacketType::DataReadyUdpPacketType,
		&role,
		DATA_READY_PREFIX_SIZE,
		sequence,
		packet);
}

RDSDataPlaneAuthResult VerifyDataReady(
	const RDSDataOffer &offer,
	const RDSUdpEnvelope &envelope)
{
	if (!IsOfferUsable(offer)
		|| envelope.type != RDSUdpPacketType::DataReadyUdpPacketType
		|| envelope.flags != 0
		|| envelope.routeId != offer.routeId
		|| envelope.generation != offer.generation
		|| envelope.sequence == 0
		|| envelope.payload.size() != DATA_READY_PAYLOAD_SIZE
		|| envelope.payload[0] != static_cast<std::uint8_t>(offer.role))
		return RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;

	RDSUdpEnvelope unsignedEnvelope = envelope;
	std::fill(
		unsignedEnvelope.payload.begin() + DATA_READY_PREFIX_SIZE,
		unsignedEnvelope.payload.end(),
		std::uint8_t{0});
	std::vector<std::uint8_t> unsignedPacket;
	if (EncodeUdpEnvelope(unsignedEnvelope, &unsignedPacket)
		!= RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult)
		return RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;

	std::array<std::uint8_t, DATA_PLANE_MAC_SIZE> digest{};
	if (ComputeHmacSha256(
		offer.bindingKey.data(),
		offer.bindingKey.size(),
		unsignedPacket.data(),
		UDP_ENVELOPE_HEADER_SIZE + DATA_READY_PREFIX_SIZE,
		&digest) != RDSCryptoHashResult::SuccessCryptoHashResult)
		return RDSDataPlaneAuthResult::CryptoErrorDataPlaneAuthResult;
	return ConstantTimeEqual(
		digest.data(),
		envelope.payload.data() + DATA_READY_PREFIX_SIZE,
		digest.size())
		? RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult
		: RDSDataPlaneAuthResult::AuthenticationFailedDataPlaneAuthResult;
}

RDSDataPlaneAuthResult BuildDataRebindProof(
	const RDSDataOffer &offer,
	const RDSUdpEnvelope &challenge,
	std::vector<std::uint8_t> *packet)
{
	if (packet == nullptr)
		return RDSDataPlaneAuthResult::InvalidArgumentDataPlaneAuthResult;
	packet->clear();
	if (challenge.type != RDSUdpPacketType::RebindChallengeUdpPacketType
		|| challenge.flags != 0 || challenge.routeId != offer.routeId
		|| challenge.generation != offer.generation || challenge.sequence == 0
		|| challenge.payload.size() != DATA_HELLO_PAYLOAD_SIZE
		|| challenge.payload[0] != static_cast<std::uint8_t>(offer.role)
		|| IsAllZero(challenge.payload.data() + 1, DATA_PLANE_NONCE_SIZE))
	{
		return RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;
	}
	std::vector<std::uint8_t> expected;
	const auto result = BuildAuthenticatedPacket(offer, RDSUdpPacketType::RebindChallengeUdpPacketType,
		challenge.payload.data(), DATA_HELLO_PREFIX_SIZE, challenge.sequence, &expected);
	if (result != RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
		return result;
	if (!ConstantTimeEqual(expected.data() + UDP_ENVELOPE_HEADER_SIZE + DATA_HELLO_PREFIX_SIZE,
		challenge.payload.data() + DATA_HELLO_PREFIX_SIZE, DATA_PLANE_MAC_SIZE))
	{
		return RDSDataPlaneAuthResult::AuthenticationFailedDataPlaneAuthResult;
	}
	return BuildAuthenticatedPacket(offer, RDSUdpPacketType::RebindProofUdpPacketType,
		challenge.payload.data(), DATA_HELLO_PREFIX_SIZE, challenge.sequence, packet);
}

} // namespace remote
