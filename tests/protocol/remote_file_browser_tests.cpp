/*
 * File: remote_file_browser_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Verify authorized-root confinement and bounded remote directory listings.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <iostream>
#include <string>

#include "remote/remote_file_browser.h"

namespace
{
bool WriteTestFile(const std::wstring &path)
{
	HANDLE file = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	const char content[] = "browser";
	DWORD written = 0;
	const BOOL result = WriteFile(file, content, sizeof(content) - 1U, &written, nullptr);
	CloseHandle(file);
	return result != FALSE && written == sizeof(content) - 1U;
}

bool TestPagedListing(const std::wstring &directory)
{
	bool created = true;
	for (unsigned int item = 1000; item < 1260; ++item)
	{
		if (!WriteTestFile(directory + L"\\" + std::to_wstring(item) + L".txt"))
		{
			created = false;
			break;
		}
	}
	std::wstring first;
	std::wstring second;
	const std::wstring cursor = L"1255.txt";
	unsigned int checked = 0;
	std::wstring cancelledListing;
	const HRESULT cancelled = remote::BuildRemoteDirectoryPage(directory, L"nested", L"", &cancelledListing,
		[&checked]() { return ++checked >= 5; });
	const bool paged = created && cancelled == HRESULT_FROM_WIN32(ERROR_CANCELLED) && cancelledListing.empty()
		&& SUCCEEDED(remote::BuildRemoteDirectoryPage(directory, L"nested", L"", &first))
		&& first.find(L"C\t" + cursor + L"\r\n") != std::wstring::npos
		&& first.find(L"1256.txt") == std::wstring::npos
		&& SUCCEEDED(remote::BuildRemoteDirectoryPage(directory, L"nested", cursor, &second))
		&& second.find(L"1256.txt") != std::wstring::npos
		&& second.find(L"1259.txt") != std::wstring::npos
		&& second.find(L"C\t") == std::wstring::npos;
	for (unsigned int item = 1000; item < 1260; ++item)
		DeleteFileW((directory + L"\\" + std::to_wstring(item) + L".txt").c_str());
	return paged;
}
}

int main()
{
	for (const auto &path : {std::wstring(L"nested\\.. \\outside.txt"), std::wstring(L"nested\\NUL.txt"),
		std::wstring(L"nested\\safe.txt."), std::wstring(L"nested\\x\0y", 10)})
	{
		if (remote::IsSafeRemoteRelativePath(path, false))
		{
			std::cerr << "Windows path alias bypass was accepted.\n";
			return 4;
		}
	}
	if (!remote::IsSafeRemoteRelativePath(L"nested\\", false))
		return 4;
	wchar_t current[MAX_PATH] = {};
	if (GetCurrentDirectoryW(MAX_PATH, current) == 0)
		return 1;
	const std::wstring rootInput = std::wstring(current) + L"\\remote_browser_test";
	const std::wstring nested = rootInput + L"\\nested";
	DeleteFileW((nested + L"\\sample.txt").c_str());
	RemoveDirectoryW(nested.c_str());
	RemoveDirectoryW(rootInput.c_str());
	if (!CreateDirectoryW(rootInput.c_str(), nullptr)
		|| !CreateDirectoryW(nested.c_str(), nullptr)
		|| !WriteTestFile(nested + L"\\sample.txt"))
		return 2;

	std::wstring root;
	std::wstring resolved;
	std::wstring listing;
	const bool valid = remote::CanonicalRemoteRoot(rootInput, &root)
		&& remote::HasSafePathComponents(nested + L"\\sample.txt", false)
		&& !remote::HasSafePathComponents(L"\\\\server\\share\\file.txt", true)
		&& !remote::HasSafePathComponents(L"\\\\?\\C:\\Windows\\win.ini", true)
		&& !remote::HasSafePathComponents(L"\\\\.\\PhysicalDrive0", true)
		&& remote::ResolveRemotePath(root, L"nested\\sample.txt", false, &resolved)
		&& resolved == nested + L"\\sample.txt"
		&& !remote::ResolveRemotePath(root, L"..\\outside.txt", false, &resolved)
		&& !remote::ResolveRemotePath(root, L"nested\\..\\sample.txt", false, &resolved)
		&& !remote::ResolveRemotePath(root, L"C:\\Windows", false, &resolved)
		&& SUCCEEDED(remote::BuildRemoteDirectoryListing(nested, L"nested", &listing))
		&& listing.find(L"F\t7\tsample.txt") != std::wstring::npos && TestPagedListing(nested);
	DeleteFileW((nested + L"\\sample.txt").c_str());
	RemoveDirectoryW(nested.c_str());
	RemoveDirectoryW(rootInput.c_str());
	if (!valid)
	{
		std::cerr << "Remote file browser confinement test failed.\n";
		return 3;
	}

	std::wstring driveResolved;
	std::wstring driveListing;
	const std::wstring allDrivesScope = remote::FileDirectoryScope(remote::REMOTE_ALL_DRIVES_ROOT);
	const bool drivePolicyOk =
		remote::IsSystemDrivePath(L"C:\\")
		&& remote::IsSystemDrivePath(L"c:\\Users\\Public")
		&& remote::IsSystemDrivePath(L"\\\\server\\share\\file.txt")
		&& !remote::IsSystemDrivePath(L"D:\\")
		&& !remote::IsSystemDrivePath(L"d:\\Work\\file.txt")
		&& !remote::IsSystemDrivePath(L"E:\\Share")
		&& remote::IsSystemDriveRelativePath(L"C")
		&& remote::IsSystemDriveRelativePath(L"c\\Users")
		&& !remote::IsSystemDriveRelativePath(L"D")
		&& !remote::IsSystemDriveRelativePath(L"D\\Work")
		&& !remote::IsSystemDriveRelativePath(L"")
		&& remote::IsFileDirectoryScope(allDrivesScope)
		&& remote::ResolveRemotePath(remote::REMOTE_ALL_DRIVES_ROOT, L"C", false, &driveResolved)
		&& driveResolved == L"C:\\"
		&& remote::ResolveRemotePath(remote::REMOTE_ALL_DRIVES_ROOT, L"d\\Sub\\File.txt", false, &driveResolved)
		&& driveResolved == L"D:\\Sub\\File.txt"
		&& !remote::ResolveRemotePath(remote::REMOTE_ALL_DRIVES_ROOT, L"", true, &driveResolved)
		&& !remote::ResolveRemotePath(remote::REMOTE_ALL_DRIVES_ROOT, L"D\\..\\C\\Windows", false, &driveResolved)
		&& !remote::ResolveRemotePath(remote::REMOTE_ALL_DRIVES_ROOT, L"CD\\Sub", false, &driveResolved)
		&& SUCCEEDED(remote::BuildRemoteDriveList(L"", &driveListing))
		&& driveListing.find(L"Approved remote folder: /\r\n") == 0
		&& driveListing.find(L"D\t") != std::wstring::npos;
	if (!drivePolicyOk)
	{
		std::cerr << "All-drives / C-drive protection test failed.\n";
		return 5;
	}
	std::cout << "Remote file browser tests passed.\n";
	return 0;
}
