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

bool TestFolderRoundTrip(const std::wstring &source, const std::wstring &archive, const std::wstring &destination)
{
	const auto sourceTree = std::filesystem::path(source);
	const auto targetTree = std::filesystem::path(destination);
	const std::wstring second = archive + L".again";
	std::error_code error;
	std::filesystem::create_directory(sourceTree / L"empty", error);
	if (error)
		return false;
	std::atomic<bool> cancelRequested(false);
	const bool verified = SUCCEEDED(remote::CreateFolderArchive(source, archive, &cancelRequested))
		&& SUCCEEDED(remote::CreateFolderArchive(source, second, &cancelRequested))
		&& std::filesystem::file_size(archive, error) == std::filesystem::file_size(second, error)
		&& !error && SUCCEEDED(remote::RestoreFolderArchive(archive, destination, &cancelRequested))
		&& std::filesystem::is_directory(targetTree / L"empty", error) && !error
		&& FAILED(remote::RestoreFolderArchive(archive, destination, &cancelRequested));
	std::ifstream file(targetTree / L"nested" / L"second.txt", std::ios::binary);
	const std::string contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
	file.close();
	DeleteFileW((targetTree / L"nested" / L"second.txt").c_str());
	DeleteFileW((targetTree / L"first.txt").c_str());
	RemoveDirectoryW((targetTree / L"nested").c_str());
	RemoveDirectoryW((targetTree / L"empty").c_str());
	RemoveDirectoryW(targetTree.c_str());
	RemoveDirectoryW((sourceTree / L"empty").c_str());
	DeleteFileW(second.c_str());
	return verified && contents == "second-value";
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
	const std::wstring plannedArchive = archive + L".planned";
	const std::wstring extra = root + L"\\added-after-approval.txt";
	remote::RDSBackupPlan plan;
	const bool stableScope = SUCCEEDED(remote::PrepareBackupArchive(root, plannedArchive, nullptr, &plan))
		&& plan.summary.fileCount == 2
		&& WriteTestFile(extra, "added after approval")
		&& SUCCEEDED(remote::CreateBackupArchive(plan, nullptr))
		&& SUCCEEDED(remote::InspectBackupArchive(plannedArchive, &inspected))
		&& inspected.fileCount == 2 && inspected.contentBytes == 17;
	DeleteFileW(extra.c_str());
	DeleteFileW(plannedArchive.c_str());
	const bool changedFileRejected = SUCCEEDED(remote::PrepareBackupArchive(root, plannedArchive, nullptr, &plan))
		&& WriteTestFile(root + L"\\first.txt", "changed after approval")
		&& remote::CreateBackupArchive(plan, nullptr) == HRESULT_FROM_WIN32(ERROR_FILE_INVALID)
		&& GetFileAttributesW(plannedArchive.c_str()) == INVALID_FILE_ATTRIBUTES
		&& WriteTestFile(root + L"\\first.txt", "first");
	DeleteFileW(plannedArchive.c_str());
	cancelRequested.store(true);
	rejected = rejected && remote::CreateBackupArchive(root, archive + L".cancelled", &cancelRequested, &created)
		== HRESULT_FROM_WIN32(ERROR_CANCELLED)
		&& GetFileAttributesW((archive + L".cancelled.part").c_str()) == INVALID_FILE_ATTRIBUTES;
	const bool restoredFolder = TestFolderRoundTrip(root, archive, root + L"-restored");
	Cleanup(root, nested, archive);
	if (!valid || !rejected || !excludesOutput || !stableScope || !changedFileRejected || !restoredFolder)
	{
		std::cerr << "Backup archive round-trip failed.\n";
		return 4;
	}
	std::cout << "Backup archive tests passed.\n";
	return 0;
}
