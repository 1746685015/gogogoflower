/*
 * File: remote_file_browser.h
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Define safe, root-confined remote directory browsing helpers.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_REMOTE_FILE_BROWSER_H_
#define REMOTE_REMOTE_FILE_BROWSER_H_

#include <windows.h>

#include <functional>
#include <string>

namespace remote
{
bool IsSafeRemoteRelativePath(
	const std::wstring &relativePath,
	bool allowEmpty);
bool CanonicalRemoteRoot(
	const std::wstring &path,
	std::wstring *root);
bool ResolveRemotePath(
	const std::wstring &root,
	const std::wstring &relativePath,
	bool allowEmpty,
	std::wstring *resolved);
bool HasSafePathComponents(const std::wstring &path, bool allowMissingLeaf);
bool IsSystemDrivePath(const std::wstring &path);
bool IsSystemDriveRelativePath(const std::wstring &relativePath);
std::wstring FileDirectoryScope(const std::wstring &root);
bool IsFileDirectoryScope(const std::wstring &value);
constexpr wchar_t MANAGED_FILE_LIST_PREFIX[] = L"RDS2\n";
constexpr wchar_t MANAGED_FILE_LIST_DIRECT_PREFIX[] = L"RDS3\n";
constexpr wchar_t MANAGED_FILE_PULL_PREFIX[] = L"RDS2\n";
constexpr wchar_t REMOTE_ALL_DRIVES_ROOT[] = L"::RDS_ALL_DRIVES::";
HRESULT BuildRemoteDirectoryListing(
	const std::wstring &directory,
	const std::wstring &relativePath,
	std::wstring *listing,
	const std::function<bool()> &cancelled = {});
HRESULT BuildRemoteDirectoryPage(const std::wstring &directory, const std::wstring &relativePath,
	const std::wstring &after, std::wstring *listing, const std::function<bool()> &cancelled = {});
HRESULT BuildRemoteDriveList(
	const std::wstring &after,
	std::wstring *listing,
	const std::function<bool()> &cancelled = {});
}

#endif // REMOTE_REMOTE_FILE_BROWSER_H_
