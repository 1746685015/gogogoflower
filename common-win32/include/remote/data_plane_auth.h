/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Authenticate UDP route binding and readiness packets.
 */

#ifndef REMOTE_DATA_PLANE_AUTH_H_
#define REMOTE_DATA_PLANE_AUTH_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "remote/data_offer.h"
#include "remote/udp_envelope.h"

namespace remote
{

constexpr std::size_t DATA_PLANE_NONCE_SIZE = 16;
constexpr std::size_t DATA_PLANE_MAC_SIZE = 32;
using RDSDataPlaneNonce = std::array<std::uint8_t, DATA_PLANE_NONCE_SIZE>;

enum class RDSDataPlaneAuthResult
{
	SuccessDataPlaneAuthResult = 0,
	InvalidArgumentDataPlaneAuthResult,
	InvalidPacketDataPlaneAuthResult,
	AuthenticationFailedDataPlaneAuthResult,
	CryptoErrorDataPlaneAuthResult
};

RDSDataPlaneAuthResult BuildDataHello(
	const RDSDataOffer &offer,
	const RDSDataPlaneNonce &nonce,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet);
RDSDataPlaneAuthResult BuildDataReady(
	const RDSDataOffer &offer,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet);
RDSDataPlaneAuthResult VerifyDataReady(
	const RDSDataOffer &offer,
	const RDSUdpEnvelope &envelope);
RDSDataPlaneAuthResult BuildDataRebindProof(
	const RDSDataOffer &offer,
	const RDSUdpEnvelope &challenge,
	std::vector<std::uint8_t> *packet);

} // namespace remote

#endif // REMOTE_DATA_PLANE_AUTH_H_
