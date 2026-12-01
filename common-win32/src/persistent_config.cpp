/*
 * File: persistent_config.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Implement secure opt-in connection persistence and visible per-user startup.
 * SPDX-License-Identifier: MIT
 */

#include "remote/persistent_config.h"

#include <windows.h>
#include <wincred.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace
{
constexpr wchar_t SERVER_TARGET[] = L"RemoteDesktopCourseProject/Server";
constexpr wchar_t CLIENT_TARGET[] = L"RemoteDesktopCourseProject/Client";
constexpr wchar_t RUN_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t SERVER_RUN_VALUE[] = L"RemoteDesktopCourseProjectServer";
constexpr wchar_t DESKTOP_RUN_VALUE[] = L"RemoteDesktopCourseProjectDesktop";
constexpr wchar_t STORAGE_KEY[] = L"Software\\RemoteDesktopCourseProject\\Backup";
constexpr wchar_t STORAGE_VALUE[] = L"ReceiveDirectory";

const wchar_t *StartupValue(remote::RDSLoginStartupTarget target)
{
	return target == remote::RDSLoginStartupTarget::DesktopLoginStartupTarget
		? DESKTOP_RUN_VALUE : SERVER_RUN_VALUE;
}

const wchar_t *CredentialTarget(bool serverRole)
{
	return serverRole ? SERVER_TARGET : CLIENT_TARGET;
}

bool IsValidField(const std::wstring &value)
{
	return !value.empty() && value.find(L'\n') == std::wstring::npos
		&& value.find(L'\r') == std::wstring::npos;
}
}

namespace remote
{
RDSPersistentConnection::RDSPersistentConnection()
	: address()
	, port(0)
	, pairingKey()
{
}

HRESULT SavePersistentConnection(
	bool serverRole,
	const RDSPersistentConnection &connection)
{
	if (!IsValidField(connection.address) || !IsValidField(connection.pairingKey)
		|| connection.port == 0)
		return E_INVALIDARG;
	std::wstring serialized = L"1\n" + connection.address + L"\n"
		+ std::to_wstring(connection.port) + L"\n" + connection.pairingKey;
	const std::size_t bytes = serialized.size() * sizeof(wchar_t);
	if (bytes > CRED_MAX_CREDENTIAL_BLOB_SIZE)
		return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);

	CREDENTIALW credential = {};
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = const_cast<LPWSTR>(CredentialTarget(serverRole));
	credential.CredentialBlobSize = static_cast<DWORD>(bytes);
	credential.CredentialBlob = reinterpret_cast<LPBYTE>(serialized.data());
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	credential.UserName = const_cast<LPWSTR>(L"current-user");
	const BOOL saved = CredWriteW(&credential, 0);
	const DWORD error = saved ? ERROR_SUCCESS : GetLastError();
	SecureZeroMemory(serialized.data(), serialized.size() * sizeof(wchar_t));
	return saved ? S_OK : HRESULT_FROM_WIN32(error);
}

HRESULT LoadPersistentConnection(
	bool serverRole,
	RDSPersistentConnection *connection)
{
	if (connection == nullptr)
		return E_POINTER;
	PCREDENTIALW credential = nullptr;
	if (!CredReadW(
		CredentialTarget(serverRole),
		CRED_TYPE_GENERIC,
		0,
		&credential))
		return HRESULT_FROM_WIN32(GetLastError());
	HRESULT result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	if (credential->CredentialBlob != nullptr
		&& credential->CredentialBlobSize % sizeof(wchar_t) == 0)
	{
		const wchar_t *data = reinterpret_cast<const wchar_t *>(
			credential->CredentialBlob);
		std::wstring serialized(
			data,
			credential->CredentialBlobSize / sizeof(wchar_t));
		const std::size_t first = serialized.find(L'\n');
		const std::size_t second = serialized.find(L'\n', first + 1U);
		const std::size_t third = serialized.find(L'\n', second + 1U);
		if (first != std::wstring::npos && second != std::wstring::npos
			&& third != std::wstring::npos && serialized.substr(0, first) == L"1")
		{
			const std::wstring address = serialized.substr(first + 1U, second - first - 1U);
			const std::wstring portText = serialized.substr(second + 1U, third - second - 1U);
			const std::wstring key = serialized.substr(third + 1U);
			wchar_t *end = nullptr;
			const unsigned long port = std::wcstoul(portText.c_str(), &end, 10);
			if (IsValidField(address) && IsValidField(key) && end != nullptr
				&& *end == L'\0' && port > 0 && port <= 65535)
			{
				connection->address = address;
				connection->port = static_cast<std::uint16_t>(port);
				connection->pairingKey = key;
				result = S_OK;
			}
		}
		SecureZeroMemory(serialized.data(), serialized.size() * sizeof(wchar_t));
	}
	CredFree(credential);
	return result;
}

