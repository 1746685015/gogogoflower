/*
 * File: file_transfer.cpp
 * Created by: Codex
 * Created on: 2026-10-31
 * Purpose: Implement streaming file hashing, chunk reads, resume, and verified commit.
 * SPDX-License-Identifier: MIT
 */

#include "remote/file_transfer.h"

#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "remote/backup_archive.h"
#include "remote/crypto_hash.h"
#include "remote/remote_file_browser.h"

namespace
{
constexpr std::size_t HASH_BUFFER_SIZE = 1024U * 1024U;

class RDSScopedHandle
{
public:
	explicit RDSScopedHandle(HANDLE handle = INVALID_HANDLE_VALUE)
		: m_handle(handle)
	{
	}

	~RDSScopedHandle()
	{
		reset();
	}

	HANDLE get() const
	{
		return m_handle;
	}

	HANDLE release()
	{
		const HANDLE handle = m_handle;
		m_handle = INVALID_HANDLE_VALUE;
		return handle;
	}

	void reset(HANDLE handle = INVALID_HANDLE_VALUE)
	{
		if (m_handle != INVALID_HANDLE_VALUE && m_handle != nullptr)
			CloseHandle(m_handle);
		m_handle = handle;
	}

private:
	RDSScopedHandle(const RDSScopedHandle &) = delete;
	RDSScopedHandle &operator=(const RDSScopedHandle &) = delete;

	HANDLE m_handle;
};

class RDSAlgorithmHandle
{
public:
	RDSAlgorithmHandle()
		: m_handle(nullptr)
	{
	}

	~RDSAlgorithmHandle()
	{
		if (m_handle != nullptr)
			BCryptCloseAlgorithmProvider(m_handle, 0);
	}

	BCRYPT_ALG_HANDLE *address()
	{
		return &m_handle;
	}

	BCRYPT_ALG_HANDLE get() const
	{
		return m_handle;
	}

private:
	RDSAlgorithmHandle(const RDSAlgorithmHandle &) = delete;
	RDSAlgorithmHandle &operator=(const RDSAlgorithmHandle &) = delete;

	BCRYPT_ALG_HANDLE m_handle;
};

class RDSHashHandle
{
public:
	RDSHashHandle()
		: m_handle(nullptr)
	{
	}

	~RDSHashHandle()
	{
		if (m_handle != nullptr)
			BCryptDestroyHash(m_handle);
	}

	BCRYPT_HASH_HANDLE *address()
	{
		return &m_handle;
	}

	BCRYPT_HASH_HANDLE get() const
	{
		return m_handle;
	}

private:
	RDSHashHandle(const RDSHashHandle &) = delete;
	RDSHashHandle &operator=(const RDSHashHandle &) = delete;

