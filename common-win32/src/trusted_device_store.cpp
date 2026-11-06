/*
 * File: trusted_device_store.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Store scoped peer trust records in Windows Credential Manager.
 * SPDX-License-Identifier: MIT
 */

#include "remote/trusted_device_store.h"

#include <windows.h>
#include <wincred.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>

namespace
{
constexpr wchar_t SERVER_TRUST_PREFIX[] =
	L"RemoteDesktopCourseProject/TrustedDevice/Server/";
constexpr wchar_t CLIENT_TRUST_PREFIX[] =
	L"RemoteDesktopCourseProject/TrustedDevice/Client/";
constexpr wchar_t PERMISSION_SCOPE[] =
	L"Encrypted transport only; interactive control requires per-session approval";

const wchar_t *TrustPrefix(bool localServerRole)
{
	return localServerRole ? SERVER_TRUST_PREFIX : CLIENT_TRUST_PREFIX;
}

bool IsValidFingerprint(const std::wstring &fingerprint)
{
	return fingerprint.size() == 64U
		&& std::all_of(
			fingerprint.begin(),
			fingerprint.end(),
			[](wchar_t character) {
				return (character >= L'0' && character <= L'9')
					|| (character >= L'a' && character <= L'f');
			});
}

std::wstring CredentialTarget(
	bool localServerRole,
	const std::wstring &fingerprint)
{
	return std::wstring(TrustPrefix(localServerRole)) + fingerprint;
}

std::wstring DefaultDisplayName(
	bool localServerRole,
	const std::wstring &fingerprint)
{
	return std::wstring(localServerRole ? L"Client " : L"Server ")
		+ fingerprint.substr(0, 12U);
}

std::uint64_t CurrentFileTime()
{
	FILETIME fileTime = {};
	GetSystemTimeAsFileTime(&fileTime);
	ULARGE_INTEGER value = {};
	value.LowPart = fileTime.dwLowDateTime;
	value.HighPart = fileTime.dwHighDateTime;
	return value.QuadPart;
}

bool IsValidField(const std::wstring &value)
{
	return !value.empty() && value.find(L'\n') == std::wstring::npos
		&& value.find(L'\r') == std::wstring::npos;
}

HRESULT ParseCredential(
	const CREDENTIALW &credential,
	remote::RDSTrustedDeviceRecord *record)
{
	if (record == nullptr || credential.CredentialBlob == nullptr
		|| credential.CredentialBlobSize % sizeof(wchar_t) != 0)
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	const wchar_t *data = reinterpret_cast<const wchar_t *>(
		credential.CredentialBlob);
	std::wstring serialized(
		data,
		credential.CredentialBlobSize / sizeof(wchar_t));
	std::array<std::wstring, 5> fields;
	std::size_t start = 0;
	for (std::size_t index = 0; index < fields.size(); ++index)
	{
		const std::size_t separator = serialized.find(L'\n', start);
		if (index + 1U == fields.size())
		{
			if (separator != std::wstring::npos)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			fields[index] = serialized.substr(start);
		}
		else
		{
			if (separator == std::wstring::npos)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			fields[index] = serialized.substr(start, separator - start);
			start = separator + 1U;
		}
	}
	if (fields[0] != L"1" || !IsValidFingerprint(fields[1])
		|| !IsValidField(fields[2]) || !IsValidField(fields[3]))
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	wchar_t *end = nullptr;
	const unsigned long long lastSeen = std::wcstoull(fields[4].c_str(), &end, 10);
	if (end == nullptr || end == fields[4].c_str() || *end != L'\0' || lastSeen == 0)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	record->fingerprint = fields[1];
	record->displayName = fields[2];
	record->permissionScope = fields[3];
	record->lastSeenFileTime = static_cast<std::uint64_t>(lastSeen);
	return S_OK;
}

HRESULT WriteCredential(
	bool localServerRole,
	const remote::RDSTrustedDeviceRecord &record)
{
	if (!IsValidFingerprint(record.fingerprint)
		|| !IsValidField(record.displayName)
		|| !IsValidField(record.permissionScope)
		|| record.lastSeenFileTime == 0)
	{
		return E_INVALIDARG;
	}
	const std::wstring target = CredentialTarget(
		localServerRole,
		record.fingerprint);
	std::wstring serialized = L"1\n" + record.fingerprint + L"\n"
		+ record.displayName + L"\n" + record.permissionScope + L"\n"
		+ std::to_wstring(record.lastSeenFileTime);
	const std::size_t byteCount = serialized.size() * sizeof(wchar_t);
	if (byteCount > CRED_MAX_CREDENTIAL_BLOB_SIZE)
		return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
	CREDENTIALW credential = {};
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = const_cast<LPWSTR>(target.c_str());
	credential.CredentialBlobSize = static_cast<DWORD>(byteCount);
	credential.CredentialBlob = reinterpret_cast<LPBYTE>(serialized.data());
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	credential.UserName = const_cast<LPWSTR>(record.displayName.c_str());
	const BOOL written = CredWriteW(&credential, 0);
	const DWORD error = written ? ERROR_SUCCESS : GetLastError();
	SecureZeroMemory(serialized.data(), serialized.size() * sizeof(wchar_t));
	return written ? S_OK : HRESULT_FROM_WIN32(error);
}
}

