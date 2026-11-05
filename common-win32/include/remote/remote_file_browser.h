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
HRESULT BuildRemoteDirectoryListing(
	const std::wstring &directory,
	const std::wstring &relativePath,
	std::wstring *listing);
}

#endif // REMOTE_REMOTE_FILE_BROWSER_H_
