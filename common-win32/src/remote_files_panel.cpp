/*
 * File: remote_files_panel.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Browse two directories and run resumable file-only transfer jobs.
 * SPDX-License-Identifier: MIT
 */

#include "remote/remote_files_panel.h"

#include <commctrl.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <filesystem>
#include <string_view>
#include <utility>

#include "remote/dialog_owner.h"
#include "remote/file_transfer.h"
#include "remote/file_transfer_history.h"
#include "remote/process_privilege.h"
#include "remote/remote_file_browser.h"
#include "remote/remote_files_panel_ids.h"

namespace
{
constexpr wchar_t FILE_PANEL_WINDOW_CLASS[] = L"RDSRemoteFilesPanel";
constexpr std::wstring_view LISTING_HEADER = L"Approved remote folder: /";
constexpr std::wstring_view LISTING_LIMIT = L"... listing limited to 256 entries";
constexpr std::wstring_view LINE_END = L"\r\n";
constexpr std::size_t MAXIMUM_LIST_ENTRIES = 256;
constexpr int REMOTE_REFRESH_ID = 4100;
constexpr int REMOTE_UP_ID = 4101;
constexpr int REMOTE_LIST_ID = 4102;
constexpr int DOWNLOAD_ID = 4103;
constexpr int UPLOAD_ID = 4104;
constexpr int PAUSE_ID = 4105;
constexpr int DISCONNECT_ID = 4106;
constexpr int LOCAL_FOLDER_ID = 4107;
constexpr int LOCAL_UP_ID = 4108;
constexpr int LOCAL_LIST_ID = 4109;
constexpr int RESUME_ID = 4110;
constexpr int REMOVE_ID = 4111;
constexpr int QUEUE_LIST_ID = 4112;
constexpr int DETAILS_ID = 4113;
constexpr int NEXT_PAGE_ID = 4114;
constexpr int HISTORY_ID = 4115;
constexpr UINT SHELL_COPY_GLOBAL_DATA_MESSAGE = 0x0049;

std::wstring KnownFolder(const KNOWNFOLDERID &id)
{
	PWSTR value = nullptr;
	if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &value)))
		return {};
	const std::wstring result(value);
	CoTaskMemFree(value);
	return result;
}

std::wstring ChildPath(const std::wstring &directory, const std::wstring &name)
{
	return (std::filesystem::path(directory) / name).wstring();
}

INT_PTR CALLBACK ReviewDroppedPaths(HWND dialog, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_INITDIALOG)
	{
		const auto *preview = reinterpret_cast<const wchar_t *>(parameter);
		const HWND paths = GetDlgItem(dialog, IDC_FILES_DROP_REVIEW_PATHS);
		if (!SetWindowTextW(paths, preview)
			|| static_cast<std::size_t>(GetWindowTextLengthW(paths)) != std::wcslen(preview))
		{
			EndDialog(dialog, IDCANCEL);
		}
		return TRUE;
	}
	if (message == WM_COMMAND && (LOWORD(word) == IDOK || LOWORD(word) == IDCANCEL))
	{
		EndDialog(dialog, LOWORD(word));
		return TRUE;
	}
	return FALSE;
}
}

namespace remote
{
RDSRemoteFilesPanel::~RDSRemoteFilesPanel()
{
	if (m_window != nullptr)
		DestroyWindow(m_window);
}

bool RDSRemoteFilesPanel::init(HWND parent, const std::wstring &queueKey,
	const std::wstring &peerCode, RDSRemoteFileActions actions)
{
	if (parent == nullptr || m_window != nullptr)
		return false;
	m_instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
	m_actions = std::move(actions);
	INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
	if (!InitCommonControlsEx(&controls))
		return false;
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = &windowProcedure;
	windowClass.hInstance = m_instance;
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	windowClass.lpszClassName = FILE_PANEL_WINDOW_CLASS;
	if (!RegisterClassW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return false;

	const HDC context = GetDC(parent);
	if (context != nullptr)
	{
		m_dpi = GetDeviceCaps(context, LOGPIXELSY);
		ReleaseDC(parent, context);
	}
	if (CreateWindowExW(WS_EX_CONTROLPARENT, FILE_PANEL_WINDOW_CLASS, nullptr,
		WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS, 0, 0, 0, 0,
		parent, nullptr, m_instance, this) == nullptr)
	{
		return false;
	}
	DragAcceptFiles(m_window, TRUE);
	bool elevated = false;
	m_elevatedDropReview = QueryProcessElevation(&elevated) != ERROR_SUCCESS || elevated;
	if (m_elevatedDropReview)
	{
		const HWND root = GetAncestor(m_window, GA_ROOT);
		DragAcceptFiles(root, TRUE);
		for (const HWND receiver : {m_window, root})
		{
			for (const UINT message : std::array<UINT, 3>{WM_DROPFILES, WM_COPYDATA, SHELL_COPY_GLOBAL_DATA_MESSAGE})
				ChangeWindowMessageFilterEx(receiver, message, MSGFLT_ALLOW, nullptr);
		}
	}
	m_peerCode = peerCode;
	std::vector<RDSStoredFileJob> jobs;
	m_canSaveQueue = m_store.open(queueKey) && m_store.load(&jobs);
	for (auto &entry : jobs)
	{
		RDSFileProgress progress{};
		if (entry.failed)
			progress.state = RDSFileProgressState::FailedFileProgressState;
		m_queue.push_back({std::move(entry.job), std::move(progress)});
	}
	updateQueueList();
	const auto localFolder = KnownFolder(FOLDERID_Downloads);
	if (!localFolder.empty() && HasSafePathComponents(localFolder, false))
		refreshLocal(localFolder);
	resize();
	return true;
}

void RDSRemoteFilesPanel::resize()
{
	if (m_window == nullptr)
		return;
	RECT bounds{};
	GetClientRect(GetParent(m_window), &bounds);
	MoveWindow(m_window, 0, 0, bounds.right, bounds.bottom, TRUE);
}

LRESULT CALLBACK RDSRemoteFilesPanel::windowProcedure(HWND window, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(parameter);
		auto *panel = static_cast<RDSRemoteFilesPanel *>(creation->lpCreateParams);
		panel->m_window = window;
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel));
	}
	auto *panel = reinterpret_cast<RDSRemoteFilesPanel *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (panel == nullptr)
		return DefWindowProcW(window, message, word, parameter);
	if (message == WM_NCDESTROY)
	{
		SetWindowLongPtrW(window, GWLP_USERDATA, 0);
		panel->m_window = nullptr;
		return DefWindowProcW(window, message, word, parameter);
	}
	return panel->handleMessage(message, word, parameter);
}

