/*
 * File: spake2_p256.h
 * Purpose: Implement RFC 9382 SPAKE2 over NIST P-256 for password-authenticated key exchange.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SPAKE2_P256_H_
#define REMOTE_SPAKE2_P256_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "remote/crypto_hash.h"

namespace remote
{

constexpr std::size_t SPAKE2_P256_SCALAR_SIZE = 32;
constexpr std::size_t SPAKE2_P256_POINT_SIZE = 65;
constexpr std::size_t SPAKE2_HALF_HASH_SIZE = 16;

using RDSSpake2Scalar = std::array<std::uint8_t, SPAKE2_P256_SCALAR_SIZE>;
using RDSSpake2Point = std::array<std::uint8_t, SPAKE2_P256_POINT_SIZE>;
using RDSSpake2HalfKey = std::array<std::uint8_t, SPAKE2_HALF_HASH_SIZE>;

struct RDSSpake2KeySchedule
{
	RDSSpake2HalfKey encryptionKey{};       // Ke (RFC 9382 Section 3.4)
	RDSSpake2HalfKey confirmationRootKey{}; // Ka (RFC 9382 Section 3.4)
	RDSSpake2HalfKey clientConfirmKey{};    // KcA (RFC 9382 Section 4)
	RDSSpake2HalfKey serverConfirmKey{};    // KcB (RFC 9382 Section 4)
	RDSSha256Digest clientConfirmation{};   // cA = HMAC-SHA256(KcA, TT)
	RDSSha256Digest serverConfirmation{};   // cB = HMAC-SHA256(KcB, TT)
	RDSSha256Digest transcriptDigest{};     // SHA-256(TT) = Ke || Ka

	void clear();
};

enum class RDSSpake2Role
{
	ClientSpake2Role = 0,
	ServerSpake2Role = 1
};

bool DeriveSpake2PasswordScalar(
	const RDSSha256Digest &accessBinding,
	RDSSpake2Scalar *scalar);

bool GenerateSpake2Share(
	RDSSpake2Role role,
	const RDSSpake2Scalar &passwordScalar,
	RDSSpake2Scalar *ephemeralScalar,
	RDSSpake2Point *blindedShare);

bool ComputeSpake2ShareWithScalar(
	RDSSpake2Role role,
	const RDSSpake2Scalar &ephemeralScalar,
	const RDSSpake2Scalar &passwordScalar,
	RDSSpake2Point *blindedShare);

bool ComputeSpake2SharedPoint(
	RDSSpake2Role role,
	const RDSSpake2Scalar &ephemeralScalar,
	const RDSSpake2Scalar &passwordScalar,
	const RDSSpake2Point &peerBlindedShare,
	RDSSpake2Point *sharedPoint);

bool DeriveSpake2KeySchedule(
	const std::uint8_t *idA,
	std::size_t idALength,
	const std::uint8_t *idB,
	std::size_t idBLength,
	const RDSSpake2Point &shareA,
	const RDSSpake2Point &shareB,
	const RDSSpake2Point &sharedPoint,
	const RDSSpake2Scalar &passwordScalar,
	const std::uint8_t *aad,
	std::size_t aadLength,
	RDSSpake2KeySchedule *schedule);

bool GetSpake2Generators(
	RDSSpake2Point *generatorM,
	RDSSpake2Point *generatorN);

} // namespace remote

#endif // REMOTE_SPAKE2_P256_H_
