/*
 * File: task_audit.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Implement bounded JSON-lines task auditing without command or file contents.
 * SPDX-License-Identifier: MIT
 */

#include "remote/task_audit.h"

#include <windows.h>

#include <array>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>

namespace
{
std::mutex g_auditMutex;

std::wstring SessionText(const remote::RDSRelaySessionId &sessionId)
{
	std::wostringstream text;
	text << std::hex << std::setfill(L'0');
	for (std::size_t index = 0; index < 4; ++index)
		text << std::setw(2) << static_cast<unsigned int>(sessionId[index]);
	return text.str();
}

bool WideToUtf8(const std::wstring &value, std::string *utf8)
{
	if (utf8 == nullptr
		|| value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return false;
	utf8->clear();
	if (value.empty())
		return true;
	const int requiredSize = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (requiredSize <= 0)
		return false;
	utf8->resize(static_cast<std::size_t>(requiredSize));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		utf8->data(),
		requiredSize,
		nullptr,
		nullptr) == requiredSize;
}
}

namespace remote
{
std::wstring TaskAuditLogPath()
{
	std::array<wchar_t, 32768> localApplicationData = {};
	const DWORD length = GetEnvironmentVariableW(
		L"LOCALAPPDATA",
		localApplicationData.data(),
		static_cast<DWORD>(localApplicationData.size()));
	if (length == 0 || length >= localApplicationData.size())
		return std::wstring();
	const std::wstring directory = std::wstring(localApplicationData.data())
		+ L"\\RemoteDesktopCourseProject";
	if (!CreateDirectoryW(directory.c_str(), nullptr)
		&& GetLastError() != ERROR_ALREADY_EXISTS)
		return std::wstring();
	return directory + L"\\task-audit.jsonl";
}

HRESULT AppendTaskAuditRecord(
	const std::wstring &role,
	const std::wstring &eventName,
	const RDSRelaySessionId &sessionId,
	std::uint64_t requestId,
	const std::wstring &resultName)
{
	if (role.empty() || eventName.empty() || requestId == 0 || resultName.empty())
		return E_INVALIDARG;
	const std::wstring path = TaskAuditLogPath();
	if (path.empty())
		return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);

	SYSTEMTIME time = {};
	GetSystemTime(&time);
	std::wostringstream record;
	record << L"{\"utc\":\""
		<< std::setfill(L'0') << std::setw(4) << time.wYear << L"-"
		<< std::setw(2) << time.wMonth << L"-"
		<< std::setw(2) << time.wDay << L"T"
		<< std::setw(2) << time.wHour << L":"
		<< std::setw(2) << time.wMinute << L":"
		<< std::setw(2) << time.wSecond << L"Z\",\"role\":\""
		<< role << L"\",\"event\":\"" << eventName
		<< L"\",\"session\":\"" << SessionText(sessionId)
		<< L"\",\"request_id\":" << requestId
		<< L",\"result\":\"" << resultName << L"\"}\r\n";
	std::string utf8;
	if (!WideToUtf8(record.str(), &utf8))
		return HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION);

	std::lock_guard<std::mutex> lock(g_auditMutex);
	HANDLE file = CreateFileW(
		path.c_str(),
		FILE_APPEND_DATA,
		FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr,
		OPEN_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	DWORD bytesWritten = 0;
	const BOOL written = WriteFile(
		file,
		utf8.data(),
		static_cast<DWORD>(utf8.size()),
		&bytesWritten,
		nullptr);
	const DWORD error = written ? ERROR_SUCCESS : GetLastError();
	CloseHandle(file);
	if (!written || bytesWritten != utf8.size())
		return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_WRITE_FAULT : error);
	return S_OK;
}
}
