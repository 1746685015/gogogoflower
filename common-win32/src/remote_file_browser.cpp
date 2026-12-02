/*
 * File: remote_file_browser.cpp
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Implement bounded listings that cannot escape the authorized root.
 * SPDX-License-Identifier: MIT
 */

#include "remote/remote_file_browser.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "remote/crypto_hash.h"
#include "remote/device_identity.h"
#include "remote/file_transfer.h"

namespace
{
bool ContainsControlCharacter(const std::wstring &value)
{
	return std::any_of(value.begin(), value.end(), [](wchar_t character) {
		return character < 32;
	});
}

bool IsLocalDrivePath(const std::wstring &canonical)
{
	if (canonical.size() < 3)
		return false;
	const wchar_t drive = canonical[0];
	const bool alpha = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
	return alpha && canonical[1] == L':' && canonical[2] == L'\\';
}

bool IsUnsafeReparseTag(DWORD attributes, DWORD reparseTag)
{
	if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
		return false;
	// Allow only Microsoft OneDrive / Cloud Filter placeholders (IO_REPARSE_TAG_CLOUD..CLOUD_F);
	// reject all symlinks, junctions, mount points, and unknown reparse points.
	return (reparseTag & ~0x0000F000UL) != 0x9000001AUL;
}

bool IsUnsafeReparsePoint(const std::wstring &path, DWORD attributes)
{
	if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
		return false;
	WIN32_FIND_DATAW data = {};
	const HANDLE findHandle = FindFirstFileW(path.c_str(), &data);
	if (findHandle == INVALID_HANDLE_VALUE)
		return true;
	FindClose(findHandle);
	return IsUnsafeReparseTag(data.dwFileAttributes, data.dwReserved0);
}
}