LRESULT RDSRemoteFilesPanel::handleMessage(UINT message, WPARAM word, LPARAM parameter)
{
	switch (message)
	{
	case WM_CREATE:
		return createControls() ? 0 : -1;
	case WM_SIZE:
		layout(LOWORD(parameter), HIWORD(parameter));
		return 0;
	case WM_MOUSEMOVE:
		if (!m_dragJobs.empty())
		{
			const auto &target = m_dragJobs.front().upload ? m_remote : m_local;
			const POINT point{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)};
			std::wstring directory;
			int folderRow = -1;
			const bool allowed = canDrop() && dropDirectory(target, point, &directory, &folderRow);
			highlightDropTarget(target.list, folderRow);
			SetCursor(LoadCursorW(nullptr, allowed ? IDC_HAND : IDC_NO));
		}
		return 0;
	case WM_LBUTTONUP:
		acceptDrop(POINT{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)});
		return 0;
	case WM_CAPTURECHANGED:
		m_dragJobs.clear();
		highlightDropTarget(nullptr, -1);
		return 0;
	case WM_CANCELMODE:
		endDrag();
		break;
	case WM_DROPFILES:
		handleShellDrop(m_window, reinterpret_cast<HDROP>(word));
		return 0;
	case WM_CTLCOLORSTATIC:
	{
		const auto context = reinterpret_cast<HDC>(word);
		SetTextColor(context, GetSysColor(COLOR_WINDOWTEXT));
		SetBkColor(context, GetSysColor(COLOR_WINDOW));
		return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
	}
	case WM_COMMAND:
		switch (LOWORD(word))
		{
		case REMOTE_REFRESH_ID: browse(m_remote.directory); break;
		case REMOTE_UP_ID: browseUp(m_remote); break;
		case NEXT_PAGE_ID:
			if (!m_nextCursor.empty())
				browsePage(m_remote.directory, m_nextCursor, false);
			break;
		case LOCAL_FOLDER_ID: chooseLocalFolder(); break;
		case LOCAL_UP_ID: browseUp(m_local); break;
		case DOWNLOAD_ID: enqueueSelected(false); break;
		case UPLOAD_ID: enqueueSelected(true); break;
		case RESUME_ID: resumeQueue(true); break;
		case PAUSE_ID: pauseQueue(); break;
		case REMOVE_ID: removeSelectedJob(); break;
		case DETAILS_ID:
			if (m_actions.details)
				m_actions.details();
			break;
		case HISTORY_ID: ShowFileTransferHistory(GetAncestor(m_window, GA_ROOT), m_instance); break;
		case DISCONNECT_ID:
			if (m_actions.disconnect)
				m_actions.disconnect();
			break;
		default:
			break;
		}
		return 0;
	case WM_NOTIFY:
	{
		const auto *notification = reinterpret_cast<const NMHDR *>(parameter);
		if (notification->code == LVN_ITEMCHANGED)
			updateControls();
		auto *pane = notification->hwndFrom == m_local.list ? &m_local
			: (notification->hwndFrom == m_remote.list ? &m_remote : nullptr);
		if (pane == nullptr)
			return 0;
		if (notification->code == LVN_BEGINDRAG)
		{
			beginDrag(pane == &m_local);
		}
		else if (notification->code == NM_DBLCLK)
		{
			openSelectedFolder(*pane);
		}
		else if (notification->code == LVN_KEYDOWN)
		{
			const auto key = reinterpret_cast<const NMLVKEYDOWN *>(parameter)->wVKey;
			if (key == VK_RETURN)
				openSelectedFolder(*pane);
			else if (key == VK_ESCAPE && !m_dragJobs.empty())
				endDrag();
		}
		return 0;
	}
	default:
		break;
	}
	return DefWindowProcW(m_window, message, word, parameter);
}

HWND RDSRemoteFilesPanel::createControl(const wchar_t *type, UINT resource, DWORD style, int identifier)
{
	const std::wstring label = resource != 0 ? text(resource) : std::wstring();
	const HWND control = CreateWindowExW(0, type, label.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
		m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(identifier)), m_instance, nullptr);
	if (control != nullptr)
		SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
	return control;
}

bool RDSRemoteFilesPanel::addColumns(HWND list, const std::vector<UINT> &headers)
{
	ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
	for (std::size_t index = 0; index < headers.size(); ++index)
	{
		std::wstring title = text(headers[index]);
		LVCOLUMNW column{};
		column.mask = LVCF_TEXT;
		column.pszText = title.data();
		if (ListView_InsertColumn(list, static_cast<int>(index), &column) == -1)
			return false;
	}
	return true;
}

