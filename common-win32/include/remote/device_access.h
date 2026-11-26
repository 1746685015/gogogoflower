/*
 * File: device_access.h
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Provide stable device codes and scoped access credentials.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_DEVICE_ACCESS_H_
#define REMOTE_DEVICE_ACCESS_H_

#include <string>

#include "remote/crypto_hash.h"

namespace remote
{
// Numeric display codes are routing aliases. Device signatures still use the full fingerprint.
int LoadLocalDeviceCode(std::wstring *code);
int GenerateDeviceAccessPassword(bool persistent, std::wstring *password);
int LoadPersistentDevicePassword(std::wstring *password);
int SavePersistentDevicePassword(const std::wstring &password);
// Preserve v1 derivation when connecting to devices that advertise the previous hexadecimal code.
int DeriveDeviceAccessCredentials(
	const std::wstring &code, const std::wstring &password,
	std::wstring *relayToken, std::wstring *bindingKey);
bool DeviceCodeMatchesFingerprint(const std::wstring &code, const std::wstring &fingerprint);
bool DecodeDeviceAccessBinding(const std::wstring &bindingKey, RDSSha256Digest *digest);
}

#endif // REMOTE_DEVICE_ACCESS_H_
