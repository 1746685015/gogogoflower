/*
 * File: system_image_backup_tests.cpp
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Verify that system image targets are unambiguous before launching Windows Backup.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <array>
#include <iostream>
#include <string>

#include "system_image_backup.h"

int main()
{
	std::array<wchar_t, MAX_PATH> windowsDirectory{};
	const UINT length = GetWindowsDirectoryW(windowsDirectory.data(), static_cast<UINT>(windowsDirectory.size()));
	if (length < 3 || length >= windowsDirectory.size())
		return 1;
	const std::wstring systemDrive(windowsDirectory.data(), 3);
	const std::wstring separateDrive = (systemDrive.front() == L'Z' || systemDrive.front() == L'z') ? L"Y:\\" : L"Z:\\";
	std::wstring target;
	if (remote::ResolveSystemImageStorage(systemDrive, &target) != HRESULT_FROM_WIN32(ERROR_INVALID_DRIVE)
		|| FAILED(remote::ResolveSystemImageStorage(separateDrive, &target)) || target != separateDrive
		|| FAILED(remote::ResolveSystemImageStorage(L"\\\\lab-server\\backup share", &target))
		|| target != L"\\\\lab-server\\backup share")
	{
		std::cerr << "System backup target validation failed.\n";
		return 2;
	}
	for (const auto *invalid : {L"", L"C:folder", L"Z:\\folder", L"\\\\lab-server",
		L"\\\\lab-server\\share\\..", L"\\\\?\\Z:\\", L"\\\\lab-server\\share\""})
	{
		if (SUCCEEDED(remote::ResolveSystemImageStorage(invalid, &target)))
		{
			std::cerr << "An ambiguous backup destination was accepted.\n";
			return 3;
		}
	}
	return 0;
}
