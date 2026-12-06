/*
 * File: device_access.cpp
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Derive separate routing and end-to-end credentials for device access.
 * SPDX-License-Identifier: MIT
 */

#include "remote/device_access.h"

#include <windows.h>
#include <bcrypt.h>
#include <wincred.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "remote/device_identity.h"

namespace
{
constexpr std::size_t NUMERIC_DEVICE_CODE_LENGTH = 9;
constexpr std::size_t LEGACY_DEVICE_CODE_LENGTH = 20;
constexpr std::uint64_t FIRST_DEVICE_NUMBER = 100000000;
constexpr std::uint64_t DEVICE_NUMBER_COUNT = 900000000;
constexpr std::size_t TEMPORARY_PASSWORD_LENGTH = 6;
constexpr std::size_t PERSISTENT_PASSWORD_LENGTH = 6;
constexpr std::size_t LEGACY_PERSISTENT_PASSWORD_LENGTH_V3 = 8;
constexpr std::size_t LEGACY_TEMPORARY_PASSWORD_LENGTH = 13;
constexpr std::size_t LEGACY_PERSISTENT_PASSWORD_LENGTH_V2 = 16;
constexpr std::size_t LEGACY_PERSISTENT_PASSWORD_LENGTH = 24;
constexpr ULONGLONG PAKE_PBKDF2_ITERATIONS = 10000;
constexpr wchar_t PASSWORD_ALPHABET[] = L"23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
static_assert(std::size(PASSWORD_ALPHABET) == 33);
constexpr wchar_t HEX_ALPHABET[] = L"0123456789abcdef";
constexpr wchar_t PASSWORD_TARGET[] = L"RemoteDesktopCourseProject/DeviceAccess";

enum class RDSDeviceCodeFormat
{
	InvalidDeviceCodeFormat,
	LegacyDeviceCodeFormat,
	NumericDeviceCodeFormat
};

int HexDigit(wchar_t character)
{
	if (character >= L'0' && character <= L'9')
		return character - L'0';
	if (character >= L'a' && character <= L'f')
		return character - L'a' + 10;
	if (character >= L'A' && character <= L'F')
		return character - L'A' + 10;
	return -1;
}

bool IsSeparator(wchar_t character)
{
	return character == L' ' || character == L'-';
}

RDSDeviceCodeFormat NormalizeDeviceCode(const std::wstring &code, std::string *normalized)
{
	if (code.size() > 64)
		return RDSDeviceCodeFormat::InvalidDeviceCodeFormat;
	bool decimal = true;
	for (wchar_t character : code)
	{
		if (IsSeparator(character))
			continue;
		const int digit = HexDigit(character);
		if (digit < 0)
			return RDSDeviceCodeFormat::InvalidDeviceCodeFormat;
		decimal = decimal && digit < 10;
		normalized->push_back(static_cast<char>(HEX_ALPHABET[digit]));
	}
	if (normalized->size() == LEGACY_DEVICE_CODE_LENGTH)
		return RDSDeviceCodeFormat::LegacyDeviceCodeFormat;
	if (normalized->size() == NUMERIC_DEVICE_CODE_LENGTH && decimal)
		return RDSDeviceCodeFormat::NumericDeviceCodeFormat;
	return RDSDeviceCodeFormat::InvalidDeviceCodeFormat;
}

bool FormatNumericDeviceCode(const std::wstring &fingerprint, std::string *code)
{
	if (fingerprint.size() != remote::SHA256_DIGEST_SIZE * 2U)
		return false;
	std::uint64_t number = 0;
	for (wchar_t character : fingerprint)
	{
		const int digit = HexDigit(character);
		if (digit < 0)
			return false;
		number = (number * 16U + static_cast<std::uint64_t>(digit)) % DEVICE_NUMBER_COUNT;
	}
	*code = std::to_string(FIRST_DEVICE_NUMBER + number);
	return true;
}

bool IsPersistentPasswordLength(std::size_t length)
{
	return length == PERSISTENT_PASSWORD_LENGTH
		|| length == LEGACY_PERSISTENT_PASSWORD_LENGTH_V3
		|| length == LEGACY_PERSISTENT_PASSWORD_LENGTH_V2
		|| length == LEGACY_PERSISTENT_PASSWORD_LENGTH;
}

bool NormalizePassword(
	const std::wstring &password, std::array<std::uint8_t, LEGACY_PERSISTENT_PASSWORD_LENGTH> *key,
	std::size_t *length)
{
	*length = 0;
	if (password.size() > 64)
		return false;
	for (wchar_t character : password)
	{
		if (IsSeparator(character))
			continue;
		if (character >= L'a' && character <= L'z')
			character -= L'a' - L'A';
		if (*length == key->size() || std::wstring_view(PASSWORD_ALPHABET).find(character) == std::wstring_view::npos)
			return false;
		(*key)[(*length)++] = static_cast<std::uint8_t>(character);
	}
	return *length == TEMPORARY_PASSWORD_LENGTH
		|| *length == LEGACY_TEMPORARY_PASSWORD_LENGTH
		|| IsPersistentPasswordLength(*length);
}

bool DerivePbkdf2Sha256(
	const std::uint8_t *password,
	std::size_t passwordLength,
	const std::string &salt,
	remote::RDSSha256Digest *digest)
{
	if (password == nullptr || passwordLength == 0 || salt.empty() || digest == nullptr)
		return false;
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG)))
	{
		return false;
	}
	const NTSTATUS status = BCryptDeriveKeyPBKDF2(
		algorithm,
		const_cast<PUCHAR>(password),
		static_cast<ULONG>(passwordLength),
		reinterpret_cast<PUCHAR>(const_cast<char *>(salt.data())),
		static_cast<ULONG>(salt.size()),
		PAKE_PBKDF2_ITERATIONS,
		digest->data(),
		static_cast<ULONG>(digest->size()),
		0);
	BCryptCloseAlgorithmProvider(algorithm, 0);
	return BCRYPT_SUCCESS(status);
}