namespace remote
{
HRESULT FindTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint,
	RDSTrustedDeviceRecord *record)
{
	if (!IsValidFingerprint(fingerprint) || record == nullptr)
		return E_INVALIDARG;
	const std::wstring target = CredentialTarget(localServerRole, fingerprint);
	PCREDENTIALW credential = nullptr;
	if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &credential))
		return HRESULT_FROM_WIN32(GetLastError());
	HRESULT result = ParseCredential(*credential, record);
	if (SUCCEEDED(result) && record->fingerprint != fingerprint)
		result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	CredFree(credential);
	return result;
}

HRESULT RememberTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint)
{
	if (!IsValidFingerprint(fingerprint))
		return E_INVALIDARG;
	RDSTrustedDeviceRecord record;
	if (FAILED(FindTrustedDevice(localServerRole, fingerprint, &record)))
	{
		record.fingerprint = fingerprint;
		record.displayName = DefaultDisplayName(localServerRole, fingerprint);
		record.permissionScope = PERMISSION_SCOPE;
	}
	record.lastSeenFileTime = CurrentFileTime();
	return WriteCredential(localServerRole, record);
}

HRESULT ListTrustedDevices(
	bool localServerRole,
	std::vector<RDSTrustedDeviceRecord> *records)
{
	if (records == nullptr)
		return E_POINTER;
	records->clear();
	const std::wstring filter = std::wstring(TrustPrefix(localServerRole)) + L"*";
	DWORD count = 0;
	PCREDENTIALW *credentials = nullptr;
	if (!CredEnumerateW(filter.c_str(), 0, &count, &credentials))
	{
		const DWORD error = GetLastError();
		return error == ERROR_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(error);
	}
	for (DWORD index = 0; index < count; ++index)
	{
		RDSTrustedDeviceRecord record;
		if (credentials[index] != nullptr
			&& SUCCEEDED(ParseCredential(*credentials[index], &record)))
		{
			const std::wstring expectedTarget = CredentialTarget(
				localServerRole,
				record.fingerprint);
			if (credentials[index]->TargetName != nullptr
				&& expectedTarget == credentials[index]->TargetName)
			{
				records->push_back(std::move(record));
			}
		}
	}
	CredFree(credentials);
	std::sort(
		records->begin(),
		records->end(),
		[](const RDSTrustedDeviceRecord &left, const RDSTrustedDeviceRecord &right) {
			return left.lastSeenFileTime > right.lastSeenFileTime;
		});
	return S_OK;
}

HRESULT RevokeTrustedDevice(
	bool localServerRole,
	const std::wstring &fingerprint)
{
	if (!IsValidFingerprint(fingerprint))
		return E_INVALIDARG;
	const std::wstring target = CredentialTarget(localServerRole, fingerprint);
	if (CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0))
		return S_OK;
	const DWORD error = GetLastError();
	return error == ERROR_NOT_FOUND ? S_FALSE : HRESULT_FROM_WIN32(error);
}

HRESULT RevokeAllTrustedDevices(bool localServerRole)
{
	std::vector<RDSTrustedDeviceRecord> records;
	const HRESULT listResult = ListTrustedDevices(localServerRole, &records);
	if (FAILED(listResult))
		return listResult;
	HRESULT result = S_OK;
	for (const RDSTrustedDeviceRecord &record : records)
	{
		const HRESULT revokeResult = RevokeTrustedDevice(
			localServerRole,
			record.fingerprint);
		if (FAILED(revokeResult) && SUCCEEDED(result))
			result = revokeResult;
	}
	return result;
}

std::wstring FormatTrustedDeviceFingerprint(const std::wstring &fingerprint)
{
	if (!IsValidFingerprint(fingerprint))
		return L"invalid";
	std::wstring formatted;
	formatted.reserve(fingerprint.size() + 7U);
	for (std::size_t index = 0; index < fingerprint.size(); ++index)
	{
		if (index != 0 && index % 8U == 0)
			formatted.push_back(L' ');
		formatted.push_back(fingerprint[index]);
	}
	return formatted;
}

std::wstring FormatTrustedDeviceLastSeen(std::uint64_t lastSeenFileTime)
{
	ULARGE_INTEGER value = {};
	value.QuadPart = lastSeenFileTime;
	FILETIME fileTime = {};
	fileTime.dwLowDateTime = value.LowPart;
	fileTime.dwHighDateTime = value.HighPart;
	FILETIME localFileTime = {};
	SYSTEMTIME systemTime = {};
	if (!FileTimeToLocalFileTime(&fileTime, &localFileTime)
		|| !FileTimeToSystemTime(&localFileTime, &systemTime))
	{
		return L"unknown";
	}
	wchar_t buffer[32] = {};
	if (swprintf_s(
		buffer,
		L"%04u-%02u-%02u %02u:%02u:%02u",
		systemTime.wYear,
		systemTime.wMonth,
		systemTime.wDay,
		systemTime.wHour,
		systemTime.wMinute,
		systemTime.wSecond) < 0)
	{
		return L"unknown";
	}
	return buffer;
}
}
