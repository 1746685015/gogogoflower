/*
 * File: backup_archive.cpp
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Build and inspect bounded backup archives without following reparse points.
 * SPDX-License-Identifier: MIT
 */

#include "remote/backup_archive.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "remote/file_transfer.h"
#include "remote/remote_file_browser.h"

namespace
{
constexpr std::array<std::uint8_t, 8> BACKUP_MAGIC = {'R', 'D', 'S', 'B', 'A', 'K', '1', 0};
constexpr std::array<std::uint8_t, 8> FOLDER_MAGIC = {'R', 'D', 'S', 'B', 'A', 'K', '2', 0};
constexpr std::uint16_t DIRECTORY_ENTRY = 0x8000U;
constexpr std::uint32_t MAXIMUM_BACKUP_FILES = 100000;
constexpr std::size_t MAXIMUM_RELATIVE_PATH_BYTES = 4096;
constexpr std::size_t ARCHIVE_HEADER_SIZE = 8 + 4 + 8;
constexpr std::size_t ENTRY_HEADER_SIZE = 2 + 8 + remote::TASK_SHA256_SIZE;

class RDSScopedHandle
{
public:
	explicit RDSScopedHandle(HANDLE handle = INVALID_HANDLE_VALUE)
		: m_handle(handle)
	{
	}

	~RDSScopedHandle()
	{
		if (m_handle != INVALID_HANDLE_VALUE)
			CloseHandle(m_handle);
	}

	HANDLE get() const
	{
		return m_handle;
	}

	void reset(HANDLE handle = INVALID_HANDLE_VALUE)
	{
		if (m_handle != INVALID_HANDLE_VALUE)
			CloseHandle(m_handle);
		m_handle = handle;
	}

private:
	RDSScopedHandle(const RDSScopedHandle &) = delete;
	RDSScopedHandle &operator=(const RDSScopedHandle &) = delete;
	HANDLE m_handle;
};

class RDSScopedFindHandle
{
public:
	explicit RDSScopedFindHandle(HANDLE handle)
		: m_handle(handle)
	{
	}

	~RDSScopedFindHandle()
	{
		if (m_handle != INVALID_HANDLE_VALUE)
			FindClose(m_handle);
	}

