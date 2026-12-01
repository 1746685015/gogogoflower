/*
 * File: file_transfer_history.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Keep a bounded, local history of remote file transfer results.
 * SPDX-License-Identifier: MIT
 */

#include "remote/file_transfer_history.h"

#include <commctrl.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <functional>
#include <sstream>
#include <utility>

#include "remote/remote_files_panel_ids.h"

namespace
{
constexpr std::size_t RECORD_ID_UNITS = 54;
constexpr std::size_t MAXIMUM_DEVICE_CODE_UNITS = 32;
constexpr std::size_t MAXIMUM_FILE_NAME_UNITS = 255;
constexpr unsigned UPLOAD_FLAG = 1;
constexpr unsigned DIRECTORY_FLAG = 2;
constexpr unsigned COMPLETED_FLAG = 4;

bool IsRecordText(const std::wstring &value, std::size_t maxUnits)
{
	return !value.empty() && value.size() <= maxUnits
		&& value.find_first_of(L"\r\n\t") == std::wstring::npos && value.find(L'\0') == std::wstring::npos;
}

std::wstring NewRecordId(std::uint64_t ticks)
{
	GUID id{};
	wchar_t guid[39]{};
	if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, guid, static_cast<int>(std::size(guid))) == 0)
		return {};
	wchar_t name[RECORD_ID_UNITS + 1]{};
	swprintf_s(name, L"%016llX%ls", static_cast<unsigned long long>(ticks), guid);
	return name;
}

bool ListRecordIds(HKEY key, std::vector<std::wstring> *ids)
{
	for (DWORD index = 0; ; ++index)
	{
		wchar_t name[RECORD_ID_UNITS + 1]{};
		DWORD units = static_cast<DWORD>(std::size(name));
		const LSTATUS result = RegEnumValueW(key, index, name, &units, nullptr, nullptr, nullptr, nullptr);
		if (result == ERROR_NO_MORE_ITEMS)
			break;
		if (result == ERROR_MORE_DATA)
			continue;
		if (result != ERROR_SUCCESS)
			return false;
		if (units == RECORD_ID_UNITS && name[16] == L'{' && name[RECORD_ID_UNITS - 1] == L'}')
			ids->emplace_back(name, units);
	}
	std::sort(ids->begin(), ids->end(), std::greater<>());
	ids->erase(std::unique(ids->begin(), ids->end()), ids->end());
	return true;
}

bool ReadRecord(HKEY key, const std::wstring &id, remote::RDSFileTransferRecord *record)
{
	std::array<wchar_t, 384> storage{};
	DWORD bytes = static_cast<DWORD>(storage.size() * sizeof(wchar_t));
	if (RegGetValueW(key, nullptr, id.c_str(), RRF_RT_REG_SZ, nullptr, storage.data(), &bytes) != ERROR_SUCCESS)
		return false;
	std::wistringstream value(storage.data());
	unsigned version = 0;
	unsigned flags = 0;
	std::uint64_t ticks = 0;
	if (!(value >> version >> flags >> ticks >> record->confirmedBytes >> record->totalBytes)
		|| version != 1 || flags > (UPLOAD_FLAG | DIRECTORY_FLAG | COMPLETED_FLAG) || value.get() != L'\n'
		|| !std::getline(value, record->deviceCode) || !std::getline(value, record->name) || !value.eof()
		|| !IsRecordText(record->deviceCode, MAXIMUM_DEVICE_CODE_UNITS) || !IsRecordText(record->name, MAXIMUM_FILE_NAME_UNITS))
	{
		return false;
	}
	record->endedAt = {static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
	record->upload = (flags & UPLOAD_FLAG) != 0;
	record->directory = (flags & DIRECTORY_FLAG) != 0;
	record->completed = (flags & COMPLETED_FLAG) != 0;
	SYSTEMTIME time{};
	return FileTimeToSystemTime(&record->endedAt, &time) != FALSE;
}

std::wstring HistoryText(HWND dialog, UINT id)
{
	wchar_t buffer[128]{};
	const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dialog, GWLP_HINSTANCE));
	const int length = LoadStringW(instance, id, buffer, static_cast<int>(std::size(buffer)));
	return std::wstring(buffer, static_cast<std::size_t>(length));
}