bool RDSRemoteFilesPanel::createControls()
{
	constexpr DWORD BUTTON_STYLE = WS_TABSTOP;
	constexpr DWORD PATH_STYLE = SS_LEFTNOWORDWRAP | SS_NOPREFIX | SS_PATHELLIPSIS;
	constexpr DWORD LIST_STYLE = WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS;
	m_local.title = createControl(L"Static", IDS_FILES_LOCAL_TITLE, SS_NOPREFIX, 0);
	m_local.choose = createControl(L"Button", IDS_FILES_LOCAL_CHOOSE, BUTTON_STYLE, LOCAL_FOLDER_ID);
	m_local.up = createControl(L"Button", IDS_FILES_UP, BUTTON_STYLE, LOCAL_UP_ID);
	m_local.path = createControl(L"Static", IDS_FILES_LOCAL_NO_FOLDER, PATH_STYLE, 0);
	m_local.list = createControl(WC_LISTVIEWW, 0, LIST_STYLE, LOCAL_LIST_ID);
	m_remote.title = createControl(L"Static", IDS_FILES_REMOTE_TITLE, SS_NOPREFIX, 0);
	m_remote.choose = createControl(L"Button", IDS_FILES_BROWSE, BUTTON_STYLE, REMOTE_REFRESH_ID);
	m_remote.up = createControl(L"Button", IDS_FILES_UP, BUTTON_STYLE, REMOTE_UP_ID);
	m_remote.path = createControl(L"Static", IDS_FILES_NO_FOLDER, PATH_STYLE, 0);
	m_remote.list = createControl(WC_LISTVIEWW, 0, LIST_STYLE, REMOTE_LIST_ID);
	m_nextPage = createControl(L"Button", IDS_FILES_NEXT_PAGE, BUTTON_STYLE, NEXT_PAGE_ID);
	m_sendButton = createControl(L"Button", IDS_FILES_SEND, BUTTON_STYLE, UPLOAD_ID);
	m_downloadButton = createControl(L"Button", IDS_FILES_DOWNLOAD, BUTTON_STYLE, DOWNLOAD_ID);
	m_queueTitle = createControl(L"Static", IDS_FILES_QUEUE, SS_NOPREFIX, 0);
	m_queueList = createControl(WC_LISTVIEWW, 0, LIST_STYLE | LVS_SINGLESEL, QUEUE_LIST_ID);
	m_resumeButton = createControl(L"Button", IDS_FILES_RESUME, BUTTON_STYLE, RESUME_ID);
	m_cancelButton = createControl(L"Button", IDS_FILES_CANCEL, BUTTON_STYLE, PAUSE_ID);
	m_removeButton = createControl(L"Button", IDS_FILES_REMOVE, BUTTON_STYLE, REMOVE_ID);
	m_detailsButton = createControl(L"Button", IDS_FILES_DETAILS, BUTTON_STYLE, DETAILS_ID);
	m_historyButton = createControl(L"Button", IDS_FILES_HISTORY, BUTTON_STYLE, HISTORY_ID);
	m_disconnectButton = createControl(L"Button", IDS_FILES_DISCONNECT, BUTTON_STYLE, DISCONNECT_ID);
	m_statusLabel = createControl(L"Edit", IDS_FILES_CONNECTING,
		WS_TABSTOP | WS_VSCROLL | ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL, 0);
	for (HWND control : {m_local.title, m_local.choose, m_local.up, m_local.path, m_local.list, m_remote.title,
		m_remote.choose, m_remote.up, m_remote.path, m_remote.list, m_sendButton, m_downloadButton, m_queueTitle,
		m_queueList, m_resumeButton, m_cancelButton, m_removeButton, m_detailsButton, m_historyButton,
		m_disconnectButton, m_statusLabel, m_nextPage})
	{
		if (control == nullptr)
			return false;
	}
	const std::vector<UINT> fileHeaders{IDS_FILES_NAME_COLUMN, IDS_FILES_TYPE_COLUMN, IDS_FILES_SIZE_COLUMN};
	return addColumns(m_local.list, fileHeaders) && addColumns(m_remote.list, fileHeaders)
		&& addColumns(m_queueList, {IDS_FILES_DIRECTION, IDS_FILES_SOURCE, IDS_FILES_DESTINATION, IDS_FILES_PROGRESS});
}

void RDSRemoteFilesPanel::layoutPane(RDSFilePane &pane, int left, int top, int width, int height)
{
	const auto scale = [this](int value) { return MulDiv(value, m_dpi, 96); };
	const int gap = scale(6);
	const int label = scale(18);
	const int button = scale(25);
	const int navigation = top + label + gap;
	const int chooseWidth = (std::min)(scale(107), width / 2);
	const int upWidth = (std::min)(scale(64), width / 3);
	const int pathTop = navigation + button + gap;
	const int listTop = pathTop + label + gap;
	MoveWindow(pane.title, left, top, width, label, TRUE);
	MoveWindow(pane.choose, left, navigation, chooseWidth, button, TRUE);
	MoveWindow(pane.up, left + chooseWidth + gap, navigation, upWidth, button, TRUE);
	if (&pane == &m_remote)
	{
		const int nextLeft = chooseWidth + upWidth + 2 * gap;
		MoveWindow(m_nextPage, left + nextLeft, navigation, (std::min)(scale(72), (std::max)(0, width - nextLeft)), button, TRUE);
	}
	MoveWindow(pane.path, left, pathTop, width, label, TRUE);
	MoveWindow(pane.list, left, listTop, width, (std::max)(0, top + height - listTop), TRUE);
	const int typeWidth = (std::min)(scale(68), width / 4);
	const int sizeWidth = (std::min)(scale(105), width / 3);
	ListView_SetColumnWidth(pane.list, 0, (std::max)(0, width - typeWidth - sizeWidth - scale(23)));
	ListView_SetColumnWidth(pane.list, 1, typeWidth);
	ListView_SetColumnWidth(pane.list, 2, sizeWidth);
}

void RDSRemoteFilesPanel::layout(int width, int height)
{
	if (m_statusLabel == nullptr)
		return;
	const auto scale = [this](int value) { return MulDiv(value, m_dpi, 96); };
	const int margin = scale(12);
	const int gap = scale(8);
	const int contentWidth = (std::max)(0, width - 2 * margin);
	const int paneWidth = (std::max)(0, contentWidth - gap) / 2;
	const int buttonHeight = scale(28);
	const int statusHeight = scale(44);
	const int statusTop = (std::max)(margin, height - margin - statusHeight);
	const int buttonsTop = (std::max)(margin, statusTop - gap - buttonHeight);
	const int queueHeight = (std::min)(scale(178), (std::max)(scale(60), height / 3));
	const int queueTop = (std::max)(margin, buttonsTop - gap - queueHeight);
	const int transferTop = (std::max)(margin, queueTop - scale(20) - gap - buttonHeight);
	layoutPane(m_local, margin, margin, paneWidth, (std::max)(0, transferTop - gap - margin));
	layoutPane(m_remote, margin + paneWidth + gap, margin, paneWidth, (std::max)(0, transferTop - gap - margin));
	MoveWindow(m_sendButton, margin, transferTop, (std::min)(scale(130), paneWidth), buttonHeight, TRUE);
	MoveWindow(m_downloadButton, margin + paneWidth + gap, transferTop, (std::min)(scale(130), paneWidth), buttonHeight, TRUE);
	MoveWindow(m_queueTitle, margin, queueTop - scale(18), contentWidth, scale(18), TRUE);
	MoveWindow(m_queueList, margin, queueTop, contentWidth, (std::max)(0, buttonsTop - gap - queueTop), TRUE);
	const int directionWidth = (std::min)(scale(60), contentWidth / 6);
	const int progressWidth = (std::min)(scale(185), contentWidth / 3);
	const int pathWidth = (std::max)(0, contentWidth - directionWidth - progressWidth - scale(21)) / 2;
	ListView_SetColumnWidth(m_queueList, 0, directionWidth);
	ListView_SetColumnWidth(m_queueList, 1, pathWidth);
	ListView_SetColumnWidth(m_queueList, 2, pathWidth);
	ListView_SetColumnWidth(m_queueList, 3, progressWidth);
	const int buttonWidth = (std::min)(scale(102), (std::max)(0, contentWidth - 5 * gap) / 6);
	int position = margin;
	for (HWND control : {m_resumeButton, m_cancelButton, m_removeButton, m_detailsButton, m_historyButton})
	{
		MoveWindow(control, position, buttonsTop, buttonWidth, buttonHeight, TRUE);
		position += buttonWidth + gap;
	}
	MoveWindow(m_disconnectButton, width - margin - buttonWidth, buttonsTop, buttonWidth, buttonHeight, TRUE);
	MoveWindow(m_statusLabel, margin, statusTop, contentWidth, statusHeight, TRUE);
}

