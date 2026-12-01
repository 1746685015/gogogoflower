/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Define the versioned control-plane offer for a UDP/KCP route.
 */

#ifndef REMOTE_DATA_OFFER_H_
#define REMOTE_DATA_OFFER_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "remote/udp_envelope.h"

namespace remote
{

constexpr std::uint8_t DATA_OFFER_VERSION = 1;
constexpr std::size_t DATA_OFFER_HEADER_SIZE = 80;
constexpr std::size_t DATA_OFFER_MAXIMUM_ADDRESS_SIZE = 512;
constexpr std::size_t DATA_OFFER_BINDING_KEY_SIZE = 32;
using RDSDataBindingKey = std::array<std::uint8_t, DATA_OFFER_BINDING_KEY_SIZE>;

enum class RDSDataEndpointRole : std::uint8_t
{
	UnknownDataEndpointRole = 0,
	ServerDataEndpointRole,
	ClientDataEndpointRole
};

enum class RDSDataOfferResult
{
	SuccessDataOfferResult = 0,
	InvalidArgumentDataOfferResult,
	InvalidMagicDataOfferResult,
	InvalidVersionDataOfferResult,
	InvalidLengthDataOfferResult,
	InvalidFieldDataOfferResult,
	InvalidAddressDataOfferResult
};

struct RDSDataOffer
{
	RDSDataOffer();

	std::string address;
	RDSUdpRouteId routeId;
	std::uint64_t generation;
	std::uint32_t conversationId;
	RDSDataEndpointRole role;
	RDSDataBindingKey bindingKey;
	std::int64_t expiresAtUnix;
	std::uint16_t maximumDatagram;
	bool keyRotation;
	// Local non-serialized relay clock anchor captured when HELLO_OK arrived:
	// relayNowUnix(t) = serverTimeBaseUnix + (t - serverTimeBaseSteadyMs) / 1000.
	std::int64_t serverTimeBaseUnix = 0;
	std::int64_t serverTimeBaseSteadyMs = 0;
};

RDSDataOfferResult EncodeDataOffer(
	const RDSDataOffer &offer,
	std::vector<std::uint8_t> *payload);
RDSDataOfferResult DecodeDataOffer(
	const std::vector<std::uint8_t> &payload,
	RDSDataOffer *offer);

} // namespace remote

#endif // REMOTE_DATA_OFFER_H_
