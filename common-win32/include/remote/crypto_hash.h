/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Expose the fixed SHA-256 primitives used by protocol security code.
 */

#ifndef REMOTE_CRYPTO_HASH_H_
#define REMOTE_CRYPTO_HASH_H_

#include <array>
#include <cstddef>
#include <cstdint>

namespace remote
{

constexpr std::size_t SHA256_DIGEST_SIZE = 32;
using RDSSha256Digest = std::array<std::uint8_t, SHA256_DIGEST_SIZE>;

enum class RDSCryptoHashResult
{
	SuccessCryptoHashResult = 0,
	InvalidArgumentCryptoHashResult,
	CryptoProviderErrorCryptoHashResult
};

RDSCryptoHashResult ComputeSha256(
	const std::uint8_t *data,
	std::size_t dataLength,
	RDSSha256Digest *digest);
RDSCryptoHashResult ComputeHmacSha256(
	const std::uint8_t *key,
	std::size_t keyLength,
	const std::uint8_t *data,
	std::size_t dataLength,
	RDSSha256Digest *digest);
bool ConstantTimeEqual(
	const std::uint8_t *left,
	const std::uint8_t *right,
	std::size_t length);

} // namespace remote

#endif // REMOTE_CRYPTO_HASH_H_
