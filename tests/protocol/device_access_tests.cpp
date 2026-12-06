/*
 * File: device_access_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Verify device code formats and backward-compatible credential derivation.
 * SPDX-License-Identifier: MIT
 */

#include "remote/device_access.h"

#include <windows.h>

#include <iostream>
#include <string>

namespace
{
bool TestCodeFormats()
{
	const std::wstring fingerprint = L"0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
	return remote::DeviceCodeMatchesFingerprint(L"311 926 255", fingerprint)
		&& remote::DeviceCodeMatchesFingerprint(L"311-926-255", fingerprint)
		&& !remote::DeviceCodeMatchesFingerprint(L"311 926 254", fingerprint)
		&& !remote::DeviceCodeMatchesFingerprint(L"311 926 255", fingerprint.substr(0, 63) + L"X")
		&& remote::DeviceCodeMatchesFingerprint(L"0123-4567-89ab-cdef-0123", fingerprint);
}

bool TestDerivation()
{
	std::wstring route;
	std::wstring binding;
	const std::wstring password = L"ABCDEFGHJKLMNPQR";
	// Legacy 20-hex device code preserves v1 derivation for legacy 16/24-char passwords
	// and must reject 6/8/13-char short codes to prevent offline-crackable relay tokens.
	if (remote::DeriveDeviceAccessCredentials(L"0123-4567-89AB-CDEF-0123", password, &route, &binding) != ERROR_SUCCESS
		|| route != L"db876882f49f94a9c5312283450df4bcec2d1ef10c2157fb0f0d648c148bcec7"
		|| binding != L"456128b8b77a78e3fc7e2a60e043c7cdf7252fdd01dac9be77d8c6a5fae0712d"
		|| remote::DeriveDeviceAccessCredentials(L"0123-4567-89AB-CDEF-0123", L"K7M3P9", &route, &binding)
			!= ERROR_INVALID_PARAMETER
		|| remote::DeriveDeviceAccessCredentials(L"0123-4567-89AB-CDEF-0123", L"K7M3P9Q2", &route, &binding)
			!= ERROR_INVALID_PARAMETER
		|| remote::DeriveDeviceAccessCredentials(L"0123-4567-89AB-CDEF-0123", L"K7M3P9Q2W4X8Z", &route, &binding)
			!= ERROR_INVALID_PARAMETER)
	{
		return false;
	}

	// Numeric 9-digit device code routes directly by device code and derives a deterministic PAKE secret.
	std::wstring bindingSpaced;
	std::wstring bindingDifferent;
	if (remote::DeriveDeviceAccessCredentials(L"234-567 891", L"k7m 3p9", &route, &binding) != ERROR_SUCCESS
		|| route != L"234567891"
		|| binding.size() != 64U
		|| remote::DeriveDeviceAccessCredentials(L"234567891", L"K7M3P9", &route, &bindingSpaced) != ERROR_SUCCESS
		|| route != L"234567891"
		|| binding != bindingSpaced
		|| remote::DeriveDeviceAccessCredentials(L"234567891", L"K7M3P8", &route, &bindingDifferent) != ERROR_SUCCESS
		|| binding == bindingDifferent)
	{
		return false;
	}

	return remote::IsNumericDeviceCode(L"234567891")
		&& !remote::IsNumericDeviceCode(L"034567891")
		&& remote::FormatDeviceAccessPassword(L"K7M3P9") == L"K7M 3P9"
		&& remote::FormatDeviceAccessPassword(L"K7M3P9Q2") == L"K7M3 P9Q2"
		&& remote::DeriveDeviceAccessCredentials(L"234567891", L"23456789ABCDEFGHJKLMNPQR", &route, &binding)
			== ERROR_SUCCESS
		&& remote::DeriveDeviceAccessCredentials(L"23456789A", password, &route, &binding)
			== ERROR_INVALID_PARAMETER
		&& remote::DeriveDeviceAccessCredentials(L"234567891", L"23456", &route, &binding)
			== ERROR_INVALID_PARAMETER;
}

bool TestGeneratedPasswords()
{
	std::wstring temporary;
	std::wstring persistent;
	std::wstring route;
	std::wstring binding;
	return remote::GenerateDeviceAccessPassword(false, &temporary) == ERROR_SUCCESS
		&& temporary.size() == 6
		&& remote::DeriveDeviceAccessCredentials(L"234567891", temporary, &route, &binding) == ERROR_SUCCESS
		&& route == L"234567891"
		&& remote::GenerateDeviceAccessPassword(true, &persistent) == ERROR_SUCCESS
		&& persistent.size() == 6
		&& remote::DeriveDeviceAccessCredentials(L"234567891", persistent, &route, &binding) == ERROR_SUCCESS
		&& route == L"234567891"
		&& remote::DeriveDeviceAccessCredentials(L"234567891", L"K7M3P9Q2", &route, &binding) == ERROR_SUCCESS
		&& route == L"234567891"
		&& remote::SavePersistentDevicePassword(L"K7M3P") == ERROR_INVALID_PARAMETER;
}

bool TestHostAuthLockout()
{
	remote::RDSDeviceAuthLockout lockout;
	const auto t0 = std::chrono::steady_clock::now();
	unsigned int remaining = 0;
	// Serial attempts obeying the lockout gate: 5 failures trigger 60s lockout.
	for (unsigned int attempt = 0; attempt < 4U; ++attempt)
	{
		const auto now = t0 + std::chrono::seconds(attempt);
		if (lockout.isLocked(now, &remaining))
			return false;
		lockout.recordFailure(now);
	}
	lockout.recordFailure(t0 + std::chrono::seconds(4));
	if (!lockout.isLocked(t0 + std::chrono::seconds(4), &remaining) || remaining != 60U)
		return false;
	// Wait for 60s lockout to expire before attempt #6, #7, and #8.
	auto cursor = t0 + std::chrono::seconds(65);
	for (unsigned int attempt = 6U; attempt <= 7U; ++attempt)
	{
		if (lockout.isLocked(cursor, &remaining))
			return false;
		lockout.recordFailure(cursor);
		if (!lockout.isLocked(cursor, &remaining) || remaining != 60U)
			return false;
		cursor += std::chrono::seconds(61);
	}
	// Attempt #8 within the 900s window must escalate to the 300s lockout.
	if (lockout.isLocked(cursor, &remaining))
		return false;
	lockout.recordFailure(cursor);
	if (!lockout.isLocked(cursor, &remaining) || remaining != 300U)
		return false;
	if (lockout.isLocked(cursor + std::chrono::seconds(300), &remaining))
		return false;
	// A successful auth clears all failures and lockouts.
	lockout.recordSuccess();
	return !lockout.isLocked(cursor + std::chrono::seconds(1), &remaining) && lockout.failureCount() == 0U;
}
}

int main()
{
	if (!TestCodeFormats() || !TestDerivation() || !TestGeneratedPasswords() || !TestHostAuthLockout())
	{
		std::cerr << "Device access credential test failed.\n";
		return 1;
	}
	std::cout << "Numeric codes, v3 PAKE derivation, short passwords, and host lockout passed.\n";
	return 0;
}