	BCRYPT_HASH_HANDLE m_handle;
};

HRESULT SeekFile(HANDLE file, std::uint64_t offset)
{
	if (offset > static_cast<std::uint64_t>((std::numeric_limits<LONGLONG>::max)()))
		return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
	LARGE_INTEGER position = {};
	position.QuadPart = static_cast<LONGLONG>(offset);
	if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
		return HRESULT_FROM_WIN32(GetLastError());
	return S_OK;
}

std::wstring BaseName(const std::wstring &path)
{
	const std::size_t separator = path.find_last_of(L"\\/");
	return separator == std::wstring::npos ? path : path.substr(separator + 1U);
}

bool FileExists(const std::wstring &path)
{
	const DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES
		&& (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool RenameOpenHandleOnce(HANDLE handle, const std::wstring &destination, bool allowOverwrite)
{
	struct RDSFileRenameInfoEx
	{
		DWORD flags;
		HANDLE rootDirectory;
		DWORD fileNameLength;
		wchar_t fileName[1];
	};
	constexpr auto FILE_RENAME_INFO_EX_CLASS = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
	constexpr DWORD RENAME_FLAG_REPLACE_IF_EXISTS = 0x00000001UL;
	constexpr DWORD RENAME_FLAG_POSIX_SEMANTICS = 0x00000002UL;
	constexpr DWORD RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE = 0x00000040UL;

	if (handle == INVALID_HANDLE_VALUE || handle == nullptr || destination.empty()
		|| destination.size() > (static_cast<std::size_t>((std::numeric_limits<DWORD>::max)()) / sizeof(wchar_t)) - 2U)
	{
		SetLastError(ERROR_INVALID_PARAMETER);
		return false;
	}
	const std::size_t nameBytes = destination.size() * sizeof(wchar_t);
	const std::size_t infoBytes = offsetof(RDSFileRenameInfoEx, fileName) + nameBytes + sizeof(wchar_t);
	std::vector<std::uint8_t> buffer(infoBytes, 0);
	auto *info = reinterpret_cast<RDSFileRenameInfoEx *>(buffer.data());
	info->flags = RENAME_FLAG_POSIX_SEMANTICS | (allowOverwrite
		? RENAME_FLAG_REPLACE_IF_EXISTS | RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE : 0UL);
	info->rootDirectory = nullptr;
	info->fileNameLength = static_cast<DWORD>(nameBytes);
	std::copy_n(destination.c_str(), destination.size() + 1U, info->fileName);
	if (SetFileInformationByHandle(
		handle,
		FILE_RENAME_INFO_EX_CLASS,
		info,
		static_cast<DWORD>(buffer.size())) != FALSE)
	{
		return true;
	}
	const DWORD exError = GetLastError();
	if (exError != ERROR_INVALID_PARAMETER
		&& exError != ERROR_NOT_SUPPORTED
		&& exError != ERROR_INVALID_FUNCTION)
	{
		SetLastError(exError);
		return false;
	}
	// Fallback for Windows 7/8/early-10 or non-NTFS volumes: standard FileRenameInfo on the same open handle.
	info->flags = allowOverwrite ? 1UL : 0UL;
	return SetFileInformationByHandle(
		handle,
		FileRenameInfo,
		info,
		static_cast<DWORD>(buffer.size())) != FALSE;
}

bool RenameOpenHandleWithRetry(HANDLE handle, const std::wstring &destination, bool allowOverwrite)
{
	for (int attempt = 0; attempt < 5; ++attempt)
	{
		if (RenameOpenHandleOnce(handle, destination, allowOverwrite))
			return true;
		const DWORD error = GetLastError();
		if (error != ERROR_SHARING_VIOLATION
			&& (!allowOverwrite || error != ERROR_ACCESS_DENIED))
		{
			SetLastError(error);
			return false;
		}
		Sleep(50);
	}
	return RenameOpenHandleOnce(handle, destination, allowOverwrite);
}

bool MarkOpenHandleForDelete(HANDLE handle, DWORD *errorCode)
{
	if (errorCode != nullptr)
		*errorCode = ERROR_SUCCESS;
	if (handle == INVALID_HANDLE_VALUE || handle == nullptr)
	{
		if (errorCode != nullptr)
			*errorCode = ERROR_INVALID_HANDLE;
		return false;
	}
	struct RDSFileDispositionInfoEx
	{
		DWORD flags;
	};
	constexpr auto FILE_DISPOSITION_INFO_EX_CLASS = static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);
	constexpr DWORD DISPOSITION_FLAG_DELETE = 0x00000001UL;
	constexpr DWORD DISPOSITION_FLAG_POSIX_SEMANTICS = 0x00000002UL;
	RDSFileDispositionInfoEx dispositionEx = { DISPOSITION_FLAG_DELETE | DISPOSITION_FLAG_POSIX_SEMANTICS };
	if (SetFileInformationByHandle(
		handle,
		FILE_DISPOSITION_INFO_EX_CLASS,
		&dispositionEx,
		sizeof(dispositionEx)) != FALSE)
	{
		return true;
	}
	const DWORD exError = GetLastError();
	if (exError == ERROR_INVALID_PARAMETER
		|| exError == ERROR_NOT_SUPPORTED
		|| exError == ERROR_INVALID_FUNCTION)
	{
		FILE_DISPOSITION_INFO disposition = {};
		disposition.DeleteFile = TRUE;
		if (SetFileInformationByHandle(
			handle,
			FileDispositionInfo,
			&disposition,
			sizeof(disposition)) != FALSE)
		{
			return true;
		}
		if (errorCode != nullptr)
			*errorCode = GetLastError();
		return false;
	}
	if (errorCode != nullptr)
		*errorCode = exError;
	return false;
}

bool TryPosixReplaceRename(const std::wstring &source, const std::wstring &destination)
{
	RDSScopedHandle sourceHandle(CreateFileW(
		source.c_str(),
		DELETE,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr,
		OPEN_EXISTING,
		FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (sourceHandle.get() == INVALID_HANDLE_VALUE)
		return false;
	return RenameOpenHandleOnce(sourceHandle.get(), destination, true);
}

bool MoveFileWithRetry(const std::wstring &source, const std::wstring &destination, DWORD flags)
{
	for (int attempt = 0; attempt < 5; ++attempt)
	{
		if (MoveFileExW(source.c_str(), destination.c_str(), flags))
			return true;
		const DWORD error = GetLastError();
		if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)
		{
			SetLastError(error);
			return false;
		}
		if ((flags & MOVEFILE_REPLACE_EXISTING) != 0
			&& TryPosixReplaceRename(source, destination))
		{
			return true;
		}
		Sleep(50);
	}
	if (MoveFileExW(source.c_str(), destination.c_str(), flags) != FALSE)
		return true;
	const DWORD error = GetLastError();
	if ((flags & MOVEFILE_REPLACE_EXISTING) != 0
		&& (error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED)
		&& TryPosixReplaceRename(source, destination))
	{
		return true;
	}
	SetLastError(error);
	return false;
}

bool WriteOfferMetadata(
	const std::wstring &path,
	const remote::RDSFileOffer &offer,
	DWORD creation)
{
	std::vector<std::uint8_t> payload;
	if (remote::EncodeFileOffer(offer, &payload)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return false;
	GUID identifier{};
	wchar_t suffix[40]{};
	if (FAILED(CoCreateGuid(&identifier)) || StringFromGUID2(identifier, suffix, 40) == 0)
	{
		SetLastError(ERROR_GEN_FAILURE);
		return false;
	}
	const std::wstring tempPath = path + L".tmp-" + suffix;
	RDSScopedHandle file(CreateFileW(
		tempPath.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_NEW,
		FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (file.get() == INVALID_HANDLE_VALUE)
		return false;
	DWORD bytesWritten = 0;
	const bool written = WriteFile(
		file.get(),
		payload.data(),
		static_cast<DWORD>(payload.size()),
		&bytesWritten,
		nullptr) != FALSE
		&& bytesWritten == payload.size()
		&& FlushFileBuffers(file.get()) != FALSE;
	file.reset();
	if (!written)
	{
		DeleteFileW(tempPath.c_str());
		return false;
	}
	const DWORD moveFlags = MOVEFILE_WRITE_THROUGH
		| (creation == CREATE_NEW ? 0U : MOVEFILE_REPLACE_EXISTING);
	if (!MoveFileWithRetry(tempPath, path, moveFlags))
	{
		const DWORD error = GetLastError();
		DeleteFileW(tempPath.c_str());
		SetLastError(error);
		return false;
	}
	return true;
}

bool OfferMetadataMatches(
	const std::wstring &path,
	const remote::RDSFileOffer &offer)
{
	RDSScopedHandle file(CreateFileW(
		path.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (file.get() == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER size = {};
	if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0
		|| size.QuadPart > static_cast<LONGLONG>(remote::TASK_MAXIMUM_FILE_NAME_BYTES
			+ remote::TASK_MAXIMUM_FILE_FOLDER_BYTES + 128U))
		return false;
	std::vector<std::uint8_t> payload(static_cast<std::size_t>(size.QuadPart));
	DWORD bytesRead = 0;
	if (!ReadFile(
		file.get(),
		payload.data(),
		static_cast<DWORD>(payload.size()),
		&bytesRead,
		nullptr) || bytesRead != payload.size())
		return false;
	remote::RDSFileOffer stored;
	return remote::DecodeFileOffer(payload, &stored)
		== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		&& stored.fileName == offer.fileName
		&& stored.fileSize == offer.fileSize
		&& stored.sha256 == offer.sha256
		&& stored.kind == offer.kind && stored.scope == offer.scope && stored.folder == offer.folder;
}

std::wstring FileStagingPath(
	const std::wstring &target,
	const remote::RDSFileOffer &offer,
	bool managed,
	DWORD *win32Error = nullptr)
{
	const auto setErr = [win32Error](DWORD code)
	{
		if (win32Error != nullptr)
			*win32Error = (code == ERROR_SUCCESS) ? ERROR_ACCESS_DENIED : code;
	};
	const auto directory = std::filesystem::path(target).parent_path() / L".rds-transfer";
	if (!CreateDirectoryW(directory.c_str(), nullptr))
	{
		const DWORD createErr = GetLastError();
		if (createErr != ERROR_ALREADY_EXISTS)
		{
			setErr(createErr);
			return {};
		}
	}
	if (managed && !remote::HasSafePathComponents(directory.wstring(), false))
	{
		setErr(ERROR_ACCESS_DENIED);
		return {};
	}
	const DWORD attributes = GetFileAttributesW(directory.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0
		|| (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
	{
		setErr(attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_ACCESS_DENIED);
		return {};
	}
	std::wstring key = target + offer.scope + static_cast<wchar_t>(offer.kind);
	if (!managed)
	{
		key += offer.fileName;
		key += L'\0';
	}
	for (const auto value : offer.sha256)
		key += static_cast<wchar_t>(value);
	remote::RDSSha256Digest digest{};
	if (remote::ComputeSha256(reinterpret_cast<const std::uint8_t *>(key.data()), key.size() * sizeof(wchar_t), &digest)
		!= remote::RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		return {};
	}
	constexpr wchar_t HEX[] = L"0123456789abcdef";
	std::wstring filename;
	for (const auto value : digest)
	{
		filename.push_back(HEX[value >> 4U]);
		filename.push_back(HEX[value & 15U]);
	}
	return (directory / (filename + L".part")).wstring();
}
}

namespace remote
{
HRESULT ComputeFileSha256(
	const std::wstring &path,
	RDSSha256Digest *digest,
	std::uint64_t *fileSize)
{
	return ComputeFileSha256(path, nullptr, digest, fileSize);
}

HRESULT ComputeFileSha256(
	const std::wstring &path,
	const std::atomic<bool> *cancelRequested,
	RDSSha256Digest *digest,
	std::uint64_t *fileSize)
{
	if (path.empty() || digest == nullptr || fileSize == nullptr)
		return E_INVALIDARG;
	RDSScopedHandle file(CreateFileW(
		path.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
		nullptr));
	if (file.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());

	LARGE_INTEGER size = {};
	if (!GetFileSizeEx(file.get(), &size))
		return HRESULT_FROM_WIN32(GetLastError());
	if (size.QuadPart < 0)
		return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
	const HRESULT result = CopyAndHashFileRange(
		file.get(), INVALID_HANDLE_VALUE, static_cast<std::uint64_t>(size.QuadPart), cancelRequested, digest);
	if (SUCCEEDED(result))
		*fileSize = static_cast<std::uint64_t>(size.QuadPart);
	return result;
}

HRESULT CopyAndHashFileRange(
	HANDLE source,
	HANDLE destination,
	std::uint64_t length,
	const std::atomic<bool> *cancelRequested,
	RDSSha256Digest *digest)
{
	if (source == nullptr || source == INVALID_HANDLE_VALUE || digest == nullptr)
		return E_INVALIDARG;
	if (cancelRequested != nullptr && cancelRequested->load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	RDSAlgorithmHandle algorithm;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
		algorithm.address(),
		BCRYPT_SHA256_ALGORITHM,
		nullptr,
		0)))
		return E_FAIL;
	DWORD objectSize = 0;
	DWORD resultSize = 0;
	if (!BCRYPT_SUCCESS(BCryptGetProperty(
		algorithm.get(),
		BCRYPT_OBJECT_LENGTH,
		reinterpret_cast<PUCHAR>(&objectSize),
		sizeof(objectSize),
		&resultSize,
		0)))
		return E_FAIL;
	std::vector<std::uint8_t> hashObject(objectSize);
	RDSHashHandle hash;
	if (!BCRYPT_SUCCESS(BCryptCreateHash(
		algorithm.get(),
		hash.address(),
		hashObject.data(),
		static_cast<ULONG>(hashObject.size()),
		nullptr,
		0,
		0)))
		return E_FAIL;

	std::vector<std::uint8_t> buffer(HASH_BUFFER_SIZE);
	std::uint64_t remaining = length;
	while (remaining != 0)
	{
		if (cancelRequested != nullptr && cancelRequested->load())
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		DWORD bytesRead = 0;
		if (!ReadFile(
			source,
			buffer.data(),
			static_cast<DWORD>((std::min<std::uint64_t>)(buffer.size(), remaining)),
			&bytesRead,
			nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
		if (bytesRead == 0)
			return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
		if (!BCRYPT_SUCCESS(BCryptHashData(hash.get(), buffer.data(), bytesRead, 0)))
			return E_FAIL;
		if (destination != INVALID_HANDLE_VALUE)
		{
			DWORD copied = 0;
			while (copied != bytesRead)
			{
				DWORD written = 0;
				if (!WriteFile(destination, buffer.data() + copied, bytesRead - copied, &written, nullptr))
					return HRESULT_FROM_WIN32(GetLastError());
				if (written == 0)
					return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
				copied += written;
			}
		}
		remaining -= bytesRead;
	}
	if (!BCRYPT_SUCCESS(BCryptFinishHash(
		hash.get(),
		digest->data(),
		static_cast<ULONG>(digest->size()),
		0)))
		return E_FAIL;
	return S_OK;
}

bool IsSafeTransferFileName(const std::wstring &fileName)
{
	if (fileName.empty() || fileName.size() > 255 || fileName.back() == L'.' || fileName.back() == L' '
		|| fileName.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos
		|| std::any_of(fileName.begin(), fileName.end(), [](wchar_t value) { return value < 32; }))
	{
		return false;
	}
	std::wstring base = fileName.substr(0, fileName.find(L'.'));
	while (!base.empty() && base.back() == L' ')
		base.pop_back();
	for (const wchar_t *reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
	{
		if (_wcsicmp(base.c_str(), reserved) == 0)
			return false;
	}
	if (base.size() == 4 && (_wcsnicmp(base.c_str(), L"COM", 3) == 0 || _wcsnicmp(base.c_str(), L"LPT", 3) == 0))
	{
		const wchar_t digit = base[3];
		if ((digit >= L'1' && digit <= L'9') || digit == L'\xB9' || digit == L'\xB2' || digit == L'\xB3')
			return false;
	}
	return true;
}

class RDSFileSource::RDSFileSourceData
{
public:
	RDSFileSourceData()
		: path()
		, fileOffer()
		, file()
		, readMutex()
	{
	}

	std::wstring path;
	RDSFileOffer fileOffer;
	RDSScopedHandle file;
	mutable std::mutex readMutex;
};

RDSFileSource::RDSFileSource()
	: m_data(std::make_unique<RDSFileSourceData>())
{
}

RDSFileSource::~RDSFileSource() = default;

HRESULT RDSFileSource::open(const std::wstring &path)
{
	return open(path, nullptr);
}

HRESULT RDSFileSource::open(const std::wstring &path, const std::atomic<bool> *cancelRequested)
{
	if (path.empty())
		return E_INVALIDARG;
	RDSFileOffer offer;
	offer.fileName = BaseName(path);
	if (!IsSafeTransferFileName(offer.fileName))
		return HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
	RDSScopedHandle handle(CreateFileW(
		path.c_str(),
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (handle.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	LARGE_INTEGER size = {};
	if (!GetFileSizeEx(handle.get(), &size))
		return HRESULT_FROM_WIN32(GetLastError());
	if (size.QuadPart < 0)
		return HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
	offer.fileSize = static_cast<std::uint64_t>(size.QuadPart);
	HRESULT result = CopyAndHashFileRange(
		handle.get(),
		INVALID_HANDLE_VALUE,
		offer.fileSize,
		cancelRequested,
		&offer.sha256);
	if (FAILED(result))
		return result;
	std::lock_guard<std::mutex> lock(m_data->readMutex);
	m_data->path = path;
	m_data->fileOffer = offer;
	m_data->file.reset(handle.release());
	return S_OK;
}

void RDSFileSource::close()
{
	std::lock_guard<std::mutex> lock(m_data->readMutex);
	m_data->file.reset();
	m_data->path.clear();
	m_data->fileOffer = RDSFileOffer();
}

const RDSFileOffer &RDSFileSource::offer() const
{
	return m_data->fileOffer;
}

HRESULT RDSFileSource::readChunk(
	std::uint64_t offset,
	std::size_t maximumBytes,
	RDSFileChunk *chunk) const
{
	if (chunk == nullptr || maximumBytes == 0
		|| maximumBytes > TASK_MAXIMUM_FILE_CHUNK_BYTES)
		return E_INVALIDARG;
	std::lock_guard<std::mutex> lock(m_data->readMutex);
	if (m_data->path.empty() || m_data->file.get() == INVALID_HANDLE_VALUE)
		return E_INVALIDARG;
	if (offset > m_data->fileOffer.fileSize)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	chunk->offset = offset;
	chunk->data.clear();
	if (offset == m_data->fileOffer.fileSize)
		return S_FALSE;

	HRESULT result = SeekFile(m_data->file.get(), offset);
	if (FAILED(result))
		return result;
	const std::uint64_t remaining = m_data->fileOffer.fileSize - offset;
	const DWORD requested = static_cast<DWORD>((std::min<std::uint64_t>)(
		remaining,
		maximumBytes));
	chunk->data.resize(requested);
	DWORD bytesRead = 0;
	if (!ReadFile(m_data->file.get(), chunk->data.data(), requested, &bytesRead, nullptr))
		return HRESULT_FROM_WIN32(GetLastError());
	chunk->data.resize(bytesRead);
	return bytesRead == 0 ? HRESULT_FROM_WIN32(ERROR_HANDLE_EOF) : S_OK;
}

class RDSFileSink::RDSFileSinkData
{
public:
	RDSFileSinkData()
		: targetPath()
		, stagingPath()
		, metadataPath()
		, fileOffer()
		, confirmed(0)
		, file(INVALID_HANDLE_VALUE)
		, allowOverwrite(false)
		, lastCleanupResult(S_OK)
		, lastCleanupWarning()
	{
	}

	~RDSFileSinkData()
	{
		if (file != INVALID_HANDLE_VALUE)
			CloseHandle(file);
	}

	std::wstring targetPath;
	std::wstring stagingPath;
	std::wstring metadataPath;
	RDSFileOffer fileOffer;
	std::uint64_t confirmed;
	HANDLE file;
	bool allowOverwrite;
	HRESULT lastCleanupResult;
	std::wstring lastCleanupWarning;
};

RDSFileSink::RDSFileSink()
	: m_data(std::make_unique<RDSFileSinkData>())
{
}

RDSFileSink::~RDSFileSink() = default;

HRESULT RDSFileSink::prepare(
	const std::wstring &targetPath,
	const RDSFileOffer &offer,
	bool allowResume,
	bool allowOverwrite)
{
	if (targetPath.empty() || !IsSafeTransferFileName(offer.fileName))
		return E_INVALIDARG;
	if (m_data->file != INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	m_data->lastCleanupResult = S_OK;
	m_data->lastCleanupWarning.clear();
	const bool managed = offer.kind != RDSFileOfferKind::LegacyFileOfferKind;
	if (managed && (!HasSafePathComponents(targetPath, true)
		|| _wcsicmp(offer.fileName.c_str(), L".rds-transfer") == 0))
	{
		return E_ACCESSDENIED;
	}
	const DWORD targetAttributes = GetFileAttributesW(targetPath.c_str());
	if (targetAttributes != INVALID_FILE_ATTRIBUTES
		&& (!allowOverwrite || (targetAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0))
		return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);

	const std::wstring legacyPath = targetPath + L".rds.part";
	const bool canResumeLegacy = !managed && allowResume && FileExists(legacyPath)
		&& OfferMetadataMatches(legacyPath + L".meta", offer);
	DWORD stagingError = ERROR_ACCESS_DENIED;
	const std::wstring stagingPath = canResumeLegacy
		? legacyPath
		: FileStagingPath(targetPath, offer, managed, &stagingError);
	if (stagingPath.empty())
		return HRESULT_FROM_WIN32(stagingError == ERROR_SUCCESS ? ERROR_ACCESS_DENIED : stagingError);
	const std::wstring metadataPath = stagingPath + L".meta";
	if (managed && (!HasSafePathComponents(stagingPath, true) || !HasSafePathComponents(metadataPath, true)))
		return E_ACCESSDENIED;
	const bool hasPartial = FileExists(stagingPath);
	const bool metadataMatches = canResumeLegacy || (allowResume && OfferMetadataMatches(metadataPath, offer));
	const bool resumeExisting = hasPartial && metadataMatches;
	if (managed && !resumeExisting)
	{
		// Clean up orphaned or corrupt staging files left by a prior crash so resume never wedges.
		DeleteFileW(stagingPath.c_str());
		DeleteFileW(metadataPath.c_str());
		if (!WriteOfferMetadata(metadataPath, offer, CREATE_ALWAYS))
			return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
	}
	const DWORD creation = resumeExisting ? OPEN_EXISTING : (managed ? CREATE_ALWAYS : CREATE_NEW);
	RDSScopedHandle file(CreateFileW(
		stagingPath.c_str(),
		GENERIC_READ | GENERIC_WRITE | DELETE,
		0,
		nullptr,
		creation,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
		nullptr));
	if (file.get() == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	BY_HANDLE_FILE_INFORMATION info{};
	if (!GetFileInformationByHandle(file.get(), &info))
		return HRESULT_FROM_WIN32(GetLastError());
	if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
		return E_ACCESSDENIED;
	if (!managed && !resumeExisting && !WriteOfferMetadata(metadataPath, offer, CREATE_NEW))
	{
		const DWORD error = GetLastError();
		MarkOpenHandleForDelete(file.get(), nullptr);
		return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_WRITE_FAULT : error);
	}

	LARGE_INTEGER size = {};
	if (!GetFileSizeEx(file.get(), &size))
		return HRESULT_FROM_WIN32(GetLastError());
	if (size.QuadPart < 0 || static_cast<std::uint64_t>(size.QuadPart) > offer.fileSize)
	{
		if (managed)
		{
			// Truncate corrupted oversized managed staging file and restart cleanly from offset 0.
			if (FAILED(SeekFile(file.get(), 0)) || !SetEndOfFile(file.get()))
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			size.QuadPart = 0;
		}
		else
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
	}
	HRESULT result = SeekFile(file.get(), static_cast<std::uint64_t>(size.QuadPart));
	if (FAILED(result))
		return result;

	m_data->targetPath = targetPath;
	m_data->stagingPath = stagingPath;
	m_data->metadataPath = metadataPath;
	m_data->fileOffer = offer;
	m_data->confirmed = static_cast<std::uint64_t>(size.QuadPart);
	m_data->file = file.release();
	m_data->allowOverwrite = allowOverwrite;
	return S_OK;
}

HRESULT RDSFileSink::writeChunk(const RDSFileChunk &chunk)
{
	if (m_data->file == INVALID_HANDLE_VALUE || chunk.data.empty()
		|| chunk.data.size() > TASK_MAXIMUM_FILE_CHUNK_BYTES)
		return E_INVALIDARG;
	if (chunk.offset < m_data->confirmed)
	{
		const std::uint64_t chunkEnd = chunk.offset + chunk.data.size();
		return chunkEnd <= m_data->confirmed
			? S_FALSE
			: HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	if (chunk.offset != m_data->confirmed
		|| chunk.data.size() > m_data->fileOffer.fileSize - m_data->confirmed)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

	DWORD bytesWritten = 0;
	const BOOL written = WriteFile(
		m_data->file,
		chunk.data.data(),
		static_cast<DWORD>(chunk.data.size()),
		&bytesWritten,
		nullptr);
	if (!written || bytesWritten != chunk.data.size())
	{
		const DWORD writeError = written ? ERROR_WRITE_FAULT : GetLastError();
		// A failed synchronous write may leave an unacknowledged tail in the staging file.
		if (FAILED(SeekFile(m_data->file, m_data->confirmed)) || !SetEndOfFile(m_data->file))
			cancel(false);
		return HRESULT_FROM_WIN32(writeError == ERROR_SUCCESS ? ERROR_WRITE_FAULT : writeError);
	}
	m_data->confirmed += bytesWritten;
	return S_OK;
}

HRESULT RDSFileSink::finalize()
{
	return finalize(nullptr);
}

HRESULT RDSFileSink::finalize(const std::atomic<bool> *cancelRequested)
{
	if (m_data->file == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_data->confirmed != m_data->fileOffer.fileSize)
		return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
	if (!FlushFileBuffers(m_data->file))
		return HRESULT_FROM_WIN32(GetLastError());

	// Verify SHA-256 and commit/restore directly through the same exclusively held handle.
	RDSSha256Digest digest = {};
	LARGE_INTEGER actualSize = {};
	HRESULT result = GetFileSizeEx(m_data->file, &actualSize)
		? SeekFile(m_data->file, 0)
		: HRESULT_FROM_WIN32(GetLastError());
	if (SUCCEEDED(result) && (actualSize.QuadPart < 0
		|| static_cast<std::uint64_t>(actualSize.QuadPart) != m_data->fileOffer.fileSize))
		result = HRESULT_FROM_WIN32(ERROR_CRC);
	if (SUCCEEDED(result))
	{
		result = CopyAndHashFileRange(
			m_data->file,
			INVALID_HANDLE_VALUE,
			m_data->fileOffer.fileSize,
			cancelRequested,
			&digest);
	}
	if (FAILED(result))
	{
		CloseHandle(m_data->file);
		m_data->file = INVALID_HANDLE_VALUE;
		return result;
	}
	if (digest != m_data->fileOffer.sha256)
	{
		CloseHandle(m_data->file);
		m_data->file = INVALID_HANDLE_VALUE;
		return HRESULT_FROM_WIN32(ERROR_CRC);
	}
	if (cancelRequested != nullptr && cancelRequested->load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	if (m_data->fileOffer.kind != RDSFileOfferKind::LegacyFileOfferKind
		&& !HasSafePathComponents(m_data->targetPath, true))
	{
		CloseHandle(m_data->file);
		m_data->file = INVALID_HANDLE_VALUE;
		return E_ACCESSDENIED;
	}
	m_data->lastCleanupResult = S_OK;
	m_data->lastCleanupWarning.clear();
	if (m_data->fileOffer.kind == RDSFileOfferKind::FolderFileOfferKind)
	{
		result = RestoreFolderArchive(m_data->file, m_data->targetPath, cancelRequested);
		if (SUCCEEDED(result))
		{
			// Remove the verified staging archive strictly through the already-open handle.
			// Never fall back to a path-based DeleteFileW after closing the handle; if handle
			// deletion fails, keep the committed target directory and record the cleanup warning.
			DWORD cleanupError = ERROR_SUCCESS;
			const bool markedForDelete = MarkOpenHandleForDelete(m_data->file, &cleanupError);
			CloseHandle(m_data->file);
			m_data->file = INVALID_HANDLE_VALUE;
			if (!markedForDelete)
			{
				const DWORD recordedError = cleanupError == ERROR_SUCCESS ? ERROR_GEN_FAILURE : cleanupError;
				m_data->lastCleanupResult = HRESULT_FROM_WIN32(recordedError);
				m_data->lastCleanupWarning =
					L"Folder archive committed, but handle-based staging cleanup failed (error "
					+ std::to_wstring(recordedError) + L"): " + m_data->stagingPath;
				OutputDebugStringW((m_data->lastCleanupWarning + L"\n").c_str());
			}
		}
		else
		{
			CloseHandle(m_data->file);
			m_data->file = INVALID_HANDLE_VALUE;
			return result;
		}
	}
	else
	{
		const bool renamed = RenameOpenHandleWithRetry(
			m_data->file,
			m_data->targetPath,
			m_data->allowOverwrite);
		const DWORD renameError = renamed ? ERROR_SUCCESS : GetLastError();
		CloseHandle(m_data->file);
		m_data->file = INVALID_HANDLE_VALUE;
		if (!renamed)
			return HRESULT_FROM_WIN32(renameError == ERROR_SUCCESS ? ERROR_GEN_FAILURE : renameError);
	}
	DeleteFileW(m_data->metadataPath.c_str());
	m_data->stagingPath.clear();
	m_data->metadataPath.clear();
	return S_OK;
}

void RDSFileSink::cancel(bool retainPartialFile)
{
	if (m_data->file != INVALID_HANDLE_VALUE)
	{
		CloseHandle(m_data->file);
		m_data->file = INVALID_HANDLE_VALUE;
	}
	if (!retainPartialFile && !m_data->stagingPath.empty())
		DeleteFileW(m_data->stagingPath.c_str());
	if (!retainPartialFile && !m_data->metadataPath.empty())
		DeleteFileW(m_data->metadataPath.c_str());
	m_data->targetPath.clear();
	if (!retainPartialFile)
	{
		m_data->stagingPath.clear();
		m_data->metadataPath.clear();
	}
	m_data->fileOffer = RDSFileOffer();
	m_data->confirmed = 0;
}

std::uint64_t RDSFileSink::confirmedOffset() const
{
	return m_data->confirmed;
}

const std::wstring &RDSFileSink::partialPath() const
{
	return m_data->stagingPath;
}

HRESULT RDSFileSink::lastStagingCleanupResult() const
{
	return m_data->lastCleanupResult;
}

const std::wstring &RDSFileSink::lastCleanupWarning() const
{
	return m_data->lastCleanupWarning;
}
}