void RDSRemoteFilesPanel::setReady(bool ready, bool managed)
{
	if (m_window == nullptr || (m_ready == ready && m_managed == managed))
		return;
	if (m_ready && !ready)
	{
		m_queueRunning = false;
		m_hasListing = false;
		tick();
	}
	m_ready = ready;
	m_managed = managed;
	if (ready)
	{
		setStatus(text(!managed ? IDS_FILES_LEGACY : (m_canSaveQueue ? IDS_FILES_SELECT_OR_REFRESH : IDS_FILES_STORE_FAILED)));
	}
	else
	{
		endDrag();
		if (m_activeId != 0)
		{
			m_queue[m_activeRow].progress.state = RDSFileProgressState::IdleFileProgressState;
			updateQueueRow(m_activeRow);
		}
		m_activeId = 0;
		m_queueRunning = false;
		m_browsePending = false;
		m_automaticBrowse = false;
		m_refreshRemoteListing = false;
		m_remoteScope.clear();
		m_pageCursor.clear();
		m_nextCursor.clear();
		m_remote.directory.clear();
		m_requestedPath.clear();
		m_requestedCursor.clear();
		m_remote.entries.clear();
		ListView_DeleteAllItems(m_remote.list);
		SetWindowTextW(m_remote.path, text(IDS_FILES_NO_FOLDER).c_str());
		SetWindowTextW(m_remote.choose, text(IDS_FILES_BROWSE).c_str());
		setStatus(text(IDS_FILES_RECONNECT));
	}
	updateControls();
}

void RDSRemoteFilesPanel::setStatus(const std::wstring &status)
{
	if (m_statusLabel != nullptr && !status.empty())
		SetWindowTextW(m_statusLabel, status.c_str());
}

void RDSRemoteFilesPanel::requestFailed(const std::wstring &status)
{
	m_browsePending = false;
	if (!m_automaticBrowse)
		setStatus(status);
	m_automaticBrowse = false;
	updateControls();
}

void RDSRemoteFilesPanel::chooseLocalFolder()
{
	if (m_window == nullptr)
		return;
	BROWSEINFOW picker{};
	picker.hwndOwner = GetAncestor(m_window, GA_ROOT);
	picker.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
	const auto title = text(IDS_FILES_LOCAL_CHOOSE);
	picker.lpszTitle = title.c_str();
	PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&picker);
	if (item == nullptr)
		return;
	std::vector<wchar_t> path(32768);
	const bool opened = SHGetPathFromIDListEx(item, path.data(), static_cast<DWORD>(path.size()), GPFIDL_DEFAULT);
	CoTaskMemFree(item);
	if (opened && m_window != nullptr)
		refreshLocal(path.data());
}

void RDSRemoteFilesPanel::refreshLocal(const std::wstring &path)
{
	if (!HasSafePathComponents(path, false))
	{
		setStatus(text(IDS_FILES_INVALID_LIST));
		return;
	}
	std::error_code error;
	std::filesystem::directory_iterator entry(path, error);
	const std::filesystem::directory_iterator end;
	std::vector<RDSFileEntry> entries;
	while (!error && entry != end)
	{
		const auto filename = entry->path().filename().wstring();
		const DWORD attributes = GetFileAttributesW(entry->path().c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
			&& IsSafeRemoteRelativePath(filename, false))
		{
			RDSFileEntry listed{};
			listed.name = filename;
			listed.directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			if (!listed.directory)
			{
				std::error_code sizeError;
				const auto size = entry->file_size(sizeError);
				if (!sizeError)
					listed.size = std::to_wstring(size);
			}
			entries.push_back(std::move(listed));
		}
		entry.increment(error);
	}
	if (error)
	{
		setStatus(text(IDS_FILES_INVALID_LIST));
		return;
	}
	std::sort(entries.begin(), entries.end(), [](const RDSFileEntry &lhs, const RDSFileEntry &rhs)
	{
		return lhs.directory != rhs.directory ? lhs.directory : _wcsicmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
	});
	m_local.directory = path;
	m_local.entries = std::move(entries);
	SetWindowTextW(m_local.path, path.c_str());
	showEntries(m_local);
}

void RDSRemoteFilesPanel::showListing(const std::wstring &rawListing)
{
	if (!m_ready || !m_browsePending)
		return;
	std::wstring path;
	std::wstring scope;
	std::wstring next;
	std::vector<RDSFileEntry> entries;
	bool limited = false;
	if (!parseListing(rawListing, &path, &scope, &next, &entries, &limited) || path != m_requestedPath)
	{
		requestFailed(text(IDS_FILES_INVALID_LIST));
		return;
	}
	m_browsePending = false;
	const bool automatic = std::exchange(m_automaticBrowse, false);
	if (m_remoteScope != scope || m_remote.directory != path)
		m_refreshRemoteListing = false;
	m_remote.directory = std::move(path);
	m_remote.entries = std::move(entries);
	m_remoteScope = std::move(scope);
	m_pageCursor = std::move(m_requestedCursor);
	m_nextCursor = std::move(next);
	m_hasListing = true;
	SetWindowTextW(m_remote.path, (L"/" + m_remote.directory).c_str());
	SetWindowTextW(m_remote.choose, text(IDS_FILES_REFRESH).c_str());
	showEntries(m_remote);
	if (!automatic)
		setStatus(text(limited ? IDS_FILES_LIMITED : IDS_FILES_DIRECTORY_READY));
}

void RDSRemoteFilesPanel::showEntries(RDSFilePane &pane)
{
	if (m_dropHighlightList == pane.list)
		highlightDropTarget(nullptr, -1);
	SendMessageW(pane.list, WM_SETREDRAW, FALSE, 0);
	ListView_DeleteAllItems(pane.list);
	std::wstring folder = text(IDS_FILES_DIRECTORY);
	std::wstring file = text(IDS_FILES_FILE);
	for (std::size_t index = 0; index < pane.entries.size(); ++index)
	{
		auto &entry = pane.entries[index];
		LVITEMW item{};
		item.mask = LVIF_TEXT;
		item.iItem = static_cast<int>(index);
		item.pszText = entry.name.data();
		const int row = ListView_InsertItem(pane.list, &item);
		if (row < 0)
			break;
		ListView_SetItemText(pane.list, row, 1, entry.directory ? folder.data() : file.data());
		if (!entry.directory)
			ListView_SetItemText(pane.list, row, 2, entry.size.data());
	}
	SendMessageW(pane.list, WM_SETREDRAW, TRUE, 0);
	InvalidateRect(pane.list, nullptr, TRUE);
	updateControls();
}

