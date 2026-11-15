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
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "remote/file_transfer.h"
#include "remote/remote_file_browser.h"

namespace
{
constexpr std::array<std::uint8_t, 8> BACKUP_MAGIC = {'R', 'D', 'S', 'B', 'A', 'K', '1', 0};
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

struct RDSBackupEntry
{
	std::wstring fullPath;
	std::wstring relativePath;
	std::uint64_t size;
	remote::RDSSha256Digest sha256;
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

bool IsSafeRelativePath(const std::vector<std::uint8_t> &encoded)
{
	if (encoded.empty() || encoded.size() > MAXIMUM_RELATIVE_PATH_BYTES)
		return false;
	if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
		reinterpret_cast<const char *>(encoded.data()), static_cast<int>(encoded.size()), nullptr, 0) <= 0)
	{
		return false;
	}
	std::string path(encoded.begin(), encoded.end());
	if (path.front() == '/' || path.front() == '\\' || path.back() == '/' || path.back() == '\\'
		|| path.find_first_of(":*?\"<>|") != std::string::npos
		|| std::any_of(path.begin(), path.end(), [](unsigned char value) { return value < 32; }))
		return false;
	std::replace(path.begin(), path.end(), '\\', '/');
	std::size_t start = 0;
	while (start < path.size())
	{
		const std::size_t end = path.find('/', start);
		const std::string part = path.substr(start, end - start);
		if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ')
			return false;
		if (end == std::string::npos)
			break;
		start = end + 1U;
	}
	return true;
}

HRESULT CollectEntries(
	const std::wstring &root,
	const std::wstring &relative,
	const std::atomic<bool> *cancelRequested,
	std::vector<RDSBackupEntry> *entries,
	std::uint64_t *totalBytes)
{
	if (std::count(relative.begin(), relative.end(), L'\\') >= 64)
		return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
	if (cancelRequested != nullptr && cancelRequested->load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	const std::wstring directory = relative.empty() ? root : root + L"\\" + relative;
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
		if (name == L"." || name == L"..")
			continue;
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
			continue;
		const std::wstring childRelative = relative.empty() ? name : relative + L"\\" + name;
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			const HRESULT result = CollectEntries(root, childRelative, cancelRequested, entries, totalBytes);
			if (FAILED(result))
				return result;
			continue;
		}
		if (entries->size() >= MAXIMUM_BACKUP_FILES)
			return HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES);
		RDSBackupEntry entry;
		entry.fullPath = root + L"\\" + childRelative;
		entry.relativePath = childRelative;
		entry.size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U)
			| data.nFileSizeLow;
		if ((std::numeric_limits<std::uint64_t>::max)() - *totalBytes < entry.size)
			return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
		*totalBytes += entry.size;
		entries->push_back(entry);
	} while (FindNextFileW(search.get(), &data));
	const DWORD error = GetLastError();
	return error == ERROR_NO_MORE_FILES ? S_OK : HRESULT_FROM_WIN32(error);
}

