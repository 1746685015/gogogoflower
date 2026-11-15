/*
 * File: backup_archive_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Verify selected-scope backup packaging and structural validation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "remote/backup_archive.h"

namespace
{
bool WriteTestFile(const std::wstring &path, const std::string &content)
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
	DWORD written = 0;
	const BOOL result = WriteFile(
		file,
		content.data(),
		static_cast<DWORD>(content.size()),
		&written,
		nullptr);
	CloseHandle(file);
	return result != FALSE && written == content.size();
}

void Cleanup(
	const std::wstring &root,
	const std::wstring &nested,
	const std::wstring &archive)
{
	DeleteFileW((nested + L"\\second.txt").c_str());
	DeleteFileW((root + L"\\first.txt").c_str());
	RemoveDirectoryW(nested.c_str());
	RemoveDirectoryW(root.c_str());
	DeleteFileW(archive.c_str());
	DeleteFileW((archive + L".part").c_str());
}
}

int main()
{
	wchar_t current[MAX_PATH] = {};
	if (GetCurrentDirectoryW(MAX_PATH, current) == 0)
		return 1;
	const std::wstring suffix = std::to_wstring(GetCurrentProcessId());
	const std::wstring root = std::wstring(current) + L"\\backup_archive_test_scope_" + suffix;
	const std::wstring nested = root + L"\\nested";
	const std::wstring archive = std::wstring(current) + L"\\backup_archive_test_" + suffix + L".rdsbackup";
	Cleanup(root, nested, archive);
	if (!CreateDirectoryW(root.c_str(), nullptr)
		|| !CreateDirectoryW(nested.c_str(), nullptr)
		|| !WriteTestFile(root + L"\\first.txt", "first")
		|| !WriteTestFile(nested + L"\\second.txt", "second-value"))
	{
		Cleanup(root, nested, archive);
		return 2;
	}

	remote::RDSBackupSummary scope;
	if (FAILED(remote::InspectBackupScope(root, &scope))
		|| scope.fileCount != 2 || scope.contentBytes != 17)
	{
		Cleanup(root, nested, archive);
		return 3;
	}
	std::atomic<bool> cancelRequested(false);
	remote::RDSBackupSummary created;
	remote::RDSBackupSummary inspected;
	const bool valid = SUCCEEDED(remote::CreateBackupArchive(
		root,
		archive,
		&cancelRequested,
		&created))
		&& SUCCEEDED(remote::InspectBackupArchive(archive, &inspected))
		&& created.fileCount == scope.fileCount
		&& created.contentBytes == scope.contentBytes
		&& inspected.fileCount == scope.fileCount
		&& inspected.contentBytes == scope.contentBytes;
	std::ifstream archiveInput(std::filesystem::path(archive), std::ios::binary);
	std::string encoded((std::istreambuf_iterator<char>(archiveInput)), std::istreambuf_iterator<char>());
	archiveInput.close();
	const std::wstring damaged = archive + L".damaged";
	bool rejected = !encoded.empty();
	for (const std::size_t removed : {1U, 5U, 20U})
	{
		if (encoded.size() <= removed || !WriteTestFile(damaged, encoded.substr(0, encoded.size() - removed))
			|| SUCCEEDED(remote::InspectBackupArchive(damaged, &inspected)))
		{
			rejected = false;
		}
	}
	if (!encoded.empty())
	{
		encoded.back() ^= 1;
		rejected = rejected && WriteTestFile(damaged, encoded)
			&& remote::InspectBackupArchive(damaged, &inspected) == HRESULT_FROM_WIN32(ERROR_CRC);
	}
	DeleteFileW(damaged.c_str());
	const std::wstring internalArchive = root + L"\\inside.rdsbackup";
	bool excludesOutput = WriteTestFile(internalArchive, "previous backup")
		&& SUCCEEDED(remote::CreateBackupArchive(root, internalArchive, &cancelRequested, &created))
		&& created.fileCount == 2 && created.contentBytes == 17
		&& SUCCEEDED(remote::CreateBackupArchive(root, internalArchive, &cancelRequested, &created))
		&& created.fileCount == 2 && SUCCEEDED(remote::InspectBackupArchive(internalArchive, &inspected));
	DeleteFileW(internalArchive.c_str());
	cancelRequested.store(true);
	rejected = rejected && remote::CreateBackupArchive(root, archive + L".cancelled", &cancelRequested, &created)
		== HRESULT_FROM_WIN32(ERROR_CANCELLED)
		&& GetFileAttributesW((archive + L".cancelled.part").c_str()) == INVALID_FILE_ATTRIBUTES;
	Cleanup(root, nested, archive);
	if (!valid || !rejected || !excludesOutput)
	{
		std::cerr << "Backup archive round-trip failed.\n";
		return 4;
	}
	std::cout << "Backup archive tests passed.\n";
	return 0;
}