bool RDSRemoteFilesPanel::parseListing(const std::wstring &raw, std::wstring *path, std::wstring *scope,
	std::wstring *next, std::vector<RDSFileEntry> *entries, bool *limited) const
{
	const std::wstring_view body(raw);
	const std::size_t headerEnd = body.find(LINE_END);
	if (headerEnd == std::wstring_view::npos || body.substr(0, LISTING_HEADER.size()) != LISTING_HEADER)
		return false;
	path->assign(body.substr(LISTING_HEADER.size(), headerEnd - LISTING_HEADER.size()));
	if (!IsSafeRemoteRelativePath(*path, true))
		return false;
	for (std::size_t offset = headerEnd + LINE_END.size(); offset < body.size();)
	{
		const std::size_t end = body.find(LINE_END, offset);
		if (end == std::wstring_view::npos)
			return false;
		const std::wstring_view line = body.substr(offset, end - offset);
		offset = end + LINE_END.size();
		if (line == LISTING_LIMIT && offset == body.size())
		{
			*limited = true;
			break;
		}
		if (line.substr(0, 2) == L"C\t" && offset == body.size())
		{
			next->assign(line.substr(2));
			if (scope->empty() || entries->empty() || next->compare(entries->back().name) != 0)
				return false;
			break;
		}
		if (line.substr(0, 2) == L"R\t" && entries->empty() && scope->empty())
		{
			scope->assign(line.substr(2));
			if (!IsFileDirectoryScope(*scope))
				return false;
			continue;
		}
		if (entries->size() >= MAXIMUM_LIST_ENTRIES)
			return false;
		RDSFileEntry entry{};
		if (line.substr(0, 2) == L"D\t")
		{
			entry.directory = true;
			entry.name.assign(line.substr(2));
		}
		else if (line.substr(0, 2) == L"F\t")
		{
			const std::size_t delimiter = line.find(L'\t', 2);
			if (delimiter == std::wstring_view::npos)
				return false;
			const std::wstring_view size = line.substr(2, delimiter - 2);
			if (size.empty() || size.size() > 20 || size.find_first_not_of(L"0123456789") != std::wstring_view::npos)
				return false;
			entry.name.assign(line.substr(delimiter + 1));
			entry.size.assign(size);
		}
		else
		{
			return false;
		}
		if (!IsSafeTransferFileName(entry.name))
			return false;
		entries->push_back(std::move(entry));
	}
	return true;
}

void RDSRemoteFilesPanel::updateControls()
{
	if (m_window == nullptr || m_statusLabel == nullptr)
		return;
	const bool canBrowse = m_ready && !m_browsePending && m_actions.browse;
	const auto selectedLocal = ListView_GetSelectedCount(m_local.list);
	const auto selectedRemote = ListView_GetSelectedCount(m_remote.list);
	const bool canQueue = m_managed && m_canSaveQueue && !m_remoteScope.empty();
	EnableWindow(m_remote.choose, canBrowse);
	EnableWindow(m_remote.up, canBrowse && m_hasListing && !m_remote.directory.empty());
	ShowWindow(m_nextPage, m_managed && !m_nextCursor.empty() ? SW_SHOW : SW_HIDE);
	EnableWindow(m_nextPage, canBrowse && m_managed && !m_nextCursor.empty());
	EnableWindow(m_local.up, !m_local.directory.empty()
		&& std::filesystem::path(m_local.directory).has_relative_path());
	EnableWindow(m_downloadButton, m_ready && selectedRemote != 0
		&& (m_managed ? canQueue && !m_local.directory.empty() : selectedRemote == 1));
	EnableWindow(m_sendButton, m_ready && selectedLocal != 0 && (m_managed ? canQueue : selectedLocal == 1));
	const bool waiting = std::any_of(m_queue.begin(), m_queue.end(), [](const RDSQueuedFile &job)
	{
		return job.progress.state == RDSFileProgressState::IdleFileProgressState;
	});
	const bool retrySelected = selectedFailedJob() >= 0;
	SetWindowTextW(m_resumeButton, text(retrySelected ? IDS_FILES_RETRY_SELECTED : IDS_FILES_RESUME).c_str());
	EnableWindow(m_resumeButton, m_ready && canQueue && (waiting || retrySelected) && !m_queueRunning);
	EnableWindow(m_cancelButton, m_ready && (m_managed ? m_queueRunning : static_cast<bool>(m_actions.cancel)));
	const int selectedQueue = ListView_GetNextItem(m_queueList, -1, LVNI_SELECTED);
	EnableWindow(m_removeButton, selectedQueue >= 0
		&& (m_activeId == 0 || static_cast<std::size_t>(selectedQueue) != m_activeRow));
	EnableWindow(m_detailsButton, static_cast<bool>(m_actions.details));
}

void RDSRemoteFilesPanel::browse(const std::wstring &path)
{
	browsePage(path, L"", false);
}

void RDSRemoteFilesPanel::browsePage(const std::wstring &path, const std::wstring &after, bool automatic)
{
	if (!m_ready || m_browsePending || !m_actions.browse)
		return;
	std::wstring status;
	const HRESULT result = m_actions.browse(after.empty() ? path : path + L"\n" + after, &status);
	if (SUCCEEDED(result))
	{
		m_browsePending = true;
		m_automaticBrowse = automatic;
		m_requestedPath = path;
		m_requestedCursor = after;
		updateControls();
		if (!automatic)
			setStatus(text(IDS_FILES_LOADING));
	}
	else if (!automatic)
		handleActionResult(result, status);
}

void RDSRemoteFilesPanel::browseUp(RDSFilePane &pane)
{
	const auto parent = std::filesystem::path(pane.directory).parent_path().wstring();
	if (&pane == &m_remote)
		browse(parent);
	else if (!parent.empty())
		refreshLocal(parent);
}

void RDSRemoteFilesPanel::openSelectedFolder(RDSFilePane &pane)
{
	const int index = ListView_GetNextItem(pane.list, -1, LVNI_SELECTED);
	if (index < 0 || static_cast<std::size_t>(index) >= pane.entries.size() || !pane.entries[index].directory)
		return;
	const auto path = ChildPath(pane.directory, pane.entries[index].name);
	if (&pane == &m_remote)
		browse(path);
	else
		refreshLocal(path);
}

