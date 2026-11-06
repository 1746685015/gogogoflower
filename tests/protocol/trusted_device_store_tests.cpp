/*
 * File: trusted_device_store_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Verify persistent peer trust lookup, listing, and revocation.
 * SPDX-License-Identifier: MIT
 */

#include "remote/pairing_token.h"
#include "remote/trusted_device_store.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

int wmain()
{
	std::wstring fingerprint;
	if (remote::GeneratePairingToken(&fingerprint) != ERROR_SUCCESS)
	{
		std::wcerr << L"Test fingerprint generation failed.\n";
		return 1;
	}
	remote::RevokeTrustedDevice(true, fingerprint);
	if (FAILED(remote::RememberTrustedDevice(true, fingerprint)))
	{
		std::wcerr << L"Trusted device persistence failed.\n";
		return 2;
	}

	remote::RDSTrustedDeviceRecord record;
	if (FAILED(remote::FindTrustedDevice(true, fingerprint, &record))
		|| record.fingerprint != fingerprint
		|| record.displayName.find(L"Client ") != 0
		|| record.permissionScope.empty()
		|| record.lastSeenFileTime == 0)
	{
		remote::RevokeTrustedDevice(true, fingerprint);
		std::wcerr << L"Trusted device lookup failed.\n";
		return 3;
	}

	std::vector<remote::RDSTrustedDeviceRecord> records;
	if (FAILED(remote::ListTrustedDevices(true, &records))
		|| std::none_of(
			records.begin(),
			records.end(),
			[&fingerprint](const remote::RDSTrustedDeviceRecord &candidate) {
				return candidate.fingerprint == fingerprint;
			}))
	{
		remote::RevokeTrustedDevice(true, fingerprint);
		std::wcerr << L"Trusted device enumeration failed.\n";
		return 4;
	}

	if (remote::FormatTrustedDeviceLastSeen(record.lastSeenFileTime) == L"unknown"
		|| FAILED(remote::RevokeTrustedDevice(true, fingerprint))
		|| SUCCEEDED(remote::FindTrustedDevice(true, fingerprint, &record)))
	{
		std::wcerr << L"Trusted device revocation failed.\n";
		return 5;
	}

	std::wcout << L"Trusted device store tests passed.\n";
	return 0;
}
