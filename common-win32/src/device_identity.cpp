/*
 * File: device_identity.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Implement non-exportable per-user device identity signing with Windows CNG.
 * SPDX-License-Identifier: MIT
 */

#include "remote/device_identity.h"

#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>

#include <array>
#include <cwchar>
#include <cstring>
#include <vector>

#include "remote/crypto_hash.h"

namespace
{
constexpr wchar_t DEVICE_IDENTITY_KEY_NAME[] =
	L"RemoteDesktopCourseProject-DeviceIdentity-v2";
constexpr wchar_t DEVICE_IDENTITY_MUTEX_NAME[] =
	L"Local\\RemoteDesktopCourseProject-DeviceIdentity-KeyCreation-v2";
constexpr wchar_t FINGERPRINT_HEX[] = L"0123456789abcdef";

struct RDSStorageProviderHandle
{
	RDSStorageProviderHandle()
		: value(0)
	{
	}

	~RDSStorageProviderHandle()
	{
		if (value != 0)
			NCryptFreeObject(value);
	}

	NCRYPT_PROV_HANDLE value;
};

struct RDSMutexHandle
{
	RDSMutexHandle()
		: value(nullptr)
		, owned(false)
	{
	}

	~RDSMutexHandle()
	{
		if (owned)
			ReleaseMutex(value);
		if (value != nullptr)
			CloseHandle(value);
	}

	HANDLE value;
	bool owned;
};

struct RDSPersistedKeyHandle
{
	RDSPersistedKeyHandle()
		: value(0)
	{
	}

	~RDSPersistedKeyHandle()
	{
		if (value != 0)
			NCryptFreeObject(value);
	}

	NCRYPT_KEY_HANDLE value;
};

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

struct RDSVerificationKeyHandle
{
	RDSVerificationKeyHandle()
		: value(nullptr)
	{
	}

	~RDSVerificationKeyHandle()
	{
		if (value != nullptr)
			BCryptDestroyKey(value);
	}

