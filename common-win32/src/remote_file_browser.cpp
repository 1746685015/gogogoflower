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
#include <sstream>
#include <string>
#include <vector>

#include "remote/file_transfer.h"

namespace
{
bool ContainsControlCharacter(const std::wstring &value)
{
	return std::any_of(value.begin(), value.end(), [](wchar_t character) {
		return character < 32;
	});
}
}

namespace remote
{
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
		if (!IsSafeTransferFileName(part))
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

HRESULT BuildRemoteDirectoryListing(
	const std::wstring &directory,
	const std::wstring &relativePath,
	std::wstring *listing)
{
	if (listing == nullptr)
		return E_POINTER;
	WIN32_FIND_DATAW data = {};
	HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &data);
	if (search == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	std::vector<std::wstring> entries;
	do
	{
		const std::wstring name = data.cFileName;
		if (name == L"." || name == L".."
			|| (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
			|| ContainsControlCharacter(name))
			continue;
		const bool directoryEntry = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		const std::uint64_t size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U)
			| data.nFileSizeLow;
		const std::wstring prefix = directoryEntry
			? L"D\t" : L"F\t" + std::to_wstring(size) + L"\t";
		entries.push_back(prefix + name);
		if (entries.size() >= 256)
			break;
	} while (FindNextFileW(search, &data));
	const DWORD error = GetLastError();
	FindClose(search);
	if (error != ERROR_NO_MORE_FILES && entries.size() < 256)
		return HRESULT_FROM_WIN32(error);
	std::sort(entries.begin(), entries.end());
	std::wostringstream output;
	output << L"Approved remote folder: /" << relativePath << L"\r\n";
	for (const std::wstring &entry : entries)
		output << entry << L"\r\n";
	if (entries.size() >= 256)
		output << L"... listing limited to 256 entries\r\n";
	*listing = output.str();
	return S_OK;
}
}