	HANDLE get() const
	{
		return m_handle;
	}

private:
	RDSScopedFindHandle(const RDSScopedFindHandle &) = delete;
	RDSScopedFindHandle &operator=(const RDSScopedFindHandle &) = delete;
	HANDLE m_handle;
};

void WriteUint16(std::uint16_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint32(std::uint32_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

void WriteUint64(std::uint64_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

std::uint16_t ReadUint16(const std::uint8_t *source)
{
	return static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(source[0]) << 8U)
		| static_cast<std::uint16_t>(source[1]));
}

std::uint32_t ReadUint32(const std::uint8_t *source)
{
	std::uint32_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint32_t>(source[index]);
	return value;
}

std::uint64_t ReadUint64(const std::uint8_t *source)
{
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint64_t>(source[index]);
	return value;
}

HRESULT WriteAll(HANDLE file, const void *data, std::size_t size)
{
	const std::uint8_t *bytes = static_cast<const std::uint8_t *>(data);
	std::size_t offset = 0;
	while (offset < size)
	{
		const DWORD requested = static_cast<DWORD>((std::min<std::size_t>)(
			size - offset,
			64U * 1024U));
		DWORD written = 0;
		if (!WriteFile(file, bytes + offset, requested, &written, nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
		if (written == 0)
			return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
		offset += written;
	}
	return S_OK;
}

HRESULT ReadAll(HANDLE file, void *data, std::size_t size)
{
	std::uint8_t *bytes = static_cast<std::uint8_t *>(data);
	std::size_t offset = 0;
	while (offset < size)
	{
		const DWORD requested = static_cast<DWORD>((std::min<std::size_t>)(
			size - offset,
			64U * 1024U));
		DWORD read = 0;
		if (!ReadFile(file, bytes + offset, requested, &read, nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
		if (read == 0)
			return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
		offset += read;
	}
	return S_OK;
}

bool WideToUtf8(const std::wstring &value, std::vector<std::uint8_t> *encoded)
{
	if (encoded == nullptr || value.empty()
		|| value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return false;
	const int required = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (required <= 0)
		return false;
	encoded->resize(static_cast<std::size_t>(required));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		reinterpret_cast<char *>(encoded->data()),
		required,
		nullptr,
		nullptr) == required;
}

bool DecodeRelativePath(const std::vector<std::uint8_t> &encoded, std::wstring *path)
{
	if (encoded.empty() || encoded.size() > MAXIMUM_RELATIVE_PATH_BYTES || encoded.back() == '/' || encoded.back() == '\\')
		return false;
	const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		reinterpret_cast<const char *>(encoded.data()), static_cast<int>(encoded.size()), nullptr, 0);
	if (length <= 0)
		return false;
	path->resize(static_cast<std::size_t>(length));
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		reinterpret_cast<const char *>(encoded.data()), static_cast<int>(encoded.size()), path->data(), length) == length
		&& remote::IsSafeRemoteRelativePath(*path, false);
}

HRESULT CollectEntries(
	const std::wstring &root,
	const std::wstring &relative,
	bool includeDirectories,
	const std::atomic<bool> *cancelRequested,
	std::vector<remote::RDSBackupEntry> *entries,
	std::uint64_t *totalBytes)
{
	if (std::count(relative.begin(), relative.end(), L'\\') >= 64)
		return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
	if (cancelRequested != nullptr && cancelRequested->load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	const std::wstring directory = relative.empty() ? root : root + L"\\" + relative;
	if (!remote::HasSafePathComponents(directory, false))
		return E_ACCESSDENIED;
	WIN32_FIND_DATAW data = {};
	HANDLE searchValue = FindFirstFileW((directory + L"\\*").c_str(), &data);
	if (searchValue == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	RDSScopedFindHandle search(searchValue);
	do
	{
		if (cancelRequested != nullptr && cancelRequested->load())
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		const std::wstring name = data.cFileName;
		if (name == L"." || name == L".." || _wcsicmp(name.c_str(), L".rds-transfer") == 0
			|| _wcsnicmp(name.c_str(), L".rds-folder-", 12) == 0)
			continue;
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			continue;
		const std::wstring childRelative = relative.empty() ? name : relative + L"\\" + name;
		const bool directoryEntry = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (!directoryEntry || includeDirectories)
		{
			if (entries->size() >= MAXIMUM_BACKUP_FILES)
				return HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES);
			remote::RDSBackupEntry entry{};
			entry.relativePath = childRelative;
			entry.directory = directoryEntry;
			entry.lastWriteTime = data.ftLastWriteTime;
			if (!entry.directory)
				entry.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U) | data.nFileSizeLow;
			if ((std::numeric_limits<std::uint64_t>::max)() - *totalBytes < entry.size)
				return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
			*totalBytes += entry.size;
			entries->push_back(std::move(entry));
		}
		if (directoryEntry)
		{
			const HRESULT result = CollectEntries(root, childRelative, includeDirectories, cancelRequested, entries, totalBytes);
			if (FAILED(result))
				return result;
		}
	} while (FindNextFileW(search.get(), &data));
	const DWORD error = GetLastError();
	return error == ERROR_NO_MORE_FILES ? S_OK : HRESULT_FROM_WIN32(error);
}

HRESULT CopyFileToArchive(
	const std::wstring &path,
	const remote::RDSBackupEntry &entry,
	HANDLE archive,
	const std::atomic<bool> *cancelRequested,
	remote::RDSSha256Digest *digest)
{
	if (!remote::HasSafePathComponents(path, false))
		return E_ACCESSDENIED;
	RDSScopedHandle source(CreateFileW(
		path.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (source.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	BY_HANDLE_FILE_INFORMATION info{};
	if (!GetFileInformationByHandle(source.get(), &info))
		return HRESULT_FROM_WIN32(GetLastError());
	const auto size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow;
	if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0
		|| size != entry.size || CompareFileTime(&info.ftLastWriteTime, &entry.lastWriteTime) != 0)
		return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
	return remote::CopyAndHashFileRange(source.get(), archive, entry.size, cancelRequested, digest);
}
}

namespace remote
{
RDSBackupSummary::RDSBackupSummary()
	: fileCount(0)
	, contentBytes(0)
{
}

HRESULT InspectBackupScope(
	const std::wstring &sourceDirectory,
	RDSBackupSummary *summary)
{
	return InspectBackupScope(sourceDirectory, nullptr, summary);
}

HRESULT InspectBackupScope(
	const std::wstring &sourceDirectory,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary)
{
	if (sourceDirectory.empty() || summary == nullptr)
		return E_INVALIDARG;
	const DWORD attributes = GetFileAttributesW(sourceDirectory.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES
		|| (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
		|| (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
		return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
	std::vector<RDSBackupEntry> entries;
	std::uint64_t totalBytes = 0;
	const HRESULT result = CollectEntries(sourceDirectory, L"", false, cancelRequested, &entries, &totalBytes);
	if (FAILED(result))
		return result;
	summary->fileCount = static_cast<std::uint32_t>(entries.size());
	summary->contentBytes = totalBytes;
	return S_OK;
}

static HRESULT PrepareArchive(
	const std::wstring &sourceDirectory,
	const std::wstring &archivePath,
	bool includeDirectories,
	const std::atomic<bool> *cancelRequested,
	RDSBackupPlan *plan)
{
	if (plan == nullptr)
		return E_INVALIDARG;
	RDSBackupPlan prepared;
	if (!CanonicalRemoteRoot(sourceDirectory, &prepared.sourceDirectory)
		|| !CanonicalRemoteRoot(archivePath, &prepared.archivePath))
		return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
	const DWORD attributes = GetFileAttributesW(prepared.sourceDirectory.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
		|| (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
	{
		return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
	}
	const DWORD archiveAttributes = GetFileAttributesW(prepared.archivePath.c_str());
	if (archiveAttributes != INVALID_FILE_ATTRIBUTES
		&& (archiveAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
		return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
	prepared.replaceArchive = archiveAttributes != INVALID_FILE_ATTRIBUTES;
	auto &entries = prepared.entries;
	auto &totalBytes = prepared.summary.contentBytes;
	const HRESULT result = CollectEntries(prepared.sourceDirectory, L"", includeDirectories,
		cancelRequested, &entries, &totalBytes);
	if (FAILED(result))
		return result;
	const auto rootPrefix = prepared.sourceDirectory + (prepared.sourceDirectory.back() == L'\\' ? L"" : L"\\");
	// The archive is intentionally excluded if the chosen output lies in the selected source folder.
	entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const RDSBackupEntry &entry) {
		if (_wcsicmp(prepared.archivePath.c_str(), (rootPrefix + entry.relativePath).c_str()) != 0)
			return false;
		totalBytes -= entry.size;
		return true;
	}), entries.end());
	if (includeDirectories)
	{
		std::sort(entries.begin(), entries.end(), [](const RDSBackupEntry &lhs, const RDSBackupEntry &rhs)
		{
			return lhs.relativePath < rhs.relativePath;
		});
	}
	prepared.summary.fileCount = static_cast<std::uint32_t>(entries.size());
	*plan = std::move(prepared);
	return S_OK;
}

static HRESULT WriteArchive(
	const RDSBackupPlan &plan,
	bool includeDirectories,
	const std::atomic<bool> *cancelRequested)
{
	if (plan.sourceDirectory.empty() || plan.archivePath.empty()
		|| plan.summary.fileCount != plan.entries.size())
		return E_INVALIDARG;
	if (cancelRequested != nullptr && cancelRequested->load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	GUID stagingId = {};
	wchar_t suffix[40] = {};
	if (FAILED(CoCreateGuid(&stagingId)) || StringFromGUID2(stagingId, suffix, 40) == 0)
		return E_FAIL;
	const std::wstring stagingPath = plan.archivePath + L".tmp-" + suffix;
	RDSScopedHandle archive(CreateFileW(
		stagingPath.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_NEW,
		FILE_ATTRIBUTE_NORMAL,
		nullptr));
	if (archive.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	std::array<std::uint8_t, ARCHIVE_HEADER_SIZE> header = {};
	const auto &magic = includeDirectories ? FOLDER_MAGIC : BACKUP_MAGIC;
	std::copy(magic.begin(), magic.end(), header.begin());
	WriteUint32(plan.summary.fileCount, header.data() + 8);
	WriteUint64(plan.summary.contentBytes, header.data() + 12);
	const auto rootPrefix = plan.sourceDirectory + (plan.sourceDirectory.back() == L'\\' ? L"" : L"\\");
	HRESULT result = WriteAll(archive.get(), header.data(), header.size());
	for (const auto &entry : plan.entries)
	{
		if (FAILED(result))
			break;
		if (cancelRequested != nullptr && cancelRequested->load())
		{
			result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
			break;
		}
		std::vector<std::uint8_t> name;
		if (!IsSafeRemoteRelativePath(entry.relativePath, false)
			|| !WideToUtf8(entry.relativePath, &name) || name.size() > MAXIMUM_RELATIVE_PATH_BYTES)
		{
			result = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
			break;
		}
		LARGE_INTEGER offset{};
		const LARGE_INTEGER zero{};
		if (!SetFilePointerEx(archive.get(), zero, &offset, FILE_CURRENT))
		{
			result = HRESULT_FROM_WIN32(GetLastError());
			break;
		}
		std::array<std::uint8_t, ENTRY_HEADER_SIZE> entryHeader = {};
		WriteUint16(static_cast<std::uint16_t>(name.size()) | (entry.directory ? DIRECTORY_ENTRY : 0U), entryHeader.data());
		WriteUint64(entry.size, entryHeader.data() + 2);
		result = WriteAll(archive.get(), entryHeader.data(), entryHeader.size());
		if (SUCCEEDED(result))
			result = WriteAll(archive.get(), name.data(), name.size());
		if (SUCCEEDED(result) && !entry.directory)
		{
			RDSSha256Digest digest{};
			result = CopyFileToArchive(rootPrefix + entry.relativePath, entry, archive.get(), cancelRequested, &digest);
			if (SUCCEEDED(result))
			{
				// Fill the header digest after streaming, keeping the archive format unchanged.
				offset.QuadPart += 10;
				if (!SetFilePointerEx(archive.get(), offset, nullptr, FILE_BEGIN))
					result = HRESULT_FROM_WIN32(GetLastError());
				else
					result = WriteAll(archive.get(), digest.data(), digest.size());
				if (SUCCEEDED(result) && !SetFilePointerEx(archive.get(), zero, nullptr, FILE_END))
					result = HRESULT_FROM_WIN32(GetLastError());
			}
		}
	}
	if (SUCCEEDED(result) && !FlushFileBuffers(archive.get()))
		result = HRESULT_FROM_WIN32(GetLastError());
	if (SUCCEEDED(result) && cancelRequested != nullptr && cancelRequested->load())
		result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
	if (FAILED(result))
	{
		archive.reset();
		DeleteFileW(stagingPath.c_str());
		return result;
	}
	archive.reset();
	if (!MoveFileExW(
		stagingPath.c_str(),
		plan.archivePath.c_str(),
		MOVEFILE_WRITE_THROUGH | (plan.replaceArchive ? MOVEFILE_REPLACE_EXISTING : 0U)))
	{
		const DWORD error = GetLastError();
		DeleteFileW(stagingPath.c_str());
		return HRESULT_FROM_WIN32(error);
	}
	return S_OK;
}

HRESULT PrepareBackupArchive(const std::wstring &sourceDirectory, const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested, RDSBackupPlan *plan)
{
	return PrepareArchive(sourceDirectory, archivePath, false, cancelRequested, plan);
}

HRESULT CreateBackupArchive(const RDSBackupPlan &plan, const std::atomic<bool> *cancelRequested)
{
	return WriteArchive(plan, false, cancelRequested);
}

HRESULT CreateBackupArchive(const std::wstring &sourceDirectory, const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested, RDSBackupSummary *summary)
{
	if (summary == nullptr)
		return E_INVALIDARG;
	RDSBackupPlan plan;
	HRESULT result = PrepareBackupArchive(sourceDirectory, archivePath, cancelRequested, &plan);
	if (SUCCEEDED(result))
		result = CreateBackupArchive(plan, cancelRequested);
	if (SUCCEEDED(result))
		*summary = plan.summary;
	return result;
}

HRESULT CreateFolderArchive(const std::wstring &sourceDirectory, const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested)
{
	RDSBackupPlan plan;
	const HRESULT prepared = PrepareArchive(sourceDirectory, archivePath, true, cancelRequested, &plan);
	return SUCCEEDED(prepared) ? WriteArchive(plan, true, cancelRequested) : prepared;
}

static HRESULT ReadArchiveFromHandle(
	HANDLE archive,
	const std::wstring &stagingRoot,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary)
{
	if (archive == INVALID_HANDLE_VALUE || archive == nullptr || summary == nullptr)
		return E_INVALIDARG;
	LARGE_INTEGER origin = {};
	if (!SetFilePointerEx(archive, origin, nullptr, FILE_BEGIN))
		return HRESULT_FROM_WIN32(GetLastError());
	std::array<std::uint8_t, ARCHIVE_HEADER_SIZE> header = {};
	HRESULT result = ReadAll(archive, header.data(), header.size());
	const auto &magic = stagingRoot.empty() ? BACKUP_MAGIC : FOLDER_MAGIC;
	if (FAILED(result) || !std::equal(magic.begin(), magic.end(), header.begin()))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const std::uint32_t fileCount = ReadUint32(header.data() + 8);
	const std::uint64_t contentBytes = ReadUint64(header.data() + 12);
	if (fileCount > MAXIMUM_BACKUP_FILES)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	std::uint64_t measuredBytes = 0;
	std::set<std::vector<std::uint8_t>> names;
	for (std::uint32_t index = 0; index < fileCount; ++index)
	{
		if (cancelRequested != nullptr && cancelRequested->load())
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		std::array<std::uint8_t, ENTRY_HEADER_SIZE> entryHeader = {};
		result = ReadAll(archive, entryHeader.data(), entryHeader.size());
		if (FAILED(result))
			return result;
		const std::uint16_t entryFlags = ReadUint16(entryHeader.data());
		const bool directory = (entryFlags & DIRECTORY_ENTRY) != 0;
		const std::size_t nameSize = entryFlags & ~DIRECTORY_ENTRY;
		const std::uint64_t fileSize = ReadUint64(entryHeader.data() + 2);
		if (nameSize == 0 || nameSize > MAXIMUM_RELATIVE_PATH_BYTES || (directory && (fileSize || stagingRoot.empty())))
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		std::vector<std::uint8_t> name(nameSize);
		std::wstring relativePath;
		if (FAILED(ReadAll(archive, name.data(), name.size()))
			|| !DecodeRelativePath(name, &relativePath) || !names.insert(name).second)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		RDSScopedHandle output;
		if (!stagingRoot.empty())
		{
			std::wstring outputPath;
			if (!ResolveRemotePath(stagingRoot, relativePath, false, &outputPath))
				return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
			// Parent directories are explicit archive entries and precede their contents.
			if (directory)
			{
				if (!CreateDirectoryW(outputPath.c_str(), nullptr))
					return HRESULT_FROM_WIN32(GetLastError());
				continue;
			}
			output.reset(CreateFileW(outputPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
			if (output.get() == INVALID_HANDLE_VALUE)
				return HRESULT_FROM_WIN32(GetLastError());
		}
		remote::RDSSha256Digest measuredDigest{};
		result = CopyAndHashFileRange(archive, output.get(), fileSize, cancelRequested, &measuredDigest);
		if (FAILED(result))
			return result;
		if (!std::equal(measuredDigest.begin(), measuredDigest.end(), entryHeader.begin() + 10))
			return HRESULT_FROM_WIN32(ERROR_CRC);
		if ((std::numeric_limits<std::uint64_t>::max)() - measuredBytes < fileSize)
			return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
		measuredBytes += fileSize;
	}
	std::uint8_t trailing = 0;
	DWORD trailingRead = 0;
	if (!ReadFile(archive, &trailing, 1, &trailingRead, nullptr)
		|| trailingRead != 0 || measuredBytes != contentBytes)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	summary->fileCount = fileCount;
	summary->contentBytes = contentBytes;
	return S_OK;
}

static HRESULT ReadArchive(
	const std::wstring &archivePath,
	const std::wstring &stagingRoot,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary)
{
	if (archivePath.empty() || summary == nullptr)
		return E_INVALIDARG;
	RDSScopedHandle archive(CreateFileW(
		archivePath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (archive.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	return ReadArchiveFromHandle(archive.get(), stagingRoot, cancelRequested, summary);
}

HRESULT InspectBackupArchive(const std::wstring &archivePath, RDSBackupSummary *summary)
{
	return ReadArchive(archivePath, L"", nullptr, summary);
}

static HRESULT CommitRestoredFolder(const std::filesystem::path &staging, const std::wstring &destination,
	const std::atomic<bool> *cancelRequested)
{
	DWORD error = ERROR_GEN_FAILURE;
	for (DWORD attempt = 0; attempt < 7; ++attempt)
	{
		if (cancelRequested != nullptr && cancelRequested->load())
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		if (MoveFileExW(staging.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
			return S_OK;
		error = GetLastError();
		if ((error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION)
			|| GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES)
		{
			break;
		}
		// Another local reader may hold a just-created child across the atomic directory rename.
		Sleep(40U * (attempt + 1U));
	}
	return HRESULT_FROM_WIN32(error);
}

HRESULT RestoreFolderArchive(HANDLE archiveHandle, const std::wstring &destination,
	const std::atomic<bool> *cancelRequested)
{
	if (archiveHandle == INVALID_HANDLE_VALUE || archiveHandle == nullptr || destination.empty())
		return E_INVALIDARG;
	GUID identifier{};
	wchar_t suffix[40]{};
	if (FAILED(CoCreateGuid(&identifier)) || StringFromGUID2(identifier, suffix, 40) == 0)
		return E_FAIL;
	const auto parent = std::filesystem::path(destination).parent_path();
	const auto staging = parent / (std::wstring(L".rds-folder-") + suffix);
	if (!CreateDirectoryW(staging.c_str(), nullptr))
		return HRESULT_FROM_WIN32(GetLastError());
	RDSBackupSummary summary;
	HRESULT result = ReadArchiveFromHandle(archiveHandle, staging.wstring(), cancelRequested, &summary);
	if (SUCCEEDED(result))
		result = CommitRestoredFolder(staging, destination, cancelRequested);
	if (FAILED(result))
	{
		std::error_code error;
		std::filesystem::remove_all(staging, error);
	}
	return result;
}

HRESULT RestoreFolderArchive(const std::wstring &archivePath, const std::wstring &destination,
	const std::atomic<bool> *cancelRequested)
{
	if (archivePath.empty() || destination.empty())
		return E_INVALIDARG;
	RDSScopedHandle archive(CreateFileW(
		archivePath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (archive.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	return RestoreFolderArchive(archive.get(), destination, cancelRequested);
}
}
