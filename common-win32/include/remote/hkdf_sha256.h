/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Derive session key material with RFC 5869 HKDF-SHA-256.
 */

#ifndef REMOTE_HKDF_SHA256_H_
#define REMOTE_HKDF_SHA256_H_

#include <cstddef>
#include <cstdint>

namespace remote
{

enum class RDSHkdfResult
{
	SuccessHkdfResult = 0,
	InvalidArgumentHkdfResult,
	OutputTooLargeHkdfResult,
	CryptoProviderErrorHkdfResult
};

RDSHkdfResult DeriveHkdfSha256(
	const std::uint8_t *inputKeyMaterial,
	std::size_t inputKeyMaterialLength,
	const std::uint8_t *salt,
	std::size_t saltLength,
	const std::uint8_t *info,
	std::size_t infoLength,
	std::uint8_t *output,
	std::size_t outputLength);

} // namespace remote

#endif // REMOTE_HKDF_SHA256_H_