namespace remote
{
bool HasSafePathComponents(const std::wstring &path, bool allowMissingLeaf)
{
	std::wstring canonical;
	if (!CanonicalRemoteRoot(path, &canonical) || !IsLocalDrivePath(canonical))
		return false;
	const std::filesystem::path safePath(canonical);
	auto prefix = safePath.root_path();
	const DWORD rootAttributes = GetFileAttributesW(prefix.c_str());
	if (rootAttributes == INVALID_FILE_ATTRIBUTES
		|| (rootAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
	{
		return false;
	}
	const auto relative = safePath.relative_path();
	for (auto component = relative.begin(); component != relative.end(); ++component)
	{
		if (!IsSafeTransferFileName(component->wstring()))
			return false;
		prefix /= *component;
		const DWORD attributes = GetFileAttributesW(prefix.c_str());
		const bool leaf = std::next(component) == relative.end();
		if (attributes == INVALID_FILE_ATTRIBUTES)
			return leaf && allowMissingLeaf && GetLastError() == ERROR_FILE_NOT_FOUND;
		if (IsUnsafeReparsePoint(prefix.wstring(), attributes)
			|| (!leaf && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0))
			return false;
	}
	return true;
}

bool IsFileDirectoryScope(const std::wstring &value)
{
	return value.size() == 64 && value.find_first_not_of(L"0123456789abcdef") == std::wstring::npos;
}

std::wstring FileDirectoryScope(const std::wstring &root)
{
	if (root.empty() || !HasSafePathComponents(root, false))
		return {};
	const HANDLE folder = CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (folder == INVALID_HANDLE_VALUE)
		return {};
	BY_HANDLE_FILE_INFORMATION info{};
	const bool read = GetFileInformationByHandle(folder, &info) != FALSE;
	CloseHandle(folder);
	if (!read || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0
		|| IsUnsafeReparsePoint(root, info.dwFileAttributes))
	{
		return {};
	}
	RDSDeviceIdentityPublicKey key{};
	std::wstring identity;
	if (LoadDeviceIdentityPublicKey(&key) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| FormatDeviceIdentityFingerprint(key, &identity) != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		return {};
	}
	for (const DWORD field : {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow})
		identity += L"/" + std::to_wstring(field);
	RDSSha256Digest digest{};
	if (ComputeSha256(reinterpret_cast<const std::uint8_t *>(identity.data()), identity.size() * sizeof(wchar_t), &digest)
		!= RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		return {};
	}
	constexpr wchar_t HEX[] = L"0123456789abcdef";
	std::wstring scope;
	for (const auto value : digest)
	{
		scope.push_back(HEX[value >> 4U]);
		scope.push_back(HEX[value & 15U]);
	}
	return scope;
}

bool IsSafeRemoteRelativePath(
	const std::wstring &relativePath,
	bool allowEmpty)
{
	if (relativePath.empty())
		return allowEmpty;
	if (relativePath.front() == L'\\' || relativePath.front() == L'/'
		|| relativePath.find(L':') != std::wstring::npos
		|| ContainsControlCharacter(relativePath))
		return false;
	std::wstring normalized = relativePath;
	std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
	std::size_t start = 0;
	while (start < normalized.size())
	{
		const std::size_t end = normalized.find(L'\\', start);
		const std::wstring part = normalized.substr(start, end - start);
		if (!IsSafeTransferFileName(part) || _wcsicmp(part.c_str(), L".rds-transfer") == 0
			|| _wcsnicmp(part.c_str(), L".rds-folder-", 12) == 0)
			return false;
		if (end == std::wstring::npos)
			break;
		start = end + 1U;
	}
	return true;
}

bool CanonicalRemoteRoot(
	const std::wstring &path,
	std::wstring *root)
{
	if (path.empty() || root == nullptr || ContainsControlCharacter(path))
		return false;
	std::vector<wchar_t> buffer(32768, L'\0');
	const DWORD length = GetFullPathNameW(
		path.c_str(),
		static_cast<DWORD>(buffer.size()),
		buffer.data(),
		nullptr);
	if (length == 0 || length >= buffer.size())
		return false;
	root->assign(buffer.data(), length);
	while (root->size() > 3 && root->back() == L'\\')
		root->pop_back();
	return true;
}

bool ResolveRemotePath(
	const std::wstring &root,
	const std::wstring &relativePath,
	bool allowEmpty,
	std::wstring *resolved)
{
	if (resolved == nullptr || root.empty()
		|| !IsSafeRemoteRelativePath(relativePath, allowEmpty))
		return false;
	const std::wstring combined = relativePath.empty()
		? root : root + L"\\" + relativePath;
	if (!CanonicalRemoteRoot(combined, resolved) || resolved->size() < root.size()
		|| _wcsnicmp(resolved->c_str(), root.c_str(), root.size()) != 0)
		return false;
	return resolved->size() == root.size() || root.back() == L'\\'
		|| (*resolved)[root.size()] == L'\\';
}

static HRESULT BuildListing(
	const std::wstring &directory,
	const std::wstring &relativePath,
	const std::wstring *after,
	std::wstring *listing,
	const std::function<bool()> &cancelled)
{
	if (listing == nullptr)
		return E_POINTER;
	if (cancelled && cancelled())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	if (!HasSafePathComponents(directory, false))
		return E_ACCESSDENIED;
	WIN32_FIND_DATAW data = {};
	HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &data);
	if (search == INVALID_HANDLE_VALUE)
	{
		const DWORD error = GetLastError();
		const DWORD attributes = GetFileAttributesW(directory.c_str());
		if (error != ERROR_FILE_NOT_FOUND || attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
			return HRESULT_FROM_WIN32(error);
		*listing = L"Approved remote folder: /" + relativePath + L"\r\n";
		return S_OK;
	}
	const std::unique_ptr<void, decltype(&FindClose)> closeSearch(search, &FindClose);
	constexpr std::size_t PAGE_SIZE = 256;
	std::map<std::wstring, std::wstring> entries;
	bool limited = false;
	do
	{
		if (cancelled && cancelled())
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		const std::wstring name = data.cFileName;
		if (name == L"." || name == L".."
			|| IsUnsafeReparseTag(data.dwFileAttributes, data.dwReserved0)
			|| !IsSafeRemoteRelativePath(name, false) || (after != nullptr && name <= *after))
			continue;
		const bool directoryEntry = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		const std::uint64_t size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U)
			| data.nFileSizeLow;
		const std::wstring prefix = directoryEntry
			? L"D\t" : L"F\t" + std::to_wstring(size) + L"\t";
		entries.emplace(after == nullptr ? prefix + name : name, prefix + name);
		if (entries.size() > PAGE_SIZE)
		{
			limited = true;
			entries.erase(std::prev(entries.end()));
			if (after == nullptr)
				break;
		}
	} while (FindNextFileW(search, &data));
	const DWORD error = GetLastError();
	if (error != ERROR_NO_MORE_FILES && !(limited && after == nullptr))
		return HRESULT_FROM_WIN32(error);
	std::wostringstream output;
	output << L"Approved remote folder: /" << relativePath << L"\r\n";
	std::size_t characters = relativePath.size() + 32;
	std::wstring last;
	for (const auto &entry : entries)
	{
		if (characters + entry.second.size() > 3900)
		{
			limited = true;
			break;
		}
		output << entry.second << L"\r\n";
		characters += entry.second.size() + 2;
		last = entry.first;
	}
	if (limited && after != nullptr)
	{
		if (last.empty())
			return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		output << L"C\t" << last << L"\r\n";
	}
	else if (limited)
	{
		output << L"... listing limited to 256 entries\r\n";
	}
	*listing = output.str();
	return S_OK;
}

HRESULT BuildRemoteDirectoryListing(const std::wstring &directory, const std::wstring &relativePath,
	std::wstring *listing, const std::function<bool()> &cancelled)
{
	return BuildListing(directory, relativePath, nullptr, listing, cancelled);
}

HRESULT BuildRemoteDirectoryPage(const std::wstring &directory, const std::wstring &relativePath,
	const std::wstring &after, std::wstring *listing, const std::function<bool()> &cancelled)
{
	if (!after.empty() && !IsSafeTransferFileName(after))
		return E_INVALIDARG;
	return BuildListing(directory, relativePath, &after, listing, cancelled);
}
}