void FormatDigest(const remote::RDSSha256Digest &digest, std::wstring *output)
{
	output->resize(digest.size() * 2U);
	for (std::size_t index = 0; index < digest.size(); ++index)
	{
		(*output)[index * 2U] = HEX_ALPHABET[digest[index] >> 4U];
		(*output)[index * 2U + 1U] = HEX_ALPHABET[digest[index] & 0x0fU];
	}
}
}

namespace remote
{
bool RDSDeviceAuthLockout::isLocked(
	std::chrono::steady_clock::time_point now,
	unsigned int *remainingSeconds) const
{
	if (remainingSeconds != nullptr)
		*remainingSeconds = 0;
	if (m_lockedUntil == std::chrono::steady_clock::time_point{} || now >= m_lockedUntil)
		return false;
	if (remainingSeconds != nullptr)
	{
		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_lockedUntil - now).count();
		*remainingSeconds = static_cast<unsigned int>((remaining + 999) / 1000);
	}
	return true;
}

void RDSDeviceAuthLockout::recordFailure(std::chrono::steady_clock::time_point now)
{
	if (m_windowStart == std::chrono::steady_clock::time_point{} || now - m_windowStart > FAILURE_WINDOW)
	{
		m_windowStart = now;
		m_failures = 0;
	}
	++m_failures;
	if (m_failures >= SECOND_LOCKOUT_THRESHOLD)
		m_lockedUntil = now + SECOND_LOCKOUT_DURATION;
	else if (m_failures >= FIRST_LOCKOUT_THRESHOLD)
		m_lockedUntil = now + FIRST_LOCKOUT_DURATION;
}

void RDSDeviceAuthLockout::recordSuccess()
{
	reset();
}

void RDSDeviceAuthLockout::reset()
{
	m_failures = 0;
	m_windowStart = {};
	m_lockedUntil = {};
}

unsigned int RDSDeviceAuthLockout::failureCount() const
{
	return m_failures;
}

bool IsNumericDeviceCode(const std::wstring &code)
{
	if (code.size() != NUMERIC_DEVICE_CODE_LENGTH || code.front() < L'1' || code.front() > L'9')
		return false;
	for (wchar_t character : code)
	{
		if (character < L'0' || character > L'9')
			return false;
	}
	return true;
}

std::wstring FormatDeviceAccessPassword(const std::wstring &password)
{
	std::wstring compact;
	compact.reserve(password.size());
	for (wchar_t character : password)
	{
		if (!IsSeparator(character))
			compact.push_back(character);
	}
	const std::size_t group = compact.size() == 6U ? 3U : 4U;
	std::wstring formatted;
	for (std::size_t index = 0; index < compact.size(); ++index)
	{
		if (index != 0 && index % group == 0)
			formatted.push_back(L' ');
		formatted.push_back(compact[index]);
	}
	SecureZeroMemory(compact.data(), compact.size() * sizeof(wchar_t));
	return formatted;
}

