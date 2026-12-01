/*
 * File: desktop_activity.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Show saved devices and connection outcomes without saving credentials.
 * SPDX-License-Identifier: MIT
 */

#include "desktop_activity.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>

#include "../resources/resource.h"
#include "remote/file_transfer_history.h"

namespace
{
constexpr wchar_t ACTIVITY_VALUE[] = L"DeviceActivityV1";
constexpr std::size_t MAXIMUM_FAVORITES = 32;
constexpr std::size_t MAXIMUM_HISTORY = 48;

struct RDSActivityDialog
{
	remote::RDSDesktopActivity *activity = nullptr;
	remote::RDSRecentTarget candidate;
	remote::RDSRecentTarget selected;
};

bool IsDeviceCode(const std::wstring &code)
{
	return (code.size() == 9 && code.front() != L'0' && code.find_first_not_of(L"0123456789") == std::wstring::npos)
		|| (code.size() == 20 && code.find_first_not_of(L"0123456789ABCDEF") == std::wstring::npos);
}

std::wstring FormatActivityDeviceCode(const std::wstring &code)
{
	std::wstring formatted;
	const std::size_t groupSize = code.size() == 9 ? 3 : 4;
	for (std::size_t index = 0; index < code.size(); ++index)
	{
		if (index != 0 && index % groupSize == 0)
			formatted += groupSize == 3 ? L' ' : L'-';
		formatted += code[index];
	}
	return formatted;
}

std::wstring CurrentLocalTime()
{
	SYSTEMTIME time{};
	GetLocalTime(&time);
	std::wostringstream output;
	output << std::setfill(L'0') << std::setw(4) << time.wYear << L'-' << std::setw(2) << time.wMonth
		<< L'-' << std::setw(2) << time.wDay << L' ' << std::setw(2) << time.wHour << L':'
		<< std::setw(2) << time.wMinute << L':' << std::setw(2) << time.wSecond;
	return output.str();
}

std::wstring LoadActivityText(HWND dialog, UINT id)
{
	std::array<wchar_t, 128> buffer{};
	const auto instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dialog, GWLP_HINSTANCE));
	const int units = LoadStringW(instance, id, buffer.data(), static_cast<int>(buffer.size()));
	return std::wstring(buffer.data(), static_cast<std::size_t>(units));
}
}

namespace remote
{
void RDSDesktopActivity::init(const wchar_t *settingsPath)
{
	m_settingsPath = settingsPath;
	std::vector<wchar_t> buffer(8192);
	DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
	if (RegGetValueW(HKEY_CURRENT_USER, settingsPath, ACTIVITY_VALUE, RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes)
		!= ERROR_SUCCESS)
	{
		return;
	}
	std::wistringstream input(buffer.data());
	std::wstring line;
	while (std::getline(input, line))
	{
		if (line.size() < 4 || (line[1] != L'D' && line[1] != L'F'))
			continue;
		const auto codeEnd = line.find(L'\t', 2);
		RDSRecentTarget target{line.substr(2, codeEnd == std::wstring::npos ? codeEnd : codeEnd - 2), line[1] == L'F'};
		if (!IsDeviceCode(target.code))
			continue;
		if (line[0] == L'F' && codeEnd == std::wstring::npos && m_favorites.size() < MAXIMUM_FAVORITES)
			m_favorites.push_back(std::move(target));
		if (line[0] == L'H' && codeEnd != std::wstring::npos && line.size() == codeEnd + 22
			&& line[codeEnd + 2] == L'\t' && line[codeEnd + 1] >= L'0' && line[codeEnd + 1] <= L'3'
			&& m_history.size() < MAXIMUM_HISTORY)
		{
			auto state = static_cast<RDSHistoryState>(line[codeEnd + 1]);
			if (state == RDSHistoryState::ConnectedHistoryState)
				state = RDSHistoryState::EndedHistoryState;
			if (state == RDSHistoryState::ConnectingHistoryState)
				state = RDSHistoryState::FailedHistoryState;
			m_history.push_back({std::move(target), line.substr(codeEnd + 3), state});
		}
	}
}

bool RDSDesktopActivity::save() const
{
	std::wstring output;
	for (const auto &target : m_favorites)
		output += std::wstring(target.files ? L"FF" : L"FD") + target.code + L"\n";
	for (const auto &entry : m_history)
	{
		output += std::wstring(entry.target.files ? L"HF" : L"HD") + entry.target.code
			+ L"\t" + static_cast<wchar_t>(entry.state) + L"\t" + entry.started + L"\n";
	}
	const DWORD bytes = static_cast<DWORD>((output.size() + 1) * sizeof(wchar_t));
	return RegSetKeyValueW(HKEY_CURRENT_USER, m_settingsPath.c_str(), ACTIVITY_VALUE, REG_SZ, output.c_str(), bytes)
		== ERROR_SUCCESS;
}

void RDSDesktopActivity::beginConnection(const RDSRecentTarget &target)
{
	if (!IsDeviceCode(target.code))
		return;
	m_history.insert(m_history.begin(), {target, CurrentLocalTime(), RDSHistoryState::ConnectingHistoryState});
	if (m_history.size() > MAXIMUM_HISTORY)
		m_history.pop_back();
	m_tracking = true;
	save();
}

void RDSDesktopActivity::updateConnection(bool active, bool authenticated, bool everAuthenticated)
{
	if (!m_tracking)
		return;
	auto &entry = m_history.front();
	const auto current = entry.state;
	if (authenticated && active)
		entry.state = RDSHistoryState::ConnectedHistoryState;
	else if (!active || everAuthenticated)
	{
		entry.state = everAuthenticated ? RDSHistoryState::EndedHistoryState : RDSHistoryState::FailedHistoryState;
		m_tracking = false;
	}
	if (entry.state != current)
		save();
}

bool RDSDesktopActivity::pickTarget(HWND owner, HINSTANCE instance, const RDSRecentTarget &current, RDSRecentTarget *selected)
{
	RDSActivityDialog data{this, current, {}};
	if (DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_DESKTOP_ACTIVITY), owner,
		&dialogProcedure, reinterpret_cast<LPARAM>(&data)) != IDOK)
	{
		return false;
	}
	*selected = std::move(data.selected);
	return true;
}

