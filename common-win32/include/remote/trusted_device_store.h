/*
 * File: trusted_device_store.h
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Persist user-approved peer device fingerprints and revocation state.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TRUSTED_DEVICE_STORE_H_
#define REMOTE_TRUSTED_DEVICE_STORE_H_

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace remote
{
struct RDSTrustedDeviceRecord
{
	std::wstring fingerprint;
	std::wstring displayName;
	std::wstring permissionScope;
	std::uint64_t lastSeenFileTime;
};

HRESULT FindTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint,
	RDSTrustedDeviceRecord *record);
HRESULT RememberTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint);
HRESULT ListTrustedDevices(
	bool localServerRole,
	std::vector<RDSTrustedDeviceRecord> *records);
HRESULT RevokeTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint);
HRESULT RevokeAllTrustedDevices(bool localServerRole);
std::wstring FormatTrustedDeviceFingerprint(const std::wstring &fingerprint);
std::wstring FormatTrustedDeviceLastSeen(std::uint64_t lastSeenFileTime);
}

#endif // REMOTE_TRUSTED_DEVICE_STORE_H_
