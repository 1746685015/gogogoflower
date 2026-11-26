/*
 * File: file_transfer_history.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Persist and display completed transfer attempts across sessions.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_FILE_TRANSFER_HISTORY_H_
#define REMOTE_FILE_TRANSFER_HISTORY_H_

#include <windows.h>

#include <vector>

#include "remote/managed_files.h"

namespace remote
{
constexpr wchar_t FILE_HISTORY_SETTINGS_PATH[] = L"Software\\RemoteDesktopCourseProject\\FileTransferHistory";
constexpr std::size_t MAXIMUM_FILE_HISTORY_RECORDS = 200;

struct RDSFileTransferRecord
{
	FILETIME endedAt{};
	std::wstring deviceCode;
	std::wstring name;
	std::uint64_t confirmedBytes = 0;
	std::uint64_t totalBytes = 0;
	bool upload = false;
	bool directory = false;
	bool completed = false;
};

bool AppendFileTransferRecord(const std::wstring &deviceCode, const RDSFileJob &job,
	const RDSFileProgress &progress, const wchar_t *settingsPath = FILE_HISTORY_SETTINGS_PATH);
bool LoadFileTransferHistory(std::vector<RDSFileTransferRecord> *records,
	const wchar_t *settingsPath = FILE_HISTORY_SETTINGS_PATH);
void ShowFileTransferHistory(HWND owner, HINSTANCE instance);
}

#endif // REMOTE_FILE_TRANSFER_HISTORY_H_