void RDSDesktopActivity::refreshLists(HWND dialog) const
{
	SendDlgItemMessageW(dialog, IDC_FAVORITES, LB_RESETCONTENT, 0, 0);
	SendDlgItemMessageW(dialog, IDC_CONNECTION_HISTORY, LB_RESETCONTENT, 0, 0);
	for (const auto &target : m_favorites)
	{
		const auto item = FormatActivityDeviceCode(target.code) + L"   ["
			+ LoadActivityText(dialog, target.files ? IDS_ACTIVITY_FILES : IDS_ACTIVITY_DESKTOP) + L"]";
		SendDlgItemMessageW(dialog, IDC_FAVORITES, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
	}
	for (const auto &entry : m_history)
	{
		const auto mode = LoadActivityText(dialog, entry.target.files ? IDS_ACTIVITY_FILES : IDS_ACTIVITY_DESKTOP);
		const auto state = LoadActivityText(dialog, IDS_ACTIVITY_CONNECTING + static_cast<wchar_t>(entry.state) - L'0');
		const auto item = entry.started + L"   " + FormatActivityDeviceCode(entry.target.code)
			+ L"   [" + mode + L"]   " + state;
		SendDlgItemMessageW(dialog, IDC_CONNECTION_HISTORY, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
	}
}

INT_PTR CALLBACK RDSDesktopActivity::dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_INITDIALOG)
	{
		auto *data = reinterpret_cast<RDSActivityDialog *>(parameter);
		SetWindowLongPtrW(dialog, DWLP_USER, parameter);
		data->activity->refreshLists(dialog);
		EnableWindow(GetDlgItem(dialog, IDC_SAVE_CURRENT_TARGET), IsDeviceCode(data->candidate.code));
		return TRUE;
	}
	auto *data = reinterpret_cast<RDSActivityDialog *>(GetWindowLongPtrW(dialog, DWLP_USER));
	if (data == nullptr || message != WM_COMMAND)
		return FALSE;
	const int command = LOWORD(word);
	if (command == IDCANCEL)
	{
		EndDialog(dialog, IDCANCEL);
		return TRUE;
	}
	if (command == IDC_OPEN_TRANSFER_HISTORY)
	{
		ShowFileTransferHistory(dialog, reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(dialog, GWLP_HINSTANCE)));
		return TRUE;
	}
	auto &activity = *data->activity;
	const auto favoriteRow = SendDlgItemMessageW(dialog, IDC_FAVORITES, LB_GETCURSEL, 0, 0);
	const auto historyRow = SendDlgItemMessageW(dialog, IDC_CONNECTION_HISTORY, LB_GETCURSEL, 0, 0);
	const bool favorite = favoriteRow >= 0 && static_cast<std::size_t>(favoriteRow) < activity.m_favorites.size();
	const bool historic = historyRow >= 0 && static_cast<std::size_t>(historyRow) < activity.m_history.size();
	const bool doubleClick = HIWORD(word) == LBN_DBLCLK;
	if ((command == IDC_USE_FAVORITE || (command == IDC_FAVORITES && doubleClick)) && favorite)
		data->selected = activity.m_favorites[favoriteRow];
	else if ((command == IDC_USE_HISTORY_TARGET || (command == IDC_CONNECTION_HISTORY && doubleClick)) && historic)
		data->selected = activity.m_history[historyRow].target;
	if (!data->selected.code.empty())
	{
		EndDialog(dialog, IDOK);
		return TRUE;
	}
	auto previous = activity.m_favorites;
	if (command == IDC_REMOVE_FAVORITE && favorite)
	{
		activity.m_favorites.erase(activity.m_favorites.begin() + favoriteRow);
	}
	else if (command == IDC_SAVE_CURRENT_TARGET || (command == IDC_SAVE_HISTORY_TARGET && historic))
	{
		const auto target = command == IDC_SAVE_CURRENT_TARGET ? data->candidate : activity.m_history[historyRow].target;
		if (!IsDeviceCode(target.code))
			return TRUE;
		auto &favorites = activity.m_favorites;
		favorites.erase(std::remove_if(favorites.begin(), favorites.end(), [&](const RDSRecentTarget &saved)
		{
			return saved.code == target.code && saved.files == target.files;
		}), favorites.end());
		favorites.insert(favorites.begin(), target);
		if (favorites.size() > MAXIMUM_FAVORITES)
			favorites.pop_back();
	}
	else
	{
		return FALSE;
	}
	if (!activity.save())
	{
		activity.m_favorites = std::move(previous);
		const auto error = LoadActivityText(dialog, IDS_ACTIVITY_SAVE_FAILED);
		const auto title = LoadActivityText(dialog, IDS_CONFIRM_TITLE);
		MessageBoxW(dialog, error.c_str(), title.empty() ? nullptr : title.c_str(), MB_OK | MB_ICONWARNING);
	}
	activity.refreshLists(dialog);
	return TRUE;
}
}
