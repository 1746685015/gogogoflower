/*
 * File: remote_files_panel_tests.cpp
 * Purpose: Exercise directory navigation and repainting through the native file panel.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <commctrl.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#include "remote/remote_files_panel.h"

namespace
{
constexpr int LOCAL_LIST = 4109;
constexpr int LOCAL_COMBO = 4117;
constexpr int REMOTE_LIST = 4102;
constexpr int REMOTE_BROWSE = 4100;

bool WaitForRows(remote::RDSRemoteFilesPanel &panel, HWND list, int count)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (std::chrono::steady_clock::now() < deadline)
	{
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
			DispatchMessageW(&message);
		panel.tick();
		if (ListView_GetItemCount(list) == count)
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return false;
}

bool SelectFolder(HWND window, HWND combo, const wchar_t *folder)
{
	const std::wstring label = std::wstring(L"    └ [文件夹] ") + folder;
	const LRESULT index = SendMessageW(combo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(label.c_str()));
	if (index == CB_ERR || SendMessageW(combo, CB_SETCURSEL, index, 0) == CB_ERR)
		return false;
	SendMessageW(window, WM_COMMAND, MAKEWPARAM(LOCAL_COMBO, CBN_SELCHANGE), reinterpret_cast<LPARAM>(combo));
	return true;
}

bool TestPanel(HWND owner, const std::filesystem::path &root)
{
	remote::RDSRemoteFilesPanel panel;
	remote::RDSRemoteFileActions actions{};
	unsigned int requests = 0;
	actions.browse = [&requests](const std::wstring &, std::wstring *) { ++requests; return S_OK; };
	if (!panel.init(owner, L"", L"", std::move(actions), root.wstring()))
	{
		std::cerr << "Could not create the native file panel.\n";
		return false;
	}
	const HWND window = FindWindowExW(owner, nullptr, L"RDSRemoteFilesPanel", nullptr);
	const HWND local = GetDlgItem(window, LOCAL_LIST);
	const HWND remoteList = GetDlgItem(window, REMOTE_LIST);
	const HWND combo = GetDlgItem(window, LOCAL_COMBO);
	if (local == nullptr || !(GetWindowLongPtrW(local, GWL_STYLE) & LVS_OWNERDATA)
		|| !WaitForRows(panel, local, 3) || !SelectFolder(window, combo, L"first") || !SelectFolder(window, combo, L"latest")
		|| !WaitForRows(panel, local, 701))
	{
		std::cerr << "Unexpected directory or navigation state. Rows: " << ListView_GetItemCount(local) << '\n';
		return false;
	}
	wchar_t name[96]{};
	LVITEMW item{};
	item.mask = LVIF_TEXT;
	item.iItem = 700;
	item.pszText = name;
	item.cchTextMax = static_cast<int>(std::size(name));
	if (!ListView_GetItem(local, &item) || std::wcscmp(name, L"2700.dat") != 0)
	{
		std::wcerr << L"Unexpected last virtual row: [" << name << L"]\n";
		return false;
	}
	item.iSubItem = 2;
	if (!ListView_GetItem(local, &item) || std::wcscmp(name, L"4 B") != 0)
	{
		std::wcerr << L"Unexpected virtual size: [" << name << L"]\n";
		return false;
	}
	LVFINDINFOW search{};
	search.flags = LVFI_STRING;
	search.psz = L"2700";
	if (ListView_FindItem(local, -1, &search) != -1)
		return false;
	search.flags = LVFI_PARTIAL;
	if (ListView_FindItem(local, -1, &search) != 700)
		return false;
	search.flags = LVFI_STRING | LVFI_WRAP;
	search.psz = L"2000.DAT";
	if (ListView_FindItem(local, 700, &search) != 0)
		return false;

	panel.setReady(true, true);
	const HWND browse = GetDlgItem(window, REMOTE_BROWSE);
	SendMessageW(window, WM_COMMAND, MAKEWPARAM(REMOTE_BROWSE, BN_CLICKED), reinterpret_cast<LPARAM>(browse));
	if (requests != 1 || IsWindowEnabled(browse))
	{
		std::cerr << "Browse request was not marked pending.\n";
		return false;
	}
	panel.showListing(L"Approved remote folder: /\r\nR\t" + std::wstring(64, L'a') + L"\r\nD\tsub\r\nF\t4\tkind.txt\r\n");
	if (!IsWindowEnabled(browse) || ListView_GetItemCount(remoteList) != 2
		|| (GetWindowLongPtrW(remoteList, GWL_STYLE) & WS_VISIBLE) != 0)
	{
		std::cerr << "Remote listing did not complete on its hidden tab. Rows: " << ListView_GetItemCount(remoteList) << '\n';
		return false;
	}
	// Repeated idle timer ticks must not reapply button captions or repaint the panel.
	SendMessageW(browse, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"idle sentinel"));
	for (int i = 0; i != 40; ++i)
		panel.tick();
	GetWindowTextW(browse, name, static_cast<int>(std::size(name)));
	return std::wcscmp(name, L"idle sentinel") == 0;
}
}

int main()
{
	const auto root = std::filesystem::current_path() / (L"panel-" + std::to_wstring(GetCurrentProcessId()));
	if (!std::filesystem::create_directory(root))
		return 1;
	std::filesystem::create_directory(root / L"empty");
	std::filesystem::create_directory(root / L"first");
	std::filesystem::create_directory(root / L"latest");
	for (int i = 2000; i <= 2700; ++i)
		std::ofstream(root / L"latest" / (std::to_wstring(i) + L".dat"), std::ios::binary) << "test";
	const HWND owner = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 700, 480, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	const bool passed = owner != nullptr && TestPanel(owner, root);
	if (owner != nullptr)
		DestroyWindow(owner);
	std::filesystem::remove_all(root);
	std::cout << (passed ? "PASS" : "FAIL") << " virtual rows, latest directory, hidden tab and idle UI\n";
	return passed ? 0 : 2;
}