	BCRYPT_KEY_HANDLE value;
};

bool IsExpectedPublicKey(const remote::RDSDeviceIdentityPublicKey &publicKey)
{
	BCRYPT_ECCKEY_BLOB header = {};
	std::memcpy(&header, publicKey.data(), sizeof(header));
	return header.dwMagic == BCRYPT_ECDSA_PUBLIC_P256_MAGIC
		&& header.cbKey == 32U;
}

bool HasRequiredIdentityKeyPolicy(NCRYPT_KEY_HANDLE key)
{
	std::array<wchar_t, 32> algorithm = {};
	DWORD algorithmSize = 0;
	DWORD exportPolicy = 0;
	DWORD exportPolicySize = 0;
	DWORD keyUsage = 0;
	DWORD keyUsageSize = 0;
	return NCryptGetProperty(
		key,
		NCRYPT_ALGORITHM_PROPERTY,
		reinterpret_cast<PBYTE>(algorithm.data()),
		static_cast<DWORD>(algorithm.size() * sizeof(wchar_t)),
		&algorithmSize,
		0) == ERROR_SUCCESS
		&& algorithmSize >= sizeof(wchar_t)
		&& wcscmp(algorithm.data(), NCRYPT_ECDSA_P256_ALGORITHM) == 0
		&& NCryptGetProperty(
			key,
			NCRYPT_EXPORT_POLICY_PROPERTY,
			reinterpret_cast<PBYTE>(&exportPolicy),
			sizeof(exportPolicy),
			&exportPolicySize,
			0) == ERROR_SUCCESS
		&& exportPolicySize == sizeof(exportPolicy)
		&& exportPolicy == 0
		&& NCryptGetProperty(
			key,
			NCRYPT_KEY_USAGE_PROPERTY,
			reinterpret_cast<PBYTE>(&keyUsage),
			sizeof(keyUsage),
			&keyUsageSize,
			0) == ERROR_SUCCESS
		&& keyUsageSize == sizeof(keyUsage)
		&& keyUsage == NCRYPT_ALLOW_SIGNING_FLAG;
}

remote::RDSDeviceIdentityResult OpenOrCreateIdentityKey(
	RDSStorageProviderHandle *provider,
	RDSPersistedKeyHandle *key)
{
	if (provider == nullptr || key == nullptr)
		return remote::RDSDeviceIdentityResult::InvalidArgumentDeviceIdentityResult;
	RDSMutexHandle creationMutex;
	creationMutex.value = CreateMutexW(nullptr, FALSE, DEVICE_IDENTITY_MUTEX_NAME);
	if (creationMutex.value == nullptr)
		return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	const DWORD waitResult = WaitForSingleObject(creationMutex.value, 10000);
	if (waitResult != WAIT_OBJECT_0 && waitResult != WAIT_ABANDONED)
		return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	creationMutex.owned = true;
	SECURITY_STATUS status = NCryptOpenStorageProvider(
		&provider->value,
		MS_KEY_STORAGE_PROVIDER,
		0);
	if (status != ERROR_SUCCESS)
		return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	status = NCryptOpenKey(
		provider->value,
		&key->value,
		DEVICE_IDENTITY_KEY_NAME,
		0,
		NCRYPT_SILENT_FLAG);
	if (status == ERROR_SUCCESS)
	{
		return HasRequiredIdentityKeyPolicy(key->value)
			? remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
			: remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	}
	if (status != NTE_BAD_KEYSET && status != NTE_NOT_FOUND)
		return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;

	status = NCryptCreatePersistedKey(
		provider->value,
		&key->value,
		NCRYPT_ECDSA_P256_ALGORITHM,
		DEVICE_IDENTITY_KEY_NAME,
		0,
		NCRYPT_SILENT_FLAG);
	if (status == NTE_EXISTS)
	{
		if (NCryptOpenKey(
			provider->value,
			&key->value,
			DEVICE_IDENTITY_KEY_NAME,
			0,
			NCRYPT_SILENT_FLAG) != ERROR_SUCCESS
			|| !HasRequiredIdentityKeyPolicy(key->value))
		{
			return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
		}
		return remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult;
	}
	DWORD exportPolicy = 0;
	DWORD keyUsage = NCRYPT_ALLOW_SIGNING_FLAG;
	if (status != ERROR_SUCCESS
		|| NCryptSetProperty(
			key->value,
			NCRYPT_EXPORT_POLICY_PROPERTY,
			reinterpret_cast<PBYTE>(&exportPolicy),
			sizeof(exportPolicy),
			NCRYPT_PERSIST_FLAG | NCRYPT_SILENT_FLAG) != ERROR_SUCCESS
		|| NCryptSetProperty(
			key->value,
			NCRYPT_KEY_USAGE_PROPERTY,
			reinterpret_cast<PBYTE>(&keyUsage),
			sizeof(keyUsage),
			NCRYPT_PERSIST_FLAG | NCRYPT_SILENT_FLAG) != ERROR_SUCCESS
		|| NCryptFinalizeKey(key->value, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS
		|| !HasRequiredIdentityKeyPolicy(key->value))
	{
		return remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	}
	return remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult;
}

remote::RDSDeviceIdentityResult HashIdentityData(
	const std::uint8_t *data,
	std::size_t length,
	remote::RDSSha256Digest *digest)
{
	if (data == nullptr || length == 0 || digest == nullptr)
		return remote::RDSDeviceIdentityResult::InvalidArgumentDeviceIdentityResult;
	return remote::ComputeSha256(data, length, digest)
		== remote::RDSCryptoHashResult::SuccessCryptoHashResult
			? remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
			: remote::RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
}
}

namespace remote
{
RDSDeviceIdentityResult LoadDeviceIdentityPublicKey(
	RDSDeviceIdentityPublicKey *publicKey)
{
	if (publicKey == nullptr)
		return RDSDeviceIdentityResult::InvalidArgumentDeviceIdentityResult;
	RDSStorageProviderHandle provider;
	RDSPersistedKeyHandle key;
	const RDSDeviceIdentityResult openResult = OpenOrCreateIdentityKey(
		&provider,
		&key);
	if (openResult != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
		return openResult;
	DWORD exportedSize = 0;
	const SECURITY_STATUS status = NCryptExportKey(
		key.value,
		0,
		BCRYPT_ECCPUBLIC_BLOB,
		nullptr,
		publicKey->data(),
		static_cast<DWORD>(publicKey->size()),
		&exportedSize,
		0);
	if (status != ERROR_SUCCESS || exportedSize != publicKey->size()
		|| !IsExpectedPublicKey(*publicKey))
	{
		SecureZeroMemory(publicKey->data(), publicKey->size());
		return RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	}
	return RDSDeviceIdentityResult::SuccessDeviceIdentityResult;
}

RDSDeviceIdentityResult SignDeviceIdentity(
	const std::uint8_t *data,
	std::size_t length,
	RDSDeviceIdentitySignature *signature)
{
	std::uint32_t platformStatus = 0;
	return SignDeviceIdentity(data, length, signature, &platformStatus);
}

RDSDeviceIdentityResult SignDeviceIdentity(
	const std::uint8_t *data,
	std::size_t length,
	RDSDeviceIdentitySignature *signature,
	std::uint32_t *platformStatus)
{
	if (signature == nullptr || platformStatus == nullptr)
		return RDSDeviceIdentityResult::InvalidArgumentDeviceIdentityResult;
	*platformStatus = ERROR_SUCCESS;
	RDSSha256Digest digest{};
	const RDSDeviceIdentityResult hashResult = HashIdentityData(
		data,
		length,
		&digest);
	if (hashResult != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
		return hashResult;
	RDSStorageProviderHandle provider;
	RDSPersistedKeyHandle key;
	const RDSDeviceIdentityResult openResult = OpenOrCreateIdentityKey(
		&provider,
		&key);
	if (openResult != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		SecureZeroMemory(digest.data(), digest.size());
		return openResult;
	}
	DWORD signatureSize = 0;
	// The application's Microsoft Software KSP key uses unpadded ECDSA.
	const SECURITY_STATUS status = NCryptSignHash(
		key.value,
		nullptr,
		digest.data(),
		static_cast<DWORD>(digest.size()),
		signature->data(),
		static_cast<DWORD>(signature->size()),
		&signatureSize,
		0);
	SecureZeroMemory(digest.data(), digest.size());
	if (status != ERROR_SUCCESS || signatureSize != signature->size())
	{
		*platformStatus = status == ERROR_SUCCESS ? static_cast<std::uint32_t>(NTE_BAD_LEN)
			: static_cast<std::uint32_t>(status);
		SecureZeroMemory(signature->data(), signature->size());
		return RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	}
	return RDSDeviceIdentityResult::SuccessDeviceIdentityResult;
}

RDSDeviceIdentityResult VerifyDeviceIdentity(
	const RDSDeviceIdentityPublicKey &publicKey,
	const std::uint8_t *data,
	std::size_t length,
	const RDSDeviceIdentitySignature &signature)
{
	if (!IsExpectedPublicKey(publicKey))
		return RDSDeviceIdentityResult::InvalidPublicKeyDeviceIdentityResult;
	RDSSha256Digest digest{};
	const RDSDeviceIdentityResult hashResult = HashIdentityData(
		data,
		length,
		&digest);
	if (hashResult != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
		return hashResult;
	RDSAlgorithmHandle algorithm;
	RDSVerificationKeyHandle key;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		&algorithm.value,
		BCRYPT_ECDSA_P256_ALGORITHM,
		nullptr,
		0))
		|| !BCRYPT_SUCCESS(BCryptImportKeyPair(
			algorithm.value,
			nullptr,
			BCRYPT_ECCPUBLIC_BLOB,
			&key.value,
			const_cast<PUCHAR>(publicKey.data()),
			static_cast<ULONG>(publicKey.size()),
			0)))
	{
		SecureZeroMemory(digest.data(), digest.size());
		return RDSDeviceIdentityResult::InvalidPublicKeyDeviceIdentityResult;
	}
	const NTSTATUS status = BCryptVerifySignature(
		key.value,
		nullptr,
		digest.data(),
		static_cast<ULONG>(digest.size()),
		const_cast<PUCHAR>(signature.data()),
		static_cast<ULONG>(signature.size()),
		0);
	SecureZeroMemory(digest.data(), digest.size());
	return BCRYPT_SUCCESS(status)
		? RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		: RDSDeviceIdentityResult::InvalidSignatureDeviceIdentityResult;
}

RDSDeviceIdentityResult FormatDeviceIdentityFingerprint(
	const RDSDeviceIdentityPublicKey &publicKey,
	std::wstring *fingerprint)
{
	if (fingerprint == nullptr || !IsExpectedPublicKey(publicKey))
		return RDSDeviceIdentityResult::InvalidArgumentDeviceIdentityResult;
	RDSSha256Digest digest{};
	if (ComputeSha256(publicKey.data(), publicKey.size(), &digest)
		!= RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		return RDSDeviceIdentityResult::CryptoProviderDeviceIdentityResult;
	}
	fingerprint->assign(digest.size() * 2U, L'0');
	for (std::size_t index = 0; index < digest.size(); ++index)
	{
		(*fingerprint)[index * 2U] = FINGERPRINT_HEX[digest[index] >> 4U];
		(*fingerprint)[index * 2U + 1U] = FINGERPRINT_HEX[digest[index] & 0x0FU];
	}
	SecureZeroMemory(digest.data(), digest.size());
	return RDSDeviceIdentityResult::SuccessDeviceIdentityResult;
}
}