std::wstring LocalTimeText(const FILETIME &timestamp)
{
	SYSTEMTIME utc{};
	SYSTEMTIME local{};
	if (!FileTimeToSystemTime(&timestamp, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
		return {};
	wchar_t text[24]{};
	swprintf_s(text, L"%04u-%02u-%02u %02u:%02u:%02u",
		local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond);
	return text;
}

void FillHistoryDialog(HWND dialog)
{
	const HWND list = GetDlgItem(dialog, IDC_FILE_HISTORY_LIST);
	ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
	constexpr std::array<UINT, 6> COLUMNS{IDS_FILE_HISTORY_TIME, IDS_FILE_HISTORY_DEVICE, IDS_FILES_DIRECTION,
		IDS_FILES_NAME_COLUMN, IDS_FILE_HISTORY_RESULT, IDS_FILE_HISTORY_BYTES};
	constexpr std::array<int, 6> WIDTHS{88, 82, 40, 160, 55, 105};
	for (int index = 0; index < static_cast<int>(COLUMNS.size()); ++index)
	{
		RECT width{0, 0, WIDTHS[index], 0};
		MapDialogRect(dialog, &width);
		auto title = HistoryText(dialog, COLUMNS[index]);
		LVCOLUMNW column{};
		column.mask = LVCF_TEXT | LVCF_WIDTH;
		column.pszText = title.data();
		column.cx = width.right;
		ListView_InsertColumn(list, index, &column);
	}
	std::vector<remote::RDSFileTransferRecord> records;
	const bool loaded = remote::LoadFileTransferHistory(&records);
	if (!loaded || records.empty())
	{
		SetDlgItemTextW(dialog, IDC_FILE_HISTORY_STATUS,
			HistoryText(dialog, loaded ? IDS_FILE_HISTORY_EMPTY : IDS_FILE_HISTORY_READ_FAILED).c_str());
	}
	for (const auto &record : records)
	{
		auto name = record.name;
		if (record.directory)
			name += L" [" + HistoryText(dialog, IDS_FILES_DIRECTORY) + L"]";
		std::array<std::wstring, COLUMNS.size()> fields{
			LocalTimeText(record.endedAt), record.deviceCode, HistoryText(dialog, record.upload ? IDS_FILES_UPLOAD : IDS_FILES_RECEIVE),
			std::move(name), HistoryText(dialog, record.completed ? IDS_FILES_QUEUE_COMPLETED : IDS_FILE_HISTORY_FAILED),
			std::to_wstring(record.confirmedBytes) + L" / " + std::to_wstring(record.totalBytes)};
		LVITEMW item{};
		item.mask = LVIF_TEXT;
		item.iItem = ListView_GetItemCount(list);
		item.pszText = fields.front().data();
		const int row = ListView_InsertItem(list, &item);
		for (int column = 1; row >= 0 && column < static_cast<int>(fields.size()); ++column)
			ListView_SetItemText(list, row, column, fields[column].data());
	}
}

INT_PTR CALLBACK HistoryDialog(HWND dialog, UINT message, WPARAM word, LPARAM)
{
	if (message == WM_INITDIALOG)
	{
		FillHistoryDialog(dialog);
		return TRUE;
	}
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(word) == IDCANCEL))
	{
		EndDialog(dialog, IDCANCEL);
		return TRUE;
	}
	return FALSE;
}
}

namespace remote
{
bool AppendFileTransferRecord(const std::wstring &deviceCode, const RDSFileJob &job,
	const RDSFileProgress &progress, const wchar_t *settingsPath)
{
	const bool complete = progress.state == RDSFileProgressState::CompletedFileProgressState;
	const auto delimiter = job.source.find_last_of(L"\\/");
	const auto name = job.source.substr(delimiter == std::wstring::npos ? 0 : delimiter + 1);
	if ((!complete && progress.state != RDSFileProgressState::FailedFileProgressState)
		|| !IsRecordText(deviceCode, MAXIMUM_DEVICE_CODE_UNITS) || !IsRecordText(name, MAXIMUM_FILE_NAME_UNITS))
	{
		return false;
	}
	FILETIME now{};
	using PreciseFileTimeFn = VOID(WINAPI *)(LPFILETIME);
	const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
	const auto preciseTime = kernel32 != nullptr
		? reinterpret_cast<PreciseFileTimeFn>(GetProcAddress(kernel32, "GetSystemTimePreciseAsFileTime"))
		: nullptr;
	if (preciseTime != nullptr)
		preciseTime(&now);
	else
		GetSystemTimeAsFileTime(&now);
	const auto ticks = (static_cast<std::uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
	const auto id = NewRecordId(ticks);
	if (id.empty())
		return false;

	const unsigned flags = (job.upload ? UPLOAD_FLAG : 0) | (job.directory ? DIRECTORY_FLAG : 0)
		| (complete ? COMPLETED_FLAG : 0);
	std::wostringstream value;
	value << 1 << L' ' << flags << L' ' << ticks << L' ' << progress.confirmedBytes << L' ' << progress.totalBytes
		<< L'\n' << deviceCode << L'\n' << name;
	const auto data = value.str();
	HKEY key = nullptr;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, settingsPath, 0, nullptr, REG_OPTION_NON_VOLATILE,
		KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
	{
		return false;
	}
	// Independent values avoid losing entries when two application processes finish at the same time.
	const bool saved = RegSetValueExW(key, id.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE *>(data.c_str()),
		static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
	std::vector<std::wstring> ids;
	if (saved && ListRecordIds(key, &ids))
	{
		for (std::size_t index = MAXIMUM_FILE_HISTORY_RECORDS; index < ids.size(); ++index)
			RegDeleteValueW(key, ids[index].c_str());
	}
	RegCloseKey(key);
	return saved;
}

bool LoadFileTransferHistory(std::vector<RDSFileTransferRecord> *records, const wchar_t *settingsPath)
{
	if (records == nullptr)
		return false;
	records->clear();
	HKEY key = nullptr;
	const LSTATUS result = RegOpenKeyExW(HKEY_CURRENT_USER, settingsPath, 0, KEY_QUERY_VALUE, &key);
	if (result == ERROR_FILE_NOT_FOUND)
		return true;
	if (result != ERROR_SUCCESS)
		return false;
	std::vector<std::wstring> ids;
	const bool listed = ListRecordIds(key, &ids);
	if (listed)
	{
		for (const auto &id : ids)
		{
			RDSFileTransferRecord record{};
			if (ReadRecord(key, id, &record))
				records->push_back(std::move(record));
			if (records->size() == MAXIMUM_FILE_HISTORY_RECORDS)
				break;
		}
	}
	RegCloseKey(key);
	return listed;
}

void ShowFileTransferHistory(HWND owner, HINSTANCE instance)
{
	INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
	if (InitCommonControlsEx(&controls))
		DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_FILE_TRANSFER_HISTORY), owner, HistoryDialog, 0);
}
}
