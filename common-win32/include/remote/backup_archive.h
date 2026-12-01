/*
 * File: backup_archive.h
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Define a user-selected streaming backup archive for verified upload.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_BACKUP_ARCHIVE_H_
#define REMOTE_BACKUP_ARCHIVE_H_

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace remote
{
struct RDSBackupSummary
{
	RDSBackupSummary();

	std::uint32_t fileCount;
	std::uint64_t contentBytes;
};

struct RDSBackupEntry
{
	std::wstring relativePath;
	std::uint64_t size = 0;
	FILETIME lastWriteTime{};
	bool directory = false;
};

struct RDSBackupPlan
{
	std::wstring sourceDirectory;
	std::wstring archivePath;
	std::vector<RDSBackupEntry> entries;
	RDSBackupSummary summary;
	bool replaceArchive = false;
};

HRESULT InspectBackupScope(
	const std::wstring &sourceDirectory,
	RDSBackupSummary *summary);
HRESULT InspectBackupScope(
	const std::wstring &sourceDirectory,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary);
HRESULT CreateBackupArchive(
	const std::wstring &sourceDirectory,
	const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary);
HRESULT PrepareBackupArchive(
	const std::wstring &sourceDirectory,
	const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested,
	RDSBackupPlan *plan);
HRESULT CreateBackupArchive(const RDSBackupPlan &plan, const std::atomic<bool> *cancelRequested);
HRESULT InspectBackupArchive(
	const std::wstring &archivePath,
	RDSBackupSummary *summary);
HRESULT CreateFolderArchive(const std::wstring &sourceDirectory, const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested);
HRESULT RestoreFolderArchive(const std::wstring &archivePath, const std::wstring &destination,
	const std::atomic<bool> *cancelRequested);
HRESULT RestoreFolderArchive(HANDLE archiveHandle, const std::wstring &destination,
	const std::atomic<bool> *cancelRequested);
}

#endif // REMOTE_BACKUP_ARCHIVE_H_
