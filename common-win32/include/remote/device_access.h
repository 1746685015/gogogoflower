/*
 * File: device_access.h
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Provide stable device codes and scoped access credentials.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_DEVICE_ACCESS_H_
#define REMOTE_DEVICE_ACCESS_H_

#include <chrono>
#include <string>

#include "remote/crypto_hash.h"

namespace remote
{
class RDSDeviceAuthLockout final
{
public:
	static constexpr unsigned int FIRST_LOCKOUT_THRESHOLD = 5U;
	static constexpr unsigned int SECOND_LOCKOUT_THRESHOLD = 8U;
	static constexpr std::chrono::seconds FAILURE_WINDOW{900};
	static constexpr std::chrono::seconds FIRST_LOCKOUT_DURATION{60};
	static constexpr std::chrono::seconds SECOND_LOCKOUT_DURATION{300};

	bool isLocked(
		std::chrono::steady_clock::time_point now,
		unsigned int *remainingSeconds = nullptr) const;
	void recordFailure(std::chrono::steady_clock::time_point now);
	void recordSuccess();
	void reset();
	unsigned int failureCount() const;

private:
	unsigned int m_failures = 0;
	std::chrono::steady_clock::time_point m_windowStart{};
	std::chrono::steady_clock::time_point m_lockedUntil{};
};

// Numeric display codes are routing aliases. Device signatures still use the full fingerprint.
int LoadLocalDeviceCode(std::wstring *code);
bool IsNumericDeviceCode(const std::wstring &code);
int GenerateDeviceAccessPassword(bool persistent, std::wstring *password);
std::wstring FormatDeviceAccessPassword(const std::wstring &password);
int LoadPersistentDevicePassword(std::wstring *password);
int SavePersistentDevicePassword(const std::wstring &password);
// Numeric v3 codes route by 9-digit device code and derive a PBKDF2 SPAKE2 secret; legacy v1 hex codes stay compatible.
int DeriveDeviceAccessCredentials(
	const std::wstring &code, const std::wstring &password,
	std::wstring *relayToken, std::wstring *bindingKey);
bool DeviceCodeMatchesFingerprint(const std::wstring &code, const std::wstring &fingerprint);
bool DecodeDeviceAccessBinding(const std::wstring &bindingKey, RDSSha256Digest *digest);
}

#endif // REMOTE_DEVICE_ACCESS_H_
