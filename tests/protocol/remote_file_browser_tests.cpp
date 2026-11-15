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
		&& remote::ResolveRemotePath(root, L"nested\\sample.txt", false, &resolved)
		&& resolved == nested + L"\\sample.txt"
		&& !remote::ResolveRemotePath(root, L"..\\outside.txt", false, &resolved)
		&& !remote::ResolveRemotePath(root, L"nested\\..\\sample.txt", false, &resolved)
		&& !remote::ResolveRemotePath(root, L"C:\\Windows", false, &resolved)
		&& SUCCEEDED(remote::BuildRemoteDirectoryListing(nested, L"nested", &listing))
		&& listing.find(L"F\t7\tsample.txt") != std::wstring::npos;
	DeleteFileW((nested + L"\\sample.txt").c_str());
	RemoveDirectoryW(nested.c_str());
	RemoveDirectoryW(rootInput.c_str());
	if (!valid)
	{
		std::cerr << "Remote file browser confinement test failed.\n";
		return 3;
	}
	std::cout << "Remote file browser tests passed.\n";
	return 0;
}
