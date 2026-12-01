/*
 * File: file_queue_store.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Save unfinished jobs atomically without storing connection credentials.
 * SPDX-License-Identifier: MIT
 */

#include "remote/file_queue_store.h"

#include <shlobj.h>

#include <filesystem>
#include <sstream>
#include <utility>

#include "remote/crypto_hash.h"
#include "remote/remote_file_browser.h"

namespace
{
constexpr wchar_t QUEUE_VERSION[] = L"RDSQ2";
constexpr wchar_t QUEUE_VERSION_WITHOUT_STATUS[] = L"RDSQ1";
constexpr std::size_t MAXIMUM_QUEUE_BYTES = 4U * 1024U * 1024U;

bool IsAbsoluteQueuePath(const std::wstring &path)
{
	if (path.size() < 3 || path.size() > 32767 || path.find_first_of(L"\t\r\n") != std::wstring::npos
		|| path.find(L'\0') != std::wstring::npos)
	{
		return false;
	}
	const wchar_t drive = path[0];
	const bool driveLetter = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
	return driveLetter && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')
		&& std::filesystem::path(path).is_absolute();
}

bool IsValidFileJob(const remote::RDSFileJob &job)
{
	return remote::IsFileDirectoryScope(job.scope) && (job.upload
		? IsAbsoluteQueuePath(job.source) && remote::IsSafeRemoteRelativePath(job.destination, true)
		: remote::IsSafeRemoteRelativePath(job.source, false) && IsAbsoluteQueuePath(job.destination));
}

std::wstring QueueFileName(const std::wstring &peer)
{
	remote::RDSSha256Digest digest{};
	if (peer.empty() || remote::ComputeSha256(reinterpret_cast<const std::uint8_t *>(peer.data()),
		peer.size() * sizeof(wchar_t), &digest) != remote::RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		return {};
	}
	constexpr wchar_t HEX[] = L"0123456789abcdef";
	std::wstring file;
	for (const auto value : digest)
	{
		file.push_back(HEX[value >> 4U]);
		file.push_back(HEX[value & 15U]);
	}
	return file + L".queue";
}
}

namespace remote
{
RDSFileQueueStore::~RDSFileQueueStore()
{
	if (m_lock != INVALID_HANDLE_VALUE)
		CloseHandle(m_lock);
}

bool RDSFileQueueStore::open(const std::wstring &peer)
{
	if (m_lock != INVALID_HANDLE_VALUE)
		return false;
	const auto name = QueueFileName(peer);
	PWSTR localAppData = nullptr;
	if (name.empty() || FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)))
		return false;
	const auto directory = std::filesystem::path(localAppData) / L"RemoteDesktopCourseProject" / L"Transfers";
	CoTaskMemFree(localAppData);
	std::error_code error;
	std::filesystem::create_directories(directory, error);
	if (error || !HasSafePathComponents(directory.wstring(), false))
		return false;
	m_path = (directory / name).wstring();
	m_lock = CreateFileW((m_path + L".lock").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
		nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (m_lock != INVALID_HANDLE_VALUE)
		DeleteFileW((m_path + L".tmp").c_str());
	return m_lock != INVALID_HANDLE_VALUE;
}

bool RDSFileQueueStore::load(std::vector<RDSStoredFileJob> *jobs) const
{
	if (m_lock == INVALID_HANDLE_VALUE || jobs == nullptr)
		return false;
	const HANDLE file = CreateFileW(m_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_FILE_NOT_FOUND;
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0
		|| size.QuadPart > MAXIMUM_QUEUE_BYTES || size.QuadPart % sizeof(wchar_t) != 0)
	{
		CloseHandle(file);
		return false;
	}
	std::wstring contents(static_cast<std::size_t>(size.QuadPart) / sizeof(wchar_t), L'\0');
	DWORD read = 0;
	const bool loaded = ReadFile(file, contents.data(), static_cast<DWORD>(size.QuadPart), &read, nullptr) != FALSE;
	CloseHandle(file);
	if (!loaded || read != static_cast<DWORD>(size.QuadPart))
		return false;
	std::wistringstream input(contents);
	std::wstring line;
	if (!std::getline(input, line) || (line != QUEUE_VERSION && line != QUEUE_VERSION_WITHOUT_STATUS))
		return false;
	const bool hasStatus = line == QUEUE_VERSION;
	const std::size_t scopeStart = hasStatus ? 4 : 3;
	std::vector<RDSStoredFileJob> decoded;
	while (std::getline(input, line))
	{
		if (decoded.size() >= MAXIMUM_FILE_QUEUE_JOBS || line.size() < scopeStart + 2
			|| (line[0] != L'U' && line[0] != L'D') || (line[1] != L'F' && line[1] != L'D')
			|| line[scopeStart - 1] != L'\t' || (hasStatus && line[2] != L'P' && line[2] != L'F'))
		{
			return false;
		}
		const auto scopeEnd = line.find(L'\t', scopeStart);
		const auto sourceEnd = scopeEnd == std::wstring::npos ? scopeEnd : line.find(L'\t', scopeEnd + 1);
		if (scopeEnd == std::wstring::npos || sourceEnd == std::wstring::npos)
			return false;
		RDSFileJob job{};
		job.upload = line[0] == L'U';
		job.directory = line[1] == L'D';
		job.scope = line.substr(scopeStart, scopeEnd - scopeStart);
		job.source = line.substr(scopeEnd + 1, sourceEnd - scopeEnd - 1);
		job.destination = line.substr(sourceEnd + 1);
		if (!IsValidFileJob(job))
			return false;
		decoded.push_back({std::move(job), hasStatus && line[2] == L'F'});
	}
	*jobs = std::move(decoded);
	return true;
}

bool RDSFileQueueStore::save(const std::vector<RDSStoredFileJob> &jobs) const
{
	if (m_lock == INVALID_HANDLE_VALUE || jobs.size() > MAXIMUM_FILE_QUEUE_JOBS)
		return false;
	std::wstring output = QUEUE_VERSION;
	output += L'\n';
	for (const auto &entry : jobs)
	{
		const auto &job = entry.job;
		if (!IsValidFileJob(job))
			return false;
		output += job.upload ? L'U' : L'D';
		output += job.directory ? L'D' : L'F';
		output += entry.failed ? L'F' : L'P';
		output += L"\t" + job.scope + L"\t" + job.source + L"\t" + job.destination + L"\n";
	}
	if (output.size() > MAXIMUM_QUEUE_BYTES / sizeof(wchar_t))
		return false;
	const auto staging = m_path + L".tmp";
	const HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	const DWORD byteCount = static_cast<DWORD>(output.size() * sizeof(wchar_t));
	DWORD written = 0;
	const bool saved = WriteFile(file, output.data(), byteCount, &written, nullptr) != FALSE
		&& written == byteCount && FlushFileBuffers(file) != FALSE;
	CloseHandle(file);
	if (saved)
	{
		for (int attempt = 0; attempt < 5; ++attempt)
		{
			if (MoveFileExW(staging.c_str(), m_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
				return true;
			const DWORD error = GetLastError();
			if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)
				break;
			Sleep(30);
		}
	}
	DeleteFileW(staging.c_str());
	return false;
}
}