void RDSRemoteFilesPanel::enqueueSelected(bool upload)
{
	if (!m_ready)
		return;
	const auto &source = upload ? m_local : m_remote;
	const auto &destination = upload ? m_remote : m_local;
	if (!m_managed)
	{
		const int index = ListView_GetNextItem(source.list, -1, LVNI_SELECTED);
		if (index < 0 || source.entries[index].directory)
		{
			setStatus(text(IDS_FILES_LEGACY));
			return;
		}
		const auto action = upload ? m_actions.send : m_actions.download;
		std::wstring status;
		const HRESULT result = action(ChildPath(source.directory, source.entries[index].name), &status);
		handleActionResult(result, status);
		return;
	}
	if (ListView_GetSelectedCount(source.list) > MAXIMUM_FILE_QUEUE_JOBS)
	{
		setStatus(text(IDS_FILES_QUEUE_LIMIT));
		return;
	}
	enqueueJobs(selectedJobs(upload), destination.directory);
}

std::vector<RDSFileJob> RDSRemoteFilesPanel::selectedJobs(bool upload) const
{
	const auto &source = upload ? m_local : m_remote;
	std::vector<RDSFileJob> jobs;
	for (int row = ListView_GetNextItem(source.list, -1, LVNI_SELECTED); row != -1;
		row = ListView_GetNextItem(source.list, row, LVNI_SELECTED))
	{
		if (static_cast<std::size_t>(row) >= source.entries.size())
			break;
		const auto &entry = source.entries[row];
		RDSFileJob job{};
		job.upload = upload;
		job.directory = entry.directory;
		job.source = ChildPath(source.directory, entry.name);
		job.scope = m_remoteScope;
		jobs.push_back(std::move(job));
	}
	return jobs;
}

void RDSRemoteFilesPanel::enqueueJobs(std::vector<RDSFileJob> jobs, const std::wstring &directory)
{
	if (jobs.empty() || !m_ready || !m_managed || !m_canSaveQueue || m_remoteScope.empty()
		|| jobs.front().scope != m_remoteScope || (!jobs.front().upload && directory.empty()))
	{
		return;
	}
	const auto previousCount = m_queue.size();
	const bool hadPending = m_activeId != 0 || m_queueRunning
		|| std::any_of(m_queue.begin(), m_queue.end(), [this](const RDSQueuedFile &job)
	{
		return job.progress.state == RDSFileProgressState::IdleFileProgressState && job.job.scope == m_remoteScope;
	});
	for (auto &job : jobs)
	{
		job.destination = directory;
		const bool queued = std::any_of(m_queue.begin(), m_queue.end(), [&](const RDSQueuedFile &existing)
		{
			return existing.progress.state != RDSFileProgressState::CompletedFileProgressState
				&& existing.progress.state != RDSFileProgressState::FailedFileProgressState && existing.job.upload == job.upload
				&& existing.job.source == job.source && existing.job.destination == job.destination && existing.job.scope == job.scope;
		});
		if (queued)
			continue;
		if (m_queue.size() >= MAXIMUM_FILE_QUEUE_JOBS)
		{
			m_queue.resize(previousCount);
			setStatus(text(IDS_FILES_QUEUE_LIMIT));
			return;
		}
		m_queue.push_back({std::move(job), {}});
	}
	if (m_queue.size() == previousCount)
	{
		if (m_queue.size() == MAXIMUM_FILE_QUEUE_JOBS)
			setStatus(text(IDS_FILES_QUEUE_LIMIT));
		return;
	}
	if (!saveQueue())
	{
		m_queue.resize(previousCount);
		setStatus(text(IDS_FILES_STORE_FAILED));
		return;
	}
	updateQueueList();
	if (!hadPending)
		resumeQueue(false);
}

bool RDSRemoteFilesPanel::canDrop() const
{
	return m_ready && m_managed && m_canSaveQueue && !m_remoteScope.empty() && !m_browsePending;
}

bool RDSRemoteFilesPanel::dropDirectory(const RDSFilePane &pane, POINT point,
	std::wstring *directory, int *folderRow) const
{
	if (&pane == &m_local && pane.directory.empty())
		return false;
	MapWindowPoints(m_window, pane.list, &point, 1);
	RECT bounds{};
	if (!GetClientRect(pane.list, &bounds) || !PtInRect(&bounds, point))
		return false;
	LVHITTESTINFO hit{};
	hit.pt = point;
	const int row = ListView_SubItemHitTest(pane.list, &hit);
	*directory = pane.directory;
	if (row >= 0 && static_cast<std::size_t>(row) < pane.entries.size() && pane.entries[row].directory)
	{
		*directory = ChildPath(pane.directory, pane.entries[row].name);
		if (folderRow != nullptr)
			*folderRow = row;
	}
	return true;
}

void RDSRemoteFilesPanel::highlightDropTarget(HWND list, int row)
{
	if (row < 0)
		list = nullptr;
	if (m_dropHighlightList == list && m_dropHighlightRow == row)
		return;
	const HWND previousList = m_dropHighlightList;
	const int previousRow = m_dropHighlightRow;
	m_dropHighlightList = list;
	m_dropHighlightRow = row;
	if (previousList != nullptr)
		ListView_SetItemState(previousList, previousRow, 0, LVIS_DROPHILITED);
	if (list != nullptr)
		ListView_SetItemState(list, row, LVIS_DROPHILITED, LVIS_DROPHILITED);
}

void RDSRemoteFilesPanel::beginDrag(bool upload)
{
	if (!canDrop())
		return;
	const auto &pane = upload ? m_local : m_remote;
	if (ListView_GetSelectedCount(pane.list) > MAXIMUM_FILE_QUEUE_JOBS)
	{
		setStatus(text(IDS_FILES_QUEUE_LIMIT));
		return;
	}
	m_dragJobs = selectedJobs(upload);
	if (m_dragJobs.empty())
		return;
	SetCapture(m_window);
	if (GetCapture() != m_window)
		m_dragJobs.clear();
}

void RDSRemoteFilesPanel::endDrag()
{
	m_dragJobs.clear();
	highlightDropTarget(nullptr, -1);
	if (GetCapture() == m_window)
		ReleaseCapture();
}

void RDSRemoteFilesPanel::acceptDrop(POINT point)
{
	if (m_dragJobs.empty())
		return;
	auto jobs = std::move(m_dragJobs);
	endDrag();
	std::wstring directory;
	if (canDrop() && dropDirectory(jobs.front().upload ? m_remote : m_local, point, &directory, nullptr))
		enqueueJobs(std::move(jobs), directory);
}

void RDSRemoteFilesPanel::handleShellDrop(HWND receiver, HDROP drop)
{
	if (drop == nullptr)
		return;
	POINT point{};
	if (DragQueryPoint(drop, &point))
	{
		MapWindowPoints(receiver, m_window, &point, 1);
		acceptShellDrop(drop, point);
	}
	DragFinish(drop);
}

