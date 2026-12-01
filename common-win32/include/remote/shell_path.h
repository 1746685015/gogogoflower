/*
 * File: shell_path.h
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Convert a shell item to a path on both full and restricted Windows desktops.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SHELL_PATH_H_
#define REMOTE_SHELL_PATH_H_

#include <windows.h>
#include <shlobj.h>

#include <string>

namespace remote
{
bool FileSystemPathFromIdList(PCIDLIST_ABSOLUTE item, std::wstring *path);
bool ChooseFileSystemFolder(HWND owner, const wchar_t *title, std::wstring *path);
}

#endif // REMOTE_SHELL_PATH_H_