int LoadLocalDeviceCode(std::wstring *code)
{
	if (code == nullptr)
		return ERROR_INVALID_PARAMETER;
	RDSDeviceIdentityPublicKey key{};
	std::wstring fingerprint;
	std::string numericCode;
	if (LoadDeviceIdentityPublicKey(&key) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| FormatDeviceIdentityFingerprint(key, &fingerprint) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| !FormatNumericDeviceCode(fingerprint, &numericCode))
		return ERROR_GEN_FAILURE;
	code->assign(numericCode.begin(), numericCode.end());
	return ERROR_SUCCESS;
}

bool DeviceCodeMatchesFingerprint(const std::wstring &code, const std::wstring &fingerprint)
{
	std::string normalized;
	std::string actual;
	const auto format = NormalizeDeviceCode(code, &normalized);
	if (format == RDSDeviceCodeFormat::NumericDeviceCodeFormat)
		return FormatNumericDeviceCode(fingerprint, &actual) && actual == normalized;
	return format == RDSDeviceCodeFormat::LegacyDeviceCodeFormat
		&& fingerprint.size() == SHA256_DIGEST_SIZE * 2U
		&& NormalizeDeviceCode(fingerprint.substr(0, LEGACY_DEVICE_CODE_LENGTH), &actual)
			== RDSDeviceCodeFormat::LegacyDeviceCodeFormat
		&& actual == normalized;
}

