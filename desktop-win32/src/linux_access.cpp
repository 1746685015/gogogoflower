/*
 * File: linux_access.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Launch Windows OpenSSH tools with interactive authentication for headless Linux.
 * SPDX-License-Identifier: MIT
 */

#include <winsock2.h>
#include <ws2tcpip.h>

#include "linux_access.h"

#include <array>
#include <filesystem>
#include <string>

#include "../resources/resource.h"
#include "remote/win32_ui_chrome.h"

namespace
{
std::wstring DialogInput(HWND dialog, int control)
{
	std::array<wchar_t, 254> value{};
	const int units = GetDlgItemTextW(dialog, control, value.data(), static_cast<int>(value.size()));
	return std::wstring(value.data(), static_cast<std::size_t>(units));
}

bool ValidateLinuxTarget(std::wstring *host, const std::wstring &user, bool *ipv6)
{
	if (host->size() >= 2 && host->front() == L'[' && host->back() == L']')
		*host = host->substr(1, host->size() - 2);
	constexpr wchar_t ALPHANUMERIC[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
	if (host->empty() || user.empty() || user.size() > 64 || user.front() == L'-' || user.front() == L'@'
		|| user.find_first_not_of(std::wstring(ALPHANUMERIC) + L"_-.$@") != std::wstring::npos)
	{
		return false;
	}
	if (host->find(L':') != std::wstring::npos)
	{
		IN6_ADDR address{};
		*ipv6 = InetPtonW(AF_INET6, host->c_str(), &address) == 1;
		return *ipv6;
	}
	return host->front() != L'-' && host->front() != L'.'
		&& host->find_first_not_of(std::wstring(ALPHANUMERIC) + L".-_") == std::wstring::npos;
}

std::wstring InstalledOpenSsh(bool sftp)
{
	std::array<wchar_t, MAX_PATH> windows{};
	const UINT length = GetWindowsDirectoryW(windows.data(), static_cast<UINT>(windows.size()));
	if (length == 0 || length >= windows.size())
		return {};
	BOOL wow64 = FALSE;
	IsWow64Process(GetCurrentProcess(), &wow64);
	const std::filesystem::path executable = std::filesystem::path(windows.data())
		/ (wow64 ? L"Sysnative" : L"System32") / L"OpenSSH" / (sftp ? L"sftp.exe" : L"ssh.exe");
	const DWORD attributes = GetFileAttributesW(executable.c_str());
	return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
		? std::wstring() : executable.wstring();
}

void ReportLinuxError(HWND dialog, UINT id, DWORD error)
{
	std::array<wchar_t, 256> buffer{};
	std::array<wchar_t, 64> titleBuffer{};
	const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dialog, GWLP_HINSTANCE));
	const int length = LoadStringW(instance, id, buffer.data(), static_cast<int>(buffer.size()));
	const int titleLength = LoadStringW(instance, IDS_CONFIRM_TITLE, titleBuffer.data(), static_cast<int>(titleBuffer.size()));
	std::wstring message(buffer.data(), static_cast<std::size_t>(length));
	const std::wstring title(titleBuffer.data(), static_cast<std::size_t>(titleLength));
	if (error != ERROR_SUCCESS)
		message += L" " + std::to_wstring(error);
	MessageBoxW(dialog, message.c_str(), title.empty() ? nullptr : title.c_str(), MB_ICONINFORMATION);
}

std::wstring TrimWhitespace(std::wstring value)
{
	const auto isSpace = [](wchar_t character)
	{
		return character == L' ' || character == L'\t' || character == L'\r' || character == L'\n';
	};
	while (!value.empty() && isSpace(value.front()))
		value.erase(value.begin());
	while (!value.empty() && isSpace(value.back()))
		value.pop_back();
	return value;
}

bool StartLinuxConnection(HWND dialog, bool sftp)
{
	std::wstring host = TrimWhitespace(DialogInput(dialog, IDC_LINUX_HOST));
	const std::wstring user = TrimWhitespace(DialogInput(dialog, IDC_LINUX_USER));
	BOOL portValid = FALSE;
	const UINT port = GetDlgItemInt(dialog, IDC_LINUX_PORT, &portValid, FALSE);
	bool ipv6 = false;
	if (!portValid || port == 0 || port > 65535 || !ValidateLinuxTarget(&host, user, &ipv6))
	{
		ReportLinuxError(dialog, IDS_LINUX_TARGET_INVALID, ERROR_SUCCESS);
		return false;
	}
	const auto executable = InstalledOpenSsh(sftp);
	if (executable.empty())
	{
		ReportLinuxError(dialog, IDS_LINUX_OPENSSH_MISSING, ERROR_SUCCESS);
		return false;
	}
	if (sftp && ipv6)
		host = L"[" + host + L"]";
	std::wstring command = L"\"" + executable + L"\"" + (sftp ? L" -P " : L" -p ") + std::to_wstring(port)
		+ (sftp ? L" -o User=" : L" -l ") + user
		+ L" -o StrictHostKeyChecking=ask -o ForwardAgent=no -o ClearAllForwardings=yes -- " + host;
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE,
		nullptr, nullptr, &startup, &process))
	{
		ReportLinuxError(dialog, IDS_LINUX_START_FAILED, GetLastError());
		return false;
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return true;
}

INT_PTR CALLBACK LinuxAccessProcedure(HWND dialog, UINT message, WPARAM word, LPARAM)
{
	if (message == WM_INITDIALOG)
	{
		SendDlgItemMessageW(dialog, IDC_LINUX_HOST, EM_SETLIMITTEXT, 253, 0);
		SendDlgItemMessageW(dialog, IDC_LINUX_USER, EM_SETLIMITTEXT, 64, 0);
		SendDlgItemMessageW(dialog, IDC_LINUX_PORT, EM_SETLIMITTEXT, 5, 0);
		SetDlgItemInt(dialog, IDC_LINUX_PORT, 22, FALSE);
		remote::RDSModernEditColors editColors{};
		editColors.outerBackground = GetSysColor(COLOR_3DFACE);
		editColors.cornerRadiusDip = 4;
		editColors.horizontalPaddingDip = 7;
		for (int control : {IDC_LINUX_HOST, IDC_LINUX_USER, IDC_LINUX_PORT})
			remote::InstallModernEditStyle(GetDlgItem(dialog, control), editColors);
		return TRUE;
	}
	if (message != WM_COMMAND)
		return FALSE;
	const auto command = LOWORD(word);
	if (command == IDCANCEL)
	{
		EndDialog(dialog, IDCANCEL);
		return TRUE;
	}
	if (command == IDOK || command == IDC_LINUX_SFTP)
		StartLinuxConnection(dialog, command == IDC_LINUX_SFTP);
	return TRUE;
}
}

namespace remote
{
void ShowLinuxAccessDialog(HWND owner, HINSTANCE instance)
{
	DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_LINUX_ACCESS), owner, LinuxAccessProcedure, 0);
}
}
