/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement SHA-256 protocol primitives with Windows CNG.
 */

#include "remote/crypto_hash.h"

#include <windows.h>
#include <bcrypt.h>

#include <limits>
#include <vector>

namespace
{

struct RDSAlgorithmHandle
{
	RDSAlgorithmHandle()
		: value(nullptr)
	{
	}

	~RDSAlgorithmHandle()
	{
		if (value != nullptr)
			BCryptCloseAlgorithmProvider(value, 0);
	}

	BCRYPT_ALG_HANDLE value;
};

struct RDSHashHandle
{
	RDSHashHandle()
		: value(nullptr)
	{
	}

	~RDSHashHandle()
	{
		if (value != nullptr)
			BCryptDestroyHash(value);
	}

	BCRYPT_HASH_HANDLE value;
};

class RDSSensitiveBuffer final
{
public:
	explicit RDSSensitiveBuffer(std::size_t size)
		: m_bytes(size)
	{
	}

	~RDSSensitiveBuffer()
	{
		if (!m_bytes.empty())
			SecureZeroMemory(m_bytes.data(), m_bytes.size());
	}

	std::uint8_t *data()
	{
		return m_bytes.data();
	}

	std::size_t size() const
	{
		return m_bytes.size();
	}

private:
	RDSSensitiveBuffer(const RDSSensitiveBuffer &) = delete;
	RDSSensitiveBuffer &operator=(const RDSSensitiveBuffer &) = delete;

	std::vector<std::uint8_t> m_bytes;
};

remote::RDSCryptoHashResult ComputeSha256Digest(
	const std::uint8_t *key,
	std::size_t keyLength,
	const std::uint8_t *data,
	std::size_t dataLength,
	remote::RDSSha256Digest *digest)
{
	const bool hmac = key != nullptr;
	if (digest == nullptr || (data == nullptr && dataLength != 0)
		|| (hmac && keyLength == 0)
		|| (!hmac && keyLength != 0)
		|| keyLength > (std::numeric_limits<ULONG>::max)()
		|| dataLength > (std::numeric_limits<ULONG>::max)())
		return remote::RDSCryptoHashResult::InvalidArgumentCryptoHashResult;

	RDSAlgorithmHandle algorithm;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		&algorithm.value,
		BCRYPT_SHA256_ALGORITHM,
		nullptr,
		hmac ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0)))
		return remote::RDSCryptoHashResult::CryptoProviderErrorCryptoHashResult;
	ULONG objectSize = 0;
	ULONG resultSize = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
		algorithm.value,
		BCRYPT_OBJECT_LENGTH,
		reinterpret_cast<PUCHAR>(&objectSize),
		sizeof(objectSize),
		&resultSize,
		0)))
		return remote::RDSCryptoHashResult::CryptoProviderErrorCryptoHashResult;
	RDSSensitiveBuffer hashObject(objectSize);
	RDSHashHandle hash;
	if (!BCRYPT_SUCCESS(BCryptCreateHash(
		algorithm.value,
		&hash.value,
		hashObject.data(),
		static_cast<ULONG>(hashObject.size()),
		const_cast<PUCHAR>(key),
		static_cast<ULONG>(keyLength),
		0)))
		return remote::RDSCryptoHashResult::CryptoProviderErrorCryptoHashResult;
	if (dataLength != 0
		&& !BCRYPT_SUCCESS(BCryptHashData(
			hash.value,
			const_cast<PUCHAR>(data),
			static_cast<ULONG>(dataLength),
			0)))
		return remote::RDSCryptoHashResult::CryptoProviderErrorCryptoHashResult;
	if (!BCRYPT_SUCCESS(BCryptFinishHash(
		hash.value,
		digest->data(),
		static_cast<ULONG>(digest->size()),
		0)))
		return remote::RDSCryptoHashResult::CryptoProviderErrorCryptoHashResult;
	return remote::RDSCryptoHashResult::SuccessCryptoHashResult;
}

} // namespace

namespace remote
{

RDSCryptoHashResult ComputeSha256(
	const std::uint8_t *data,
	std::size_t dataLength,
	RDSSha256Digest *digest)
{
	return ComputeSha256Digest(nullptr, 0, data, dataLength, digest);
}

RDSCryptoHashResult ComputeHmacSha256(
	const std::uint8_t *key,
	std::size_t keyLength,
	const std::uint8_t *data,
	std::size_t dataLength,
	RDSSha256Digest *digest)
{
	return ComputeSha256Digest(key, keyLength, data, dataLength, digest);
}

bool ConstantTimeEqual(
	const std::uint8_t *left,
	const std::uint8_t *right,
	std::size_t length)
{
	if (left == nullptr || right == nullptr)
		return false;
	std::uint8_t difference = 0;
	for (std::size_t index = 0; index < length; ++index)
		difference |= left[index] ^ right[index];
	return difference == 0;
}

} // namespace remote