void RDSRemoteFilesPanel::acceptShellDrop(HDROP drop, POINT point)
{
	if (m_dropReviewPending)
		return;
	std::wstring directory;
	if (!canDrop() || !dropDirectory(m_remote, point, &directory, nullptr))
	{
		setStatus(text(IDS_FILES_DROP_TARGET));
		return;
	}
	const UINT count = DragQueryFileW(drop, 0xFFFFFFFFU, nullptr, 0);
	if (count == 0 || count > MAXIMUM_FILE_QUEUE_JOBS)
	{
		setStatus(text(IDS_FILES_QUEUE_LIMIT));
		return;
	}
	const auto scope = m_remoteScope;
	std::vector<std::wstring> paths;
	for (UINT index = 0; index < count; ++index)
	{
		const UINT units = DragQueryFileW(drop, index, nullptr, 0);
		if (units == 0 || units >= 32768)
		{
			setStatus(text(IDS_FILES_DROP_PATH));
			return;
		}
		std::wstring path(units + 1, L'\0');
		const UINT copied = DragQueryFileW(drop, index, path.data(), units + 1);
		path.resize(copied);
		std::wstring canonical;
		if (!std::filesystem::path(path).is_absolute() || !CanonicalRemoteRoot(path, &canonical)
			|| !IsSafeRemoteRelativePath(std::filesystem::path(canonical).filename().wstring(), false))
		{
			setStatus(text(IDS_FILES_DROP_PATH));
			return;
		}
		paths.push_back(std::move(canonical));
	}
	if (m_elevatedDropReview && !reviewShellDrop(paths, directory))
		return;
	if (!canDrop() || m_remoteScope != scope)
		return;
	std::vector<RDSFileJob> jobs;
	for (auto &canonical : paths)
	{
		if (!HasSafePathComponents(canonical, false))
		{
			setStatus(text(IDS_FILES_DROP_PATH));
			return;
		}
		const DWORD attributes = GetFileAttributesW(canonical.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
		{
			setStatus(text(IDS_FILES_DROP_PATH));
			return;
		}
		RDSFileJob job{};
		job.upload = true;
		job.directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		job.source = std::move(canonical);
		job.scope = scope;
		jobs.push_back(std::move(job));
	}
	enqueueJobs(std::move(jobs), directory);
}

bool RDSRemoteFilesPanel::reviewShellDrop(const std::vector<std::wstring> &paths, const std::wstring &directory)
{
	auto preview = text(IDS_FILES_DROP_REVIEW_TARGET) + L" " + m_peerCode + L"  /" + directory + L"\r\n\r\n";
	for (const auto &path : paths)
		preview += path + L"\r\n";
	const HWND panel = m_window;
	const LONG_PTR identity = reinterpret_cast<LONG_PTR>(this);
	m_dropReviewPending = true;
	const INT_PTR result = DialogBoxParamW(m_instance, MAKEINTRESOURCEW(IDD_FILES_DROP_REVIEW), DialogOwner(panel),
		ReviewDroppedPaths, reinterpret_cast<LPARAM>(preview.c_str()));
	if (GetWindowLongPtrW(panel, GWLP_USERDATA) != identity)
		return false;
	m_dropReviewPending = false;
	if (result != IDOK)
		setStatus(text(IDS_FILES_DROP_CANCELLED));
	return result == IDOK;
}

bool RDSRemoteFilesPanel::saveQueue() const
{
	std::vector<RDSStoredFileJob> unfinished;
	for (const auto &entry : m_queue)
	{
		if (entry.progress.state != RDSFileProgressState::CompletedFileProgressState)
			unfinished.push_back({entry.job, entry.progress.state == RDSFileProgressState::FailedFileProgressState});
	}
	return m_store.save(unfinished);
}

void RDSRemoteFilesPanel::updateQueueList()
{
	ListView_DeleteAllItems(m_queueList);
	for (std::size_t index = 0; index < m_queue.size(); ++index)
	{
		auto &job = m_queue[index].job;
		auto direction = text(job.upload ? IDS_FILES_UPLOAD : IDS_FILES_RECEIVE);
		LVITEMW entry{};
		entry.mask = LVIF_TEXT;
		entry.iItem = static_cast<int>(index);
		entry.pszText = direction.data();
		const int row = ListView_InsertItem(m_queueList, &entry);
		auto path = job.source;
		auto destination = job.upload ? L"/" + job.destination : job.destination;
		ListView_SetItemText(m_queueList, row, 1, path.data());
		ListView_SetItemText(m_queueList, row, 2, destination.data());
		updateQueueRow(index);
	}
	updateControls();
}

void RDSRemoteFilesPanel::updateQueueRow(std::size_t row)
{
	const auto &progress = m_queue[row].progress;
	std::wstring state;
	switch (progress.state)
	{
	case RDSFileProgressState::WaitingFileProgressState:
		state = text(IDS_FILES_QUEUE_WAITING);
		break;
	case RDSFileProgressState::TransferringFileProgressState:
		state = std::to_wstring(progress.confirmedBytes) + L" / " + std::to_wstring(progress.totalBytes) + L" B";
		break;
	case RDSFileProgressState::CompletedFileProgressState:
		state = text(IDS_FILES_QUEUE_COMPLETED);
		break;
	case RDSFileProgressState::FailedFileProgressState:
		state = text(IDS_FILES_QUEUE_FAILED);
		break;
	default:
		state = text(IDS_FILES_QUEUE_PENDING);
		break;
	}
	ListView_SetItemText(m_queueList, static_cast<int>(row), 3, state.data());
}

int RDSRemoteFilesPanel::selectedFailedJob() const
{
	const int row = ListView_GetNextItem(m_queueList, -1, LVNI_SELECTED);
	return row >= 0 && static_cast<std::size_t>(row) < m_queue.size()
		&& m_queue[row].progress.state == RDSFileProgressState::FailedFileProgressState ? row : -1;
}

void RDSRemoteFilesPanel::resumeQueue(bool retrySelected)
{
	if (!m_ready || !m_managed || !m_canSaveQueue || m_remoteScope.empty() || m_queueRunning)
		return;
	const int row = retrySelected ? selectedFailedJob() : -1;
	if (row >= 0)
	{
		auto &entry = m_queue[row];
		if (entry.job.scope != m_remoteScope)
		{
			setStatus(text(IDS_FILES_SCOPE_CHANGED));
			return;
		}
		auto previous = std::move(entry.progress);
		entry.progress = {};
		if (!saveQueue())
		{
			entry.progress = std::move(previous);
			setStatus(text(IDS_FILES_STORE_FAILED));
			return;
		}
		updateQueueRow(static_cast<std::size_t>(row));
	}
	m_queueRunning = true;
	tick();
	updateControls();
}

void RDSRemoteFilesPanel::pauseQueue()
{
	m_queueRunning = false;
	tick();
	if (m_ready && m_actions.cancel && (!m_managed || m_activeId != 0))
	{
		std::wstring status;
		const HRESULT result = m_actions.cancel(&status);
		handleActionResult(result, status);
	}
	if (m_activeId != 0)
	{
		m_activeId = 0;
		m_queue[m_activeRow].progress.state = RDSFileProgressState::IdleFileProgressState;
		updateQueueRow(m_activeRow);
		setStatus(text(IDS_FILES_QUEUE_PAUSED));
	}
	updateControls();
}

void RDSRemoteFilesPanel::removeSelectedJob()
{
	const int row = ListView_GetNextItem(m_queueList, -1, LVNI_SELECTED);
	if (row < 0 || (m_activeId != 0 && static_cast<std::size_t>(row) == m_activeRow))
		return;
	auto removed = std::move(m_queue[row]);
	m_queue.erase(m_queue.begin() + row);
	if (!saveQueue())
	{
		m_queue.insert(m_queue.begin() + row, std::move(removed));
		setStatus(text(IDS_FILES_STORE_FAILED));
		return;
	}
	if (m_activeId != 0 && static_cast<std::size_t>(row) < m_activeRow)
		--m_activeRow;
	updateQueueList();
}

void RDSRemoteFilesPanel::tick()
{
	if (!m_ready || !m_managed)
		return;
	bool justFailed = false;
	if (m_activeId != 0)
	{
		const auto progress = m_actions.progress();
		if (progress.requestId != m_activeId)
			return;
		const bool complete = progress.state == RDSFileProgressState::CompletedFileProgressState;
		justFailed = progress.state == RDSFileProgressState::FailedFileProgressState;
		if (complete || justFailed)
		{
			m_activeId = 0;
			finishQueueJob(m_activeRow, progress);
		}
		else
		{
			m_queue[m_activeRow].progress = progress;
			updateQueueRow(m_activeRow);
		}
	}
	if (m_queueRunning && m_activeId == 0)
	{
		const auto pending = [](const RDSQueuedFile &entry)
		{
			return entry.progress.state == RDSFileProgressState::IdleFileProgressState;
		};
		const auto next = std::find_if(m_queue.begin(), m_queue.end(), [&](const RDSQueuedFile &entry)
		{
			return pending(entry) && entry.job.scope == m_remoteScope;
		});
		if (next == m_queue.end())
		{
			m_queueRunning = false;
			if (std::any_of(m_queue.begin(), m_queue.end(), pending))
				setStatus(text(IDS_FILES_SCOPE_CHANGED));
			else if (!justFailed)
			{
				const bool hasFailures = std::any_of(m_queue.begin(), m_queue.end(), [](const RDSQueuedFile &entry)
				{
					return entry.progress.state == RDSFileProgressState::FailedFileProgressState;
				});
				setStatus(text(hasFailures ? IDS_FILES_QUEUE_HAS_FAILURES : IDS_FILES_QUEUE_COMPLETED)
					+ (m_historyWriteFailed ? L"\r\n" + text(IDS_FILE_HISTORY_WRITE_FAILED) : L""));
			}
		}
		else
		{
			std::wstring status;
			const HRESULT result = m_actions.beginJob(next->job, &m_activeId, &status);
			const auto row = static_cast<std::size_t>(next - m_queue.begin());
			if (FAILED(result))
			{
				m_activeId = 0;
				if (result == HRESULT_FROM_WIN32(ERROR_BUSY))
				{
					m_queueRunning = false;
					handleActionResult(result, status);
				}
				else
				{
					RDSFileProgress failure{};
					failure.state = RDSFileProgressState::FailedFileProgressState;
					failure.error = status.empty()
						? text(IDS_FILES_ACTION_FAILED) + L" " + std::to_wstring(static_cast<unsigned long>(result)) : status;
					finishQueueJob(row, failure);
				}
			}
			else
			{
				m_activeRow = row;
				next->progress = m_actions.progress();
				updateQueueRow(m_activeRow);
				setStatus(text(IDS_FILES_QUEUE_WAITING));
			}
		}
	}
	if (m_refreshRemoteListing && m_hasListing && !m_queueRunning && m_activeId == 0 && !m_browsePending)
	{
		m_refreshRemoteListing = false;
		browsePage(m_remote.directory, m_pageCursor, true);
	}
	updateControls();
}

void RDSRemoteFilesPanel::finishQueueJob(std::size_t row, const RDSFileProgress &progress)
{
	auto &entry = m_queue[row];
	entry.progress = progress;
	updateQueueRow(row);
	if (!AppendFileTransferRecord(m_peerCode, entry.job, progress))
		m_historyWriteFailed = true;
	if (progress.state == RDSFileProgressState::FailedFileProgressState)
		setStatus(m_historyWriteFailed ? progress.error + L"\r\n" + text(IDS_FILE_HISTORY_WRITE_FAILED) : progress.error);
	if (!saveQueue())
	{
		m_queueRunning = false;
		setStatus(text(IDS_FILES_STORE_FAILED));
	}
	if (progress.state != RDSFileProgressState::CompletedFileProgressState)
		return;
	const auto &job = entry.job;
	if (!job.upload && job.destination == m_local.directory)
		refreshLocal(m_local.directory);
	else if (job.upload && m_hasListing && job.scope == m_remoteScope
		&& _wcsicmp(m_remote.directory.c_str(), job.destination.c_str()) == 0)
	{
		m_refreshRemoteListing = true;
	}
}

void RDSRemoteFilesPanel::handleActionResult(HRESULT result, const std::wstring &status)
{
	if (SUCCEEDED(result) || !status.empty())
		setStatus(status);
	else if (result == HRESULT_FROM_WIN32(ERROR_BUSY))
		setStatus(text(IDS_FILES_BUSY));
	else
		setStatus(text(IDS_FILES_ACTION_FAILED) + L" " + std::to_wstring(static_cast<unsigned long>(result)));
}

std::wstring RDSRemoteFilesPanel::text(UINT resource) const
{
	std::array<wchar_t, 256> buffer{};
	const int length = LoadStringW(m_instance, resource, buffer.data(), static_cast<int>(buffer.size()));
	return std::wstring(buffer.data(), static_cast<std::size_t>(length));
}
}
