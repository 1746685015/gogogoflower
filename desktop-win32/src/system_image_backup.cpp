/*
 * File: system_image_backup.cpp
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Use Windows Backup to write critical volumes to separate storage.
 * SPDX-License-Identifier: MIT
 */

#include "system_image_backup.h"

#include <objbase.h>

#include <array>
#include <utility>

#include "remote/process_privilege.h"
#include "remote/remote_file_browser.h"

namespace
{
bool IsUncStorage(const std::wstring &path)
{
	return path.rfind(L"\\\\", 0) == 0
		&& remote::IsSafeRemoteRelativePath(path.substr(2), false)
		&& path.find(L'\\', 2) != std::wstring::npos;
}
}

namespace remote
{
HRESULT ResolveSystemImageStorage(const std::wstring &selected, std::wstring *destination)
{
	std::wstring path;
	if (destination == nullptr || selected.empty() || selected.find(L'"') != std::wstring::npos
		|| selected.find(L'\0') != std::wstring::npos)
		return E_INVALIDARG;
	const wchar_t drive = selected.front();
	const bool localVolume = selected.size() == 3
		&& ((drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z'))
		&& selected[1] == L':' && selected[2] == L'\\';
	if ((!localVolume && !IsUncStorage(selected)) || !CanonicalRemoteRoot(selected, &path)
		|| (IsUncStorage(path) && path.size() + 43 >= MAX_PATH))
		return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
	if (localVolume)
	{
		std::array<wchar_t, MAX_PATH> windowsDirectory{};
		const UINT length = GetWindowsDirectoryW(windowsDirectory.data(), static_cast<UINT>(windowsDirectory.size()));
		if (length < 3 || length >= windowsDirectory.size())
			return E_FAIL;
		if (CompareStringOrdinal(path.c_str(), 2, windowsDirectory.data(), 2, TRUE) == CSTR_EQUAL)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DRIVE);
	}
	*destination = std::move(path);
	return S_OK;
}

HRESULT StartSystemImageBackup(const std::wstring &destination, HANDLE *process, std::wstring *backupTarget)
{
	if (process == nullptr || backupTarget == nullptr)
		return E_POINTER;
	*process = nullptr;
	bool elevated = false;
	const DWORD elevation = QueryProcessElevation(&elevated);
	if (elevation != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(elevation);
	if (!elevated)
		return HRESULT_FROM_WIN32(ERROR_ELEVATION_REQUIRED);

	std::wstring target;
	const HRESULT resolved = ResolveSystemImageStorage(destination, &target);
	if (FAILED(resolved))
		return resolved;
	std::array<wchar_t, MAX_PATH> systemDirectory{};
	const UINT length = GetSystemDirectoryW(systemDirectory.data(), static_cast<UINT>(systemDirectory.size()));
	if (length == 0 || length >= systemDirectory.size())
		return E_FAIL;
	std::wstring directory(systemDirectory.data(), length);
	BOOL wow64 = FALSE;
	if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64)
	{
		std::array<wchar_t, MAX_PATH> windowsDirectory{};
		const UINT windowsLength = GetWindowsDirectoryW(windowsDirectory.data(), static_cast<UINT>(windowsDirectory.size()));
		if (windowsLength == 0 || windowsLength >= windowsDirectory.size())
			return E_FAIL;
		directory = std::wstring(windowsDirectory.data(), windowsLength) + L"\\Sysnative";
	}
	const std::wstring executable = directory + L"\\wbadmin.exe";
	const DWORD attributes = GetFileAttributesW(executable.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
	const bool network = IsUncStorage(target);
	if (network)
	{
		// Windows Backup can replace a previous image on the same network target.
		// Give every run its own directory so earlier images remain usable.
		GUID identifier{};
		std::array<wchar_t, 40> suffix{};
		if (FAILED(CoCreateGuid(&identifier))
			|| StringFromGUID2(identifier, suffix.data(), static_cast<int>(suffix.size())) == 0)
			return E_FAIL;
		target += L"\\rds-" + std::wstring(suffix.data());
		if (!CreateDirectoryW(target.c_str(), nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
	}
	else
	{
		const UINT driveType = GetDriveTypeW(target.c_str());
		if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DRIVE);
		target.resize(2);
	}

	std::wstring command = L"\"" + executable + L"\" start backup -allCritical -quiet -backupTarget:\"" + target + L"\"";
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION launched{};
	if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
		CREATE_NEW_CONSOLE, nullptr, nullptr, &startup, &launched))
	{
		const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
		if (network)
			RemoveDirectoryW(target.c_str());
		return result;
	}
	CloseHandle(launched.hThread);
	*process = launched.hProcess;
	*backupTarget = std::move(target);
	return S_OK;
}
}