HRESULT DeletePersistentConnection(bool serverRole)
{
	if (CredDeleteW(CredentialTarget(serverRole), CRED_TYPE_GENERIC, 0))
		return S_OK;
	const DWORD error = GetLastError();
	return error == ERROR_NOT_FOUND ? S_FALSE : HRESULT_FROM_WIN32(error);
}

HRESULT SetLoginStartupEnabled(RDSLoginStartupTarget target, bool enabled)
{
	HKEY key = nullptr;
	LONG result = RegCreateKeyExW(
		HKEY_CURRENT_USER,
		RUN_KEY,
		0,
		nullptr,
		REG_OPTION_NON_VOLATILE,
		KEY_SET_VALUE,
		nullptr,
		&key,
		nullptr);
	if (result != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(result);
	if (enabled)
	{
		std::array<wchar_t, 32768> path = {};
		const DWORD length = GetModuleFileNameW(
			nullptr,
			path.data(),
			static_cast<DWORD>(path.size()));
		if (length == 0 || length >= path.size())
			result = GetLastError() == ERROR_SUCCESS ? ERROR_BUFFER_OVERFLOW : GetLastError();
		else
		{
			const std::wstring command = L"\"" + std::wstring(path.data(), length)
				+ L"\" --startup";
			result = RegSetValueExW(
				key,
				StartupValue(target),
				0,
				REG_SZ,
				reinterpret_cast<const BYTE *>(command.c_str()),
				static_cast<DWORD>((command.size() + 1U) * sizeof(wchar_t)));
		}
	}
	else
	{
		result = RegDeleteValueW(key, StartupValue(target));
		if (result == ERROR_FILE_NOT_FOUND)
			result = ERROR_SUCCESS;
	}
	RegCloseKey(key);
	return HRESULT_FROM_WIN32(result);
}

bool IsLoginStartupEnabled(RDSLoginStartupTarget target)
{
	HKEY key = nullptr;
	const LONG result = RegOpenKeyExW(
		HKEY_CURRENT_USER,
		RUN_KEY,
		0,
		KEY_QUERY_VALUE,
		&key);
	if (result != ERROR_SUCCESS)
		return false;
	const LONG queryResult = RegQueryValueExW(
		key,
		StartupValue(target),
		nullptr,
		nullptr,
		nullptr,
		nullptr);
	RegCloseKey(key);
	return queryResult == ERROR_SUCCESS;
}

HRESULT SaveBackupStorageDirectory(const std::wstring &directory)
{
	if (directory.empty() || directory.size() >= 32768 || directory.find(L'\0') != std::wstring::npos)
		return E_INVALIDARG;
	const auto bytes = static_cast<DWORD>((directory.size() + 1) * sizeof(wchar_t));
	return HRESULT_FROM_WIN32(RegSetKeyValueW(HKEY_CURRENT_USER, STORAGE_KEY, STORAGE_VALUE,
		REG_SZ, directory.c_str(), bytes));
}

std::wstring LoadBackupStorageDirectory()
{
	std::vector<wchar_t> directory(32768);
	DWORD bytes = static_cast<DWORD>(directory.size() * sizeof(wchar_t));
	if (RegGetValueW(HKEY_CURRENT_USER, STORAGE_KEY, STORAGE_VALUE,
		RRF_RT_REG_SZ, nullptr, directory.data(), &bytes) != ERROR_SUCCESS)
		return {};
	return std::wstring(directory.data());
}
}
