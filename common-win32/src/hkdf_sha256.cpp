/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement RFC 5869 HKDF-SHA-256 without platform-version KDF dependencies.
 */

#include "remote/hkdf_sha256.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <limits>
#include <vector>

#include "remote/crypto_hash.h"

namespace
{

constexpr std::size_t HKDF_MAXIMUM_OUTPUT_SIZE =
	255U * remote::SHA256_DIGEST_SIZE;

void ClearSensitiveBytes(std::uint8_t *data, std::size_t length)
{
	if (data != nullptr && length != 0)
		SecureZeroMemory(data, length);
}

} // namespace

namespace remote
{

RDSHkdfResult DeriveHkdfSha256(
	const std::uint8_t *inputKeyMaterial,
	std::size_t inputKeyMaterialLength,
	const std::uint8_t *salt,
	std::size_t saltLength,
	const std::uint8_t *info,
	std::size_t infoLength,
	std::uint8_t *output,
	std::size_t outputLength)
{
	if (inputKeyMaterial == nullptr || inputKeyMaterialLength == 0
		|| output == nullptr || outputLength == 0
		|| (salt == nullptr && saltLength != 0)
		|| (info == nullptr && infoLength != 0)
		|| infoLength > (std::numeric_limits<std::size_t>::max)()
			- SHA256_DIGEST_SIZE - 1U)
		return RDSHkdfResult::InvalidArgumentHkdfResult;
	if (outputLength > HKDF_MAXIMUM_OUTPUT_SIZE)
		return RDSHkdfResult::OutputTooLargeHkdfResult;

	std::array<std::uint8_t, SHA256_DIGEST_SIZE> zeroSalt{};
	const std::uint8_t *extractSalt = saltLength == 0 ? zeroSalt.data() : salt;
	const std::size_t extractSaltLength = saltLength == 0 ? zeroSalt.size() : saltLength;
	RDSSha256Digest pseudoRandomKey{};
	if (ComputeHmacSha256(
		extractSalt,
		extractSaltLength,
		inputKeyMaterial,
		inputKeyMaterialLength,
		&pseudoRandomKey) != RDSCryptoHashResult::SuccessCryptoHashResult)
		return RDSHkdfResult::CryptoProviderErrorHkdfResult;

	RDSSha256Digest previousBlock{};
	std::size_t previousLength = 0;
	std::size_t produced = 0;
	std::uint8_t counter = 1;
	std::vector<std::uint8_t> expandInput;
	expandInput.reserve(SHA256_DIGEST_SIZE + infoLength + 1U);
	while (produced < outputLength)
	{
		expandInput.clear();
		expandInput.insert(
			expandInput.end(),
			previousBlock.begin(),
			previousBlock.begin() + previousLength);
		if (infoLength != 0)
			expandInput.insert(expandInput.end(), info, info + infoLength);
		expandInput.push_back(counter);
		if (ComputeHmacSha256(
			pseudoRandomKey.data(),
			pseudoRandomKey.size(),
			expandInput.data(),
			expandInput.size(),
			&previousBlock) != RDSCryptoHashResult::SuccessCryptoHashResult)
		{
			ClearSensitiveBytes(pseudoRandomKey.data(), pseudoRandomKey.size());
			ClearSensitiveBytes(previousBlock.data(), previousBlock.size());
			ClearSensitiveBytes(expandInput.data(), expandInput.size());
			return RDSHkdfResult::CryptoProviderErrorHkdfResult;
		}
		previousLength = previousBlock.size();
		const std::size_t amount = (std::min)(
			previousBlock.size(),
			outputLength - produced);
		std::copy_n(previousBlock.data(), amount, output + produced);
		produced += amount;
		++counter;
	}

	ClearSensitiveBytes(pseudoRandomKey.data(), pseudoRandomKey.size());
	ClearSensitiveBytes(previousBlock.data(), previousBlock.size());
	ClearSensitiveBytes(expandInput.data(), expandInput.size());
	return RDSHkdfResult::SuccessHkdfResult;
}

} // namespace remote
