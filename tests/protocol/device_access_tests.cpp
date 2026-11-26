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
	if (remote::DeriveDeviceAccessCredentials(L"0123-4567-89AB-CDEF-0123", password, &route, &binding) != ERROR_SUCCESS
		|| route != L"db876882f49f94a9c5312283450df4bcec2d1ef10c2157fb0f0d648c148bcec7"
		|| binding != L"456128b8b77a78e3fc7e2a60e043c7cdf7252fdd01dac9be77d8c6a5fae0712d")
	{
		return false;
	}

	return remote::DeriveDeviceAccessCredentials(L"234-567 891", L"abcd efgh jklm npqr", &route, &binding)
			== ERROR_SUCCESS
		&& route == L"e74f66bcc4d6c576e429617ab45002df35de0742bef767d027fa130190a0c5d6"
		&& binding == L"dbb2a9b48e6d2baaa01f5bec7e9e72622ab692e704cfac09a59ad5688f3256b5"
		&& remote::DeriveDeviceAccessCredentials(L"234567891", L"23456789ABCDEFGHJKLMNPQR", &route, &binding)
			== ERROR_SUCCESS
		&& remote::DeriveDeviceAccessCredentials(L"23456789A", password, &route, &binding)
			== ERROR_INVALID_PARAMETER
		&& remote::DeriveDeviceAccessCredentials(L"234567891", L"234567", &route, &binding)
			== ERROR_INVALID_PARAMETER;
}

bool TestGeneratedPasswords()
{
	std::wstring temporary;
	std::wstring persistent;
	std::wstring route;
	std::wstring binding;
	return remote::GenerateDeviceAccessPassword(false, &temporary) == ERROR_SUCCESS
		&& temporary.size() == 13
		&& remote::DeriveDeviceAccessCredentials(L"234567891", temporary, &route, &binding) == ERROR_SUCCESS
		&& remote::GenerateDeviceAccessPassword(true, &persistent) == ERROR_SUCCESS
		&& persistent.size() == 16
		&& remote::DeriveDeviceAccessCredentials(L"234567891", persistent, &route, &binding) == ERROR_SUCCESS
		&& remote::SavePersistentDevicePassword(temporary) == ERROR_INVALID_PARAMETER;
}
}

int main()
{
	if (!TestCodeFormats() || !TestDerivation() || !TestGeneratedPasswords())
	{
		std::cerr << "Device access credential test failed.\n";
		return 1;
	}
	std::cout << "Numeric codes, v1/v2 derivation, and generated credential formats passed.\n";
	return 0;
}
