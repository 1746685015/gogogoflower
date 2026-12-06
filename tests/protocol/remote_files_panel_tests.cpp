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
constexpr int REMOTE_COMBO = 4118;
constexpr int REMOTE_LIST = 4102;
constexpr int REMOTE_BROWSE = 4100;
constexpr int DISCONNECT_BTN = 4106;
constexpr int TAB_CONTROL = 4116;
constexpr int UPLOAD_REMOTE_LIST = 4125;
constexpr int TARGET_HINT = 4126;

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
	const HWND tab = GetDlgItem(window, TAB_CONTROL);
	const HWND local = GetDlgItem(window, LOCAL_LIST);
	const HWND remoteList = GetDlgItem(window, REMOTE_LIST);
	const HWND combo = GetDlgItem(window, LOCAL_COMBO);
	if (tab == nullptr || local == nullptr || combo == nullptr
		|| !(GetWindowLongPtrW(local, GWL_STYLE) & LVS_OWNERDATA)
		|| !(GetWindowLongPtrW(local, GWL_STYLE) & WS_CLIPSIBLINGS)
		|| !(GetWindowLongPtrW(combo, GWL_STYLE) & WS_CLIPSIBLINGS)
		|| GetWindow(tab, GW_HWNDNEXT) != nullptr)
	{
		std::cerr << "Invalid tab Z-order or WS_CLIPSIBLINGS style on file panel.\n";
		return false;
	}
	RECT tabRect{};
	RECT comboRect{};
	RECT listRect{};
	RECT overlap{};
	if (!GetWindowRect(tab, &tabRect) || !GetWindowRect(combo, &comboRect) || !GetWindowRect(local, &listRect)
		|| IntersectRect(&overlap, &tabRect, &listRect) != FALSE
		|| IntersectRect(&overlap, &comboRect, &listRect) != FALSE)
	{
		std::cerr << "Tab or combo control overlaps local file list and would cause gray-box overpaint.\n";
		return false;
	}
	if (!WaitForRows(panel, local, 3) || !SelectFolder(window, combo, L"first") || !SelectFolder(window, combo, L"latest")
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

bool TestDirectAllDrivesPanel(HWND owner, const std::filesystem::path &root)
{
	remote::RDSRemoteFilesPanel panel;
	remote::RDSRemoteFileActions actions{};
	std::vector<std::wstring> browsedPaths;
	actions.browse = [&browsedPaths](const std::wstring &path, std::wstring *)
	{
		browsedPaths.push_back(path);
		return S_OK;
	};
	if (!panel.init(owner, L"", L"", std::move(actions), root.wstring()))
		return false;
	const HWND window = FindWindowExW(owner, nullptr, L"RDSRemoteFilesPanel", nullptr);
	const HWND remoteCombo = GetDlgItem(window, REMOTE_COMBO);
	const HWND closeBtn = GetDlgItem(window, DISCONNECT_BTN);
	if (window == nullptr || remoteCombo == nullptr || closeBtn == nullptr)
		return false;
	panel.setRequireHostAuth(false);
	panel.setCloseWindowOnly(true);
	wchar_t closeText[32]{};
	GetWindowTextW(closeBtn, closeText, static_cast<int>(std::size(closeText)));
	if (std::wcscmp(closeText, L"关闭窗口") != 0)
		return false;

	// Direct mode automatically fetches the remote drive list on ready with zero extra clicks.
	panel.setReady(true, true);
	if (browsedPaths.size() != 1 || !browsedPaths[0].empty())
	{
		std::cerr << "Direct mode did not auto-browse remote drives on ready.\n";
		return false;
	}
	const std::wstring scope(64, L'b');
	panel.showListing(L"Approved remote folder: /\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tC\r\nD\tD\r\n");
	// Auto-enters preferred non-system drive D:\ immediately.
	if (browsedPaths.size() != 2 || browsedPaths[1] != L"D")
	{
		std::cerr << "Direct mode did not auto-enter non-system drive D.\n";
		return false;
	}
	panel.showListing(L"Approved remote folder: /D\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tWork\r\nF\t12\tdoc.txt\r\n");
	const LRESULT cIndex = SendMessageW(remoteCombo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
		reinterpret_cast<LPARAM>(L"磁盘 C:\\（免授权直传）"));
	const LRESULT dIndex = SendMessageW(remoteCombo, CB_FINDSTRINGEXACT, static_cast<WPARAM>(-1),
		reinterpret_cast<LPARAM>(L"磁盘 D:\\（免授权直传）"));
	if (cIndex == CB_ERR || dIndex == CB_ERR)
	{
		std::cerr << "Remote combo missing C/D drive labels in all-drives mode.\n";
		return false;
	}
	SendMessageW(remoteCombo, CB_SETCURSEL, cIndex, 0);
	SendMessageW(window, WM_COMMAND, MAKEWPARAM(REMOTE_COMBO, CBN_SELCHANGE), reinterpret_cast<LPARAM>(remoteCombo));
	if (browsedPaths.size() != 3 || browsedPaths[2] != L"C")
	{
		std::cerr << "Selecting C drive from remote combo did not request C.\n";
		return false;
	}
	panel.showListing(L"Approved remote folder: /C\r\nR\t" + scope + L"\r\nM\tDRIVES\r\n");
	return true;
}

bool TestInlineUploadFoldersAndHints(HWND owner, const std::filesystem::path &root)
{
	remote::RDSRemoteFilesPanel panel;
	remote::RDSRemoteFileActions actions{};
	std::vector<std::wstring> browsedPaths;
	actions.browse = [&browsedPaths](const std::wstring &path, std::wstring *)
	{
		browsedPaths.push_back(path);
		return S_OK;
	};
	if (!panel.init(owner, L"", L"", std::move(actions), root.wstring()))
		return false;
	const HWND window = FindWindowExW(owner, nullptr, L"RDSRemoteFilesPanel", nullptr);
	const HWND localList = GetDlgItem(window, LOCAL_LIST);
	const HWND uploadRemoteList = GetDlgItem(window, UPLOAD_REMOTE_LIST);
	const HWND hint = GetDlgItem(window, TARGET_HINT);
	const HWND remoteCombo = GetDlgItem(window, REMOTE_COMBO);
	if (window == nullptr || localList == nullptr || uploadRemoteList == nullptr || hint == nullptr || remoteCombo == nullptr)
		return false;
	if (!(GetWindowLongPtrW(uploadRemoteList, GWL_STYLE) & WS_VISIBLE)
		|| !(GetWindowLongPtrW(uploadRemoteList, GWL_STYLE) & WS_CLIPSIBLINGS))
	{
		std::cerr << "Inline upload remote folder list must be visible with WS_CLIPSIBLINGS on upload tab.\n";
		return false;
	}
	RECT localRect{};
	RECT uploadRect{};
	RECT overlap{};
	if (!GetWindowRect(localList, &localRect) || !GetWindowRect(uploadRemoteList, &uploadRect)
		|| IntersectRect(&overlap, &localRect, &uploadRect) != FALSE)
	{
		std::cerr << "Local file list overlaps inline upload remote folder list.\n";
		return false;
	}

	panel.setRequireHostAuth(false);
	panel.setReady(true, true);
	const std::wstring scope(64, L'c');
	// Single ready drive C:\ only (simulates VM with unready CD-ROM D:\ filtered out).
	panel.showListing(L"Approved remote folder: /\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tC\r\n");
	if (browsedPaths.size() != 2 || browsedPaths[1] != L"C")
		return false;
	panel.showListing(L"Approved remote folder: /C\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tProgram Files\r\nF\t99\tboot.ini\r\n");
	if (ListView_GetItemCount(uploadRemoteList) != 1)
	{
		std::cerr << "Inline upload remote folder list should show folders only.\n";
		return false;
	}
	wchar_t hintText[512]{};
	GetWindowTextW(hint, hintText, static_cast<int>(std::size(hintText)));
	if (std::wstring(hintText).find(L"1 个已就绪磁盘 C:\\") == std::wstring::npos)
	{
		std::cerr << "Missing single-ready-drive explanation in target hint.\n";
		return false;
	}

	// Double-click "Program Files" directly inside inline list without using the dropdown.
	ListView_SetItemState(uploadRemoteList, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
	NMHDR dblClick{};
	dblClick.hwndFrom = uploadRemoteList;
	dblClick.idFrom = UPLOAD_REMOTE_LIST;
	dblClick.code = NM_DBLCLK;
	SendMessageW(window, WM_NOTIFY, UPLOAD_REMOTE_LIST, reinterpret_cast<LPARAM>(&dblClick));
	if (browsedPaths.size() != 3 || browsedPaths[2] != L"C\\Program Files")
	{
		std::cerr << "Double-clicking inline upload folder did not browse into C\\Program Files.\n";
		return false;
	}
	panel.showListing(L"Approved remote folder: /C\\Program Files\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tTencent\r\n");
	GetWindowTextW(hint, hintText, static_cast<int>(std::size(hintText)));
	if (std::wstring(hintText).find(L"管理员") == std::wstring::npos)
	{
		std::cerr << "Missing UAC protected-folder warning in target hint for C:\\Program Files.\n";
		return false;
	}

	// Navigating to virtual "All Drives" root must explain why upload button is disabled.
	SendMessageW(remoteCombo, CB_SETCURSEL, 0, 0);
	SendMessageW(window, WM_COMMAND, MAKEWPARAM(REMOTE_COMBO, CBN_SELCHANGE), reinterpret_cast<LPARAM>(remoteCombo));
	if (browsedPaths.size() != 4 || !browsedPaths[3].empty())
		return false;
	panel.showListing(L"Approved remote folder: /\r\nR\t" + scope + L"\r\nM\tDRIVES\r\nD\tC\r\n");
	GetWindowTextW(hint, hintText, static_cast<int>(std::size(hintText)));
	if (std::wstring(hintText).find(L"暂不可用") == std::wstring::npos)
	{
		std::cerr << "Missing disabled-upload explanation at virtual all-drives root.\n";
		return false;
	}
	return true;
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
	const bool passed = owner != nullptr && TestPanel(owner, root) && TestDirectAllDrivesPanel(owner, root)
		&& TestInlineUploadFoldersAndHints(owner, root);
	if (owner != nullptr)
		DestroyWindow(owner);
	std::filesystem::remove_all(root);
	std::cout << (passed ? "PASS" : "FAIL") << " virtual rows, latest directory, hidden tab, direct all-drives and idle UI\n";
	return passed ? 0 : 2;
}