int GenerateDeviceAccessPassword(bool persistent, std::wstring *password)
{
	if (password == nullptr)
		return ERROR_INVALID_PARAMETER;
	std::array<std::uint8_t, PERSISTENT_PASSWORD_LENGTH> bytes{};
	const std::size_t length = persistent ? PERSISTENT_PASSWORD_LENGTH : TEMPORARY_PASSWORD_LENGTH;
	if (!BCRYPT_SUCCESS(BCryptGenRandom(
		nullptr, bytes.data(), static_cast<ULONG>(length), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
		return ERROR_GEN_FAILURE;
	if (!password->empty())
		SecureZeroMemory(password->data(), password->size() * sizeof(wchar_t));
	password->resize(length);
	for (std::size_t index = 0; index < length; ++index)
		(*password)[index] = PASSWORD_ALPHABET[bytes[index] & 31U];
	SecureZeroMemory(bytes.data(), bytes.size());
	return ERROR_SUCCESS;
}

int LoadPersistentDevicePassword(std::wstring *password)
{
	if (password == nullptr)
		return ERROR_INVALID_PARAMETER;
	PCREDENTIALW credential = nullptr;
	if (!CredReadW(PASSWORD_TARGET, CRED_TYPE_GENERIC, 0, &credential))
		return static_cast<int>(GetLastError());
	int result = ERROR_INVALID_DATA;
	const std::size_t storedLength = credential->CredentialBlobSize / sizeof(wchar_t);
	if (credential->CredentialBlob != nullptr
		&& credential->CredentialBlobSize == storedLength * sizeof(wchar_t)
		&& IsPersistentPasswordLength(storedLength))
	{
		std::wstring stored(
			reinterpret_cast<const wchar_t *>(credential->CredentialBlob), storedLength);
		std::array<std::uint8_t, LEGACY_PERSISTENT_PASSWORD_LENGTH> key{};
		std::size_t length = 0;
		if (NormalizePassword(stored, &key, &length) && length == storedLength)
		{
			if (!password->empty())
				SecureZeroMemory(password->data(), password->size() * sizeof(wchar_t));
			*password = stored;
			result = ERROR_SUCCESS;
		}
		SecureZeroMemory(key.data(), key.size());
		SecureZeroMemory(stored.data(), stored.size() * sizeof(wchar_t));
		SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
	}
	CredFree(credential);
	return result;
}

int SavePersistentDevicePassword(const std::wstring &password)
{
	if (!IsPersistentPasswordLength(password.size()))
		return ERROR_INVALID_PARAMETER;
	std::array<std::uint8_t, LEGACY_PERSISTENT_PASSWORD_LENGTH> key{};
	std::size_t length = 0;
	const bool valid = NormalizePassword(password, &key, &length) && length == password.size();
	SecureZeroMemory(key.data(), key.size());
	if (!valid)
		return ERROR_INVALID_PARAMETER;
	CREDENTIALW credential = {};
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = const_cast<LPWSTR>(PASSWORD_TARGET);
	credential.CredentialBlobSize = static_cast<DWORD>(password.size() * sizeof(wchar_t));
	credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t *>(password.data()));
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	return CredWriteW(&credential, 0) ? ERROR_SUCCESS : static_cast<int>(GetLastError());
}

int DeriveDeviceAccessCredentials(
	const std::wstring &code, const std::wstring &password,
	std::wstring *relayToken, std::wstring *bindingKey)
{
	if (relayToken == nullptr || bindingKey == nullptr || relayToken == bindingKey)
		return ERROR_INVALID_PARAMETER;
	std::string normalized;
	const auto format = NormalizeDeviceCode(code, &normalized);
	if (format == RDSDeviceCodeFormat::InvalidDeviceCodeFormat)
		return ERROR_INVALID_PARAMETER;
	std::array<std::uint8_t, LEGACY_PERSISTENT_PASSWORD_LENGTH> key{};
	std::size_t length = 0;
	if (!NormalizePassword(password, &key, &length))
	{
		SecureZeroMemory(key.data(), key.size());
		return ERROR_INVALID_PARAMETER;
	}
	const bool legacy = format == RDSDeviceCodeFormat::LegacyDeviceCodeFormat;
	if (!legacy)
	{
		const std::string salt = "rds/device-access/pake/v3/" + normalized;
		RDSSha256Digest binding{};
		const bool derived = DerivePbkdf2Sha256(key.data(), length, salt, &binding);
		SecureZeroMemory(key.data(), key.size());
		if (derived)
		{
			relayToken->assign(normalized.begin(), normalized.end());
			FormatDigest(binding, bindingKey);
		}
		SecureZeroMemory(binding.data(), binding.size());
		return derived ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
	}
	// Legacy v1 hex routes expose a password-derived token to the Relay and must never accept short codes.
	if (length != LEGACY_PERSISTENT_PASSWORD_LENGTH_V2 && length != LEGACY_PERSISTENT_PASSWORD_LENGTH)
	{
		SecureZeroMemory(key.data(), key.size());
		return ERROR_INVALID_PARAMETER;
	}
	const std::string routeContext = "rds/device-access/relay/v1/" + normalized;
	const std::string bindingContext = "rds/device-access/peer/v1/" + normalized;
	RDSSha256Digest route{};
	RDSSha256Digest binding{};
	const bool derived = ComputeHmacSha256(key.data(), length,
		reinterpret_cast<const std::uint8_t *>(routeContext.data()), routeContext.size(), &route)
			== RDSCryptoHashResult::SuccessCryptoHashResult
		&& ComputeHmacSha256(key.data(), length,
			reinterpret_cast<const std::uint8_t *>(bindingContext.data()), bindingContext.size(), &binding)
			== RDSCryptoHashResult::SuccessCryptoHashResult;
	SecureZeroMemory(key.data(), key.size());
	if (derived)
	{
		FormatDigest(route, relayToken);
		FormatDigest(binding, bindingKey);
	}
	SecureZeroMemory(route.data(), route.size());
	SecureZeroMemory(binding.data(), binding.size());
	return derived ? ERROR_SUCCESS : ERROR_GEN_FAILURE;
}

bool DecodeDeviceAccessBinding(const std::wstring &bindingKey, RDSSha256Digest *digest)
{
	if (digest == nullptr || bindingKey.size() != SHA256_DIGEST_SIZE * 2U)
		return false;
	RDSSha256Digest bytes{};
	bool valid = true;
	for (std::size_t index = 0; index < bytes.size(); ++index)
	{
		const int high = HexDigit(bindingKey[index * 2U]);
		const int low = HexDigit(bindingKey[index * 2U + 1U]);
		if (high < 0 || low < 0)
		{
			valid = false;
			break;
		}
		bytes[index] = static_cast<std::uint8_t>((high << 4U) | low);
	}
	if (valid)
		*digest = bytes;
	SecureZeroMemory(bytes.data(), bytes.size());
	return valid;
}
}
