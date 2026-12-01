/*
 * File: system_image_backup.h
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Start a locally approved Windows system image backup.
 * SPDX-License-Identifier: MIT
 */

#ifndef DESKTOP_WIN32_SYSTEM_IMAGE_BACKUP_H_
#define DESKTOP_WIN32_SYSTEM_IMAGE_BACKUP_H_

#include <windows.h>

#include <string>

namespace remote
{
HRESULT ResolveSystemImageStorage(const std::wstring &selected, std::wstring *destination);
HRESULT StartSystemImageBackup(const std::wstring &destination, HANDLE *process, std::wstring *backupTarget);
}

#endif // DESKTOP_WIN32_SYSTEM_IMAGE_BACKUP_H_