HRESULT CopyFileToArchive(
	const RDSBackupEntry &entry,
	HANDLE archive,
	const std::atomic<bool> *cancelRequested)
{
	RDSScopedHandle source(CreateFileW(
		entry.fullPath.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
		nullptr));
	if (source.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	remote::RDSSha256Digest copiedDigest{};
	const HRESULT result = remote::CopyAndHashFileRange(source.get(), archive, entry.size, cancelRequested, &copiedDigest);
	return FAILED(result) ? result : (copiedDigest == entry.sha256 ? S_OK : HRESULT_FROM_WIN32(ERROR_FILE_INVALID));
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
	const HRESULT result = CollectEntries(sourceDirectory, L"", cancelRequested, &entries, &totalBytes);
	if (FAILED(result))
		return result;
	summary->fileCount = static_cast<std::uint32_t>(entries.size());
	summary->contentBytes = totalBytes;
	return S_OK;
}

HRESULT CreateBackupArchive(
	const std::wstring &sourceDirectory,
	const std::wstring &archivePath,
	const std::atomic<bool> *cancelRequested,
	RDSBackupSummary *summary)
{
	if (sourceDirectory.empty() || archivePath.empty() || summary == nullptr)
		return E_INVALIDARG;
	const DWORD attributes = GetFileAttributesW(sourceDirectory.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
		|| (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
	{
		return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
	}
	std::vector<RDSBackupEntry> entries;
	std::uint64_t totalBytes = 0;
	HRESULT result = CollectEntries(sourceDirectory, L"", cancelRequested, &entries, &totalBytes);
	if (FAILED(result))
		return result;
	std::wstring canonicalArchive;
	if (!CanonicalRemoteRoot(archivePath, &canonicalArchive))
		return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
	entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const RDSBackupEntry &entry) {
		std::wstring canonicalEntry;
		if (!CanonicalRemoteRoot(entry.fullPath, &canonicalEntry)
			|| _wcsicmp(canonicalArchive.c_str(), canonicalEntry.c_str()) != 0)
		{
			return false;
		}
		totalBytes -= entry.size;
		return true;
	}), entries.end());
	GUID stagingId = {};
	wchar_t suffix[40] = {};
	if (FAILED(CoCreateGuid(&stagingId)) || StringFromGUID2(stagingId, suffix, 40) == 0)
		return E_FAIL;
	const std::wstring stagingPath = archivePath + L".tmp-" + suffix;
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
	std::copy(BACKUP_MAGIC.begin(), BACKUP_MAGIC.end(), header.begin());
	WriteUint32(static_cast<std::uint32_t>(entries.size()), header.data() + 8);
	WriteUint64(totalBytes, header.data() + 12);
	result = WriteAll(archive.get(), header.data(), header.size());
	for (RDSBackupEntry &entry : entries)
	{
		if (FAILED(result))
			break;
		std::uint64_t measuredSize = 0;
		result = ComputeFileSha256(entry.fullPath, cancelRequested, &entry.sha256, &measuredSize);
		if (FAILED(result) || measuredSize != entry.size)
		{
			result = FAILED(result) ? result : HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
			break;
		}
		std::vector<std::uint8_t> name;
		if (!WideToUtf8(entry.relativePath, &name) || !IsSafeRelativePath(name))
		{
			result = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
			break;
		}
		std::array<std::uint8_t, ENTRY_HEADER_SIZE> entryHeader = {};
		WriteUint16(static_cast<std::uint16_t>(name.size()), entryHeader.data());
		WriteUint64(entry.size, entryHeader.data() + 2);
		std::copy(entry.sha256.begin(), entry.sha256.end(), entryHeader.begin() + 10);
		result = WriteAll(archive.get(), entryHeader.data(), entryHeader.size());
		if (SUCCEEDED(result))
			result = WriteAll(archive.get(), name.data(), name.size());
		if (SUCCEEDED(result))
			result = CopyFileToArchive(entry, archive.get(), cancelRequested);
	}
	if (SUCCEEDED(result) && !FlushFileBuffers(archive.get()))
		result = HRESULT_FROM_WIN32(GetLastError());
	if (FAILED(result))
	{
		archive.reset();
		DeleteFileW(stagingPath.c_str());
		return result;
	}
	archive.reset();
	if (!MoveFileExW(
		stagingPath.c_str(),
		archivePath.c_str(),
		MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		const DWORD error = GetLastError();
		DeleteFileW(stagingPath.c_str());
		return HRESULT_FROM_WIN32(error);
	}
	summary->fileCount = static_cast<std::uint32_t>(entries.size());
	summary->contentBytes = totalBytes;
	return S_OK;
}

HRESULT InspectBackupArchive(
	const std::wstring &archivePath,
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
		FILE_ATTRIBUTE_NORMAL,
		nullptr));
	if (archive.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	std::array<std::uint8_t, ARCHIVE_HEADER_SIZE> header = {};
	HRESULT result = ReadAll(archive.get(), header.data(), header.size());
	if (FAILED(result) || !std::equal(BACKUP_MAGIC.begin(), BACKUP_MAGIC.end(), header.begin()))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const std::uint32_t fileCount = ReadUint32(header.data() + 8);
	const std::uint64_t contentBytes = ReadUint64(header.data() + 12);
	if (fileCount > MAXIMUM_BACKUP_FILES)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	std::uint64_t measuredBytes = 0;
	std::set<std::vector<std::uint8_t>> names;
	for (std::uint32_t index = 0; index < fileCount; ++index)
	{
		std::array<std::uint8_t, ENTRY_HEADER_SIZE> entryHeader = {};
		result = ReadAll(archive.get(), entryHeader.data(), entryHeader.size());
		if (FAILED(result))
			return result;
		const std::size_t nameSize = ReadUint16(entryHeader.data());
		const std::uint64_t fileSize = ReadUint64(entryHeader.data() + 2);
		std::vector<std::uint8_t> name(nameSize);
		if (nameSize == 0 || nameSize > MAXIMUM_RELATIVE_PATH_BYTES
			|| FAILED(ReadAll(archive.get(), name.data(), name.size()))
			|| !IsSafeRelativePath(name) || !names.insert(name).second)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		remote::RDSSha256Digest measuredDigest{};
		result = CopyAndHashFileRange(archive.get(), INVALID_HANDLE_VALUE, fileSize, nullptr, &measuredDigest);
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
	if (!ReadFile(archive.get(), &trailing, 1, &trailingRead, nullptr)
		|| trailingRead != 0 || measuredBytes != contentBytes)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	summary->fileCount = fileCount;
	summary->contentBytes = contentBytes;
	return S_OK;
}
}
