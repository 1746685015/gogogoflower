/*
 * File: remote_files_panel.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Browse two directories and run resumable file-only transfer jobs.
 * SPDX-License-Identifier: MIT
 */

#include "remote/remote_files_panel.h"
#include "remote/shell_path.h"
#include "remote/scoped_display_dpi.h"

#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

#include "remote/dialog_owner.h"
#include "remote/file_transfer.h"
#include "remote/file_transfer_history.h"
#include "remote/process_privilege.h"
#include "remote/remote_file_browser.h"
#include "remote/remote_files_panel_ids.h"
#include "remote/win32_ui_chrome.h"

namespace
{
constexpr wchar_t FILE_PANEL_WINDOW_CLASS[] = L"RDSRemoteFilesPanel";
constexpr std::wstring_view LISTING_HEADER = L"Approved remote folder: /";
constexpr std::wstring_view LISTING_LIMIT = L"... listing limited to 256 entries";
constexpr std::wstring_view LINE_END = L"\r\n";
constexpr std::size_t MAXIMUM_LIST_ENTRIES = 256;
constexpr std::size_t MAXIMUM_COMBO_SUBFOLDERS = 32;
constexpr int TAB_UPLOAD = 0;
constexpr int TAB_DOWNLOAD = 1;
constexpr int TAB_QUEUE = 2;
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
constexpr int TAB_CONTROL_ID = 4116;
constexpr int LOCAL_COMBO_ID = 4117;
constexpr int REMOTE_COMBO_ID = 4118;
constexpr int LOCAL_REFRESH_ID = 4119;
constexpr int LOCAL_PASTE_PATH_ID = 4120;
constexpr int LOCAL_SELECT_ALL_ID = 4121;
constexpr int REMOTE_PASTE_PATH_ID = 4122;
constexpr int REMOTE_SELECT_ALL_ID = 4123;
constexpr int UPLOAD_FOLDER_ID = 4124;
constexpr int UPLOAD_REMOTE_LIST_ID = 4125;
constexpr int TARGET_HINT_ID = 4126;
constexpr UINT SHELL_COPY_GLOBAL_DATA_MESSAGE = 0x0049;

bool IsLikelyProtectedRemotePath(const std::wstring &relativePath, bool allDrivesMode)
{
	if (!allDrivesMode || relativePath.empty())
		return false;
	std::wstring normalized = relativePath;
	for (wchar_t &ch : normalized)
		ch = (ch == L'/') ? L'\\' : static_cast<wchar_t>(std::towlower(ch));
	while (!normalized.empty() && normalized.back() == L'\\')
		normalized.pop_back();
	constexpr std::array<std::wstring_view, 4> PROTECTED_PREFIXES{
		L"c\\program files",
		L"c\\program files (x86)",
		L"c\\windows",
		L"c\\programdata",
	};
	for (const auto prefix : PROTECTED_PREFIXES)
	{
		if (normalized == prefix
			|| (normalized.size() > prefix.size()
				&& normalized.compare(0, prefix.size(), prefix) == 0
				&& normalized[prefix.size()] == L'\\'))
		{
			return true;
		}
	}
	return false;
}

std::wstring ReadClipboardPathText(HWND owner)
{
	std::wstring result;
	if (!OpenClipboard(owner))
		return result;
	const HANDLE handle = GetClipboardData(CF_UNICODETEXT);
	if (handle != nullptr)
	{
		const auto *raw = static_cast<const wchar_t *>(GlobalLock(handle));
		if (raw != nullptr)
		{
			result.assign(raw, wcsnlen(raw, 4096U));
			GlobalUnlock(handle);
		}
	}
	CloseClipboard();
	// Use only the first non-empty line, trimming whitespace and surrounding quotes.
	const std::size_t lineEnd = result.find_first_of(L"\r\n");
	if (lineEnd != std::wstring::npos)
		result.resize(lineEnd);
	while (!result.empty() && (result.front() == L' ' || result.front() == L'\t' || result.front() == L'"'))
		result.erase(result.begin());
	while (!result.empty() && (result.back() == L' ' || result.back() == L'\t' || result.back() == L'"'))
		result.pop_back();
	return result;
}

constexpr COLORREF PANEL_CANVAS_COLOR = RGB(243, 246, 250);
constexpr COLORREF PANEL_CARD_COLOR = RGB(255, 255, 255);
constexpr COLORREF PANEL_BORDER_COLOR = RGB(214, 224, 234);
constexpr COLORREF PANEL_TEXT_COLOR = RGB(23, 35, 50);
constexpr COLORREF PANEL_MUTED_TEXT_COLOR = RGB(91, 107, 126);
constexpr COLORREF UPLOAD_CTA_COLOR = RGB(15, 118, 110);
constexpr COLORREF UPLOAD_CTA_PRESSED = RGB(17, 94, 89);
constexpr COLORREF DOWNLOAD_CTA_COLOR = RGB(37, 99, 235);
constexpr COLORREF DOWNLOAD_CTA_PRESSED = RGB(29, 78, 216);

std::wstring KnownFolder(const KNOWNFOLDERID &id)
{
	PWSTR value = nullptr;
	if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &value)))
		return {};
	const std::wstring result(value);
	CoTaskMemFree(value);
	return result;
}

std::wstring ChildPath(const std::wstring &directory, const std::wstring &name)
{
	return (std::filesystem::path(directory) / name).wstring();
}

std::wstring FormatByteCount(std::uint64_t bytes)
{
	if (bytes < 1024ULL)
		return std::to_wstring(bytes) + L" B";
	constexpr std::array<const wchar_t *, 4> UNITS{L"KB", L"MB", L"GB", L"TB"};
	double value = static_cast<double>(bytes) / 1024.0;
	std::size_t unit = 0;
	while (value >= 1024.0 && unit + 1 < UNITS.size())
	{
		value /= 1024.0;
		++unit;
	}
	std::wostringstream out;
	out << std::fixed << std::setprecision(value >= 100.0 ? 0 : (value >= 10.0 ? 1 : 2))
		<< value << L" " << UNITS[unit];
	return out.str();
}

std::wstring FormatSizeText(const std::wstring &rawBytes)
{
	if (rawBytes.empty())
		return {};
	try
	{
		return FormatByteCount(std::stoull(rawBytes));
	}
	catch (...)
	{
		return rawBytes;
	}
}

HFONT CreatePanelFont(int points, int dpi, int weight)
{
	return CreateFontW(
		-MulDiv(points, dpi, 72), 0, 0, 0, weight,
		FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

bool PickFolderModern(HWND owner, const std::wstring &title, std::wstring *selected)
{
	if (selected == nullptr)
		return false;
	Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
	if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(dialog.GetAddressOf()))))
	{
		return false;
	}
	FILEOPENDIALOGOPTIONS options = 0;
	if (FAILED(dialog->GetOptions(&options)))
		return false;
	if (FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST)))
		return false;
	if (!title.empty())
		(void)dialog->SetTitle(title.c_str());
	const HRESULT shown = dialog->Show(owner);
	if (FAILED(shown))
		return shown == HRESULT_FROM_WIN32(ERROR_CANCELLED);
	Microsoft::WRL::ComPtr<IShellItem> item;
	if (FAILED(dialog->GetResult(item.GetAddressOf())))
		return false;
	PWSTR path = nullptr;
	if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || path == nullptr)
		return false;
	*selected = path;
	CoTaskMemFree(path);
	return true;
}

bool SamePathInsensitive(const std::wstring &left, const std::wstring &right)
{
	return _wcsicmp(left.c_str(), right.c_str()) == 0;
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
	if (m_cancelLocalScan)
		m_cancelLocalScan->store(true);
	if (m_window != nullptr)
		DestroyWindow(m_window);
	if (m_font != nullptr)
		DeleteObject(m_font);
	if (m_boldFont != nullptr)
		DeleteObject(m_boldFont);
	if (m_canvasBrush != nullptr)
		DeleteObject(m_canvasBrush);
	if (m_cardBrush != nullptr)
		DeleteObject(m_cardBrush);
}

bool RDSRemoteFilesPanel::init(HWND parent, const std::wstring &queueKey,
	const std::wstring &peerCode, RDSRemoteFileActions actions, const std::wstring &initialLocalDirectory)
{
	if (parent == nullptr || m_window != nullptr)
		return false;
	m_instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(parent, GWLP_HINSTANCE));
	m_actions = std::move(actions);
	INITCOMMONCONTROLSEX controls{sizeof(controls),
		ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_PROGRESS_CLASS};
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

	m_dpi = DisplayDpiForWindow(parent);
	m_font = CreatePanelFont(9, m_dpi, FW_NORMAL);
	m_boldFont = CreatePanelFont(9, m_dpi, FW_SEMIBOLD);
	m_canvasBrush = CreateSolidBrush(PANEL_CANVAS_COLOR);
	m_cardBrush = CreateSolidBrush(PANEL_CARD_COLOR);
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
	populateRemoteCombo();
	const auto localFolder = initialLocalDirectory.empty() ? KnownFolder(FOLDERID_Downloads) : initialLocalDirectory;
	if (!localFolder.empty())
		refreshLocal(localFolder);
	else
		populateLocalCombo();
	switchTab(TAB_UPLOAD);
	resize();
	return true;
}

void RDSRemoteFilesPanel::setDpi(int dpi)
{
	if (dpi <= 0 || dpi == m_dpi)
		return;
	const HFONT regular = CreatePanelFont(9, dpi, FW_NORMAL);
	const HFONT bold = CreatePanelFont(9, dpi, FW_SEMIBOLD);
	if (regular == nullptr || bold == nullptr)
	{
		if (regular != nullptr)
			DeleteObject(regular);
		if (bold != nullptr)
			DeleteObject(bold);
		return;
	}
	m_dpi = dpi;
	for (HWND child = GetWindow(m_window, GW_CHILD); child != nullptr; child = GetWindow(child, GW_HWNDNEXT))
		SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(regular), FALSE);
	for (HWND heading : {m_local.title, m_remote.title, m_targetTitle, m_queueTitle, m_sendButton, m_downloadButton})
		SendMessageW(heading, WM_SETFONT, reinterpret_cast<WPARAM>(bold), FALSE);
	DeleteObject(std::exchange(m_font, regular));
	DeleteObject(std::exchange(m_boldFont, bold));
	RECT client{};
	if (GetClientRect(m_window, &client))
		layout(client.right, client.bottom);
	RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void RDSRemoteFilesPanel::resize()
{
	if (m_window == nullptr)
		return;
	RECT bounds{};
	GetClientRect(GetParent(m_window), &bounds);
	MoveWindow(m_window, 0, 0, bounds.right, bounds.bottom, TRUE);
}

void RDSRemoteFilesPanel::setRequireHostAuth(bool requireHostAuth)
{
	m_requireHostAuth = requireHostAuth;
	updateTargetPrompt();
}

void RDSRemoteFilesPanel::setCloseWindowOnly(bool closeWindowOnly)
{
	m_closeWindowOnly = closeWindowOnly;
	if (m_disconnectButton != nullptr)
		SetWindowTextW(m_disconnectButton, closeWindowOnly ? L"关闭窗口" : text(IDS_FILES_DISCONNECT).c_str());
}

std::wstring RDSRemoteFilesPanel::formatRemoteDisplayPath(const std::wstring &relativePath) const
{
	if (!m_allDrivesMode)
		return L"/" + relativePath;
	if (relativePath.empty())
		return L"远程此电脑（全部磁盘 · 请选择目标盘符）";
	std::wstring formatted = relativePath;
	std::replace(formatted.begin(), formatted.end(), L'/', L'\\');
	const std::size_t sep = formatted.find(L'\\');
	const std::wstring drive = sep == std::wstring::npos ? formatted : formatted.substr(0, sep);
	const std::wstring rest = sep == std::wstring::npos ? std::wstring() : formatted.substr(sep + 1);
	const std::wstring drivePath = drive + L":\\" + rest;
	return drivePath + L"  [免授权直传]";
}

void RDSRemoteFilesPanel::updateTargetPrompt()
{
	if (m_targetTitle == nullptr)
		return;
	if (m_activeTab == TAB_UPLOAD)
	{
		if (m_allDrivesMode)
		{
			if (m_remote.directory.empty())
			{
				SetWindowTextW(m_targetTitle, L"步骤 2  请双击下方远程磁盘进入保存目录（免授权直传，无需反复展开下拉框）");
			}
			else
			{
				SetWindowTextW(m_targetTitle, L"步骤 2  远程保存目录（双击下方子文件夹直接进入，支持拖入 · 免授权直传）");
			}
		}
		else if (m_requireHostAuth)
		{
			SetWindowTextW(m_targetTitle, L"步骤 2  安全授权模式（双击下方子文件夹进入，上传需被控端确认）");
		}
		else
		{
			SetWindowTextW(m_targetTitle, L"步骤 2  远程保存目录（双击下方子文件夹直接进入，支持拖入）");
		}
	}
	else if (m_activeTab == TAB_DOWNLOAD)
	{
		SetWindowTextW(m_targetTitle, text(IDS_FILES_DOWNLOAD_TARGET_TITLE).c_str());
	}
	updateTargetHint();
}

std::wstring RDSRemoteFilesPanel::buildTargetHintText() const
{
	const bool atVirtualDriveRoot = m_allDrivesMode && m_remote.directory.empty();
	const auto singleDriveSuffix = [&]() -> std::wstring
	{
		if (m_allDrivesMode && m_hasListing && m_remoteDrives.size() == 1U)
		{
			return L" ｜ 远端仅检测到 1 个已就绪磁盘 " + m_remoteDrives.front()
				+ L":\\（未就绪光驱/空盘已跳过）";
		}
		return {};
	};
	if (m_activeTab == TAB_UPLOAD)
	{
		const UINT selectedLocal = m_local.list != nullptr ? ListView_GetSelectedCount(m_local.list) : 0U;
		std::wstring hint;
		if (!m_ready)
			hint = L"提示：正在等待远端文件通道就绪…";
		else if (m_browsePending)
			hint = L"提示：正在读取远程目录，请稍候…";
		else if (!m_hasListing)
			hint = m_requireHostAuth
				? L"上传按钮暂不可用：请先点击「选择远程目录」等待被控端授权"
				: L"上传按钮暂不可用：请先点击「刷新远程」加载远程磁盘列表";
		else if (atVirtualDriveRoot)
			hint = L"上传按钮暂不可用：当前位于「此电脑」总览，请双击下方具体磁盘（如 C:\\）进入后再上传";
		else if (m_localScan.valid())
			hint = L"提示：正在扫描本地目录，请稍候…";
		else if (selectedLocal == 0U)
			hint = m_uploadRemoteFolders.empty()
				? L"提示：当前远程目录无子文件夹；请先在上方点选本地文件，或点「上传整夹」/ 直接拖入"
				: L"提示：请在上方点选本地文件后上传，或双击下方子文件夹继续进入目标目录";
		else if (!m_managed && selectedLocal > 1U)
			hint = L"上传按钮暂不可用：旧版协议一次仅支持上传 1 个文件，请改为单选";
		else if (m_managed && (!m_canSaveQueue || m_remoteScope.empty()))
			hint = L"上传按钮暂不可用：远程目录作用域未就绪或本地队列不可写";
		else
		{
			std::wstring targetDisplay = formatRemoteDisplayPath(m_remote.directory);
			const std::size_t tagPos = targetDisplay.find(L"  [");
			if (tagPos != std::wstring::npos)
				targetDisplay.resize(tagPos);
			hint = L"就绪：将上传已选 " + std::to_wstring(selectedLocal) + L" 项到 " + targetDisplay;
			if (m_uploadRemoteFolders.empty())
				hint += L"（无子文件夹）";
		}
		if (IsLikelyProtectedRemotePath(m_remote.directory, m_allDrivesMode))
			hint += L" ｜ 注意：系统受保护目录需被控端管理员权限，普通权限建议传到桌面/文档";
		hint += singleDriveSuffix();
		return hint;
	}
	if (m_activeTab == TAB_DOWNLOAD)
	{
		const UINT selectedRemote = m_remote.list != nullptr ? ListView_GetSelectedCount(m_remote.list) : 0U;
		std::wstring hint;
		if (!m_ready)
			hint = L"提示：正在等待远端文件通道就绪…";
		else if (m_browsePending)
			hint = L"提示：正在读取远程目录，请稍候…";
		else if (!m_hasListing)
			hint = L"下载按钮暂不可用：请先加载远程目录";
		else if (atVirtualDriveRoot)
			hint = L"下载按钮暂不可用：请先双击进入具体远程磁盘（如 C:\\）";
		else if (selectedRemote == 0U)
			hint = L"提示：请在上方点选要下载的远程文件或文件夹（双击文件夹进入）";
		else if (m_managed && m_local.directory.empty())
			hint = L"下载按钮暂不可用：请先在下方选择本机保存文件夹";
		else if (!m_managed && selectedRemote > 1U)
			hint = L"下载按钮暂不可用：旧版协议一次仅支持下载 1 个文件";
		else
			hint = L"就绪：将下载已选 " + std::to_wstring(selectedRemote) + L" 项到 " + m_local.directory;
		hint += singleDriveSuffix();
		return hint;
	}
	return {};
}

void RDSRemoteFilesPanel::updateTargetHint()
{
	if (m_targetHint == nullptr)
		return;
	const std::wstring next = buildTargetHintText();
	if (next == m_lastTargetHint)
		return;
	m_lastTargetHint = next;
	SetWindowTextW(m_targetHint, m_lastTargetHint.c_str());
	InvalidateRect(m_targetHint, nullptr, TRUE);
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
			const POINT point{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)};
			const bool allowed = isTransferDropTarget(m_dragJobs.front().upload, point);
			setDropTargetHovered(allowed);
			SetCursor(LoadCursorW(nullptr, allowed ? IDC_HAND : IDC_NO));
		}
		return 0;
	case WM_LBUTTONUP:
		acceptDrop(POINT{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)});
		return 0;
	case WM_CAPTURECHANGED:
		m_dragJobs.clear();
		setDropTargetHovered(false);
		return 0;
	case WM_CANCELMODE:
		endDrag();
		break;
	case WM_DROPFILES:
		handleShellDrop(m_window, reinterpret_cast<HDROP>(word));
		return 0;
	case WM_ERASEBKGND:
		// WM_PAINT fills the entire clipped canvas and card; skipping WM_ERASEBKGND prevents resize/tab flicker.
		return 1;
	case WM_PAINT:
	{
		PAINTSTRUCT paint{};
		const HDC context = BeginPaint(m_window, &paint);
		paintPanelBackground(context);
		EndPaint(m_window, &paint);
		return 0;
	}
	case WM_DRAWITEM:
	{
		const auto *item = reinterpret_cast<const DRAWITEMSTRUCT *>(parameter);
		if (item != nullptr && item->CtlType == ODT_BUTTON)
		{
			drawActionButton(*item);
			return TRUE;
		}
		break;
	}
	case WM_CTLCOLORSTATIC:
	{
		const auto context = reinterpret_cast<HDC>(word);
		const auto control = reinterpret_cast<HWND>(parameter);
		const bool isTitle = control == m_local.title || control == m_remote.title
			|| control == m_targetTitle || control == m_queueTitle;
		const bool onCanvas = control == m_statusLabel;
		const bool dropTarget = control == m_targetTitle && m_dropTargetHovered;
		const bool warnHint = control == m_targetHint
			&& ((m_allDrivesMode && m_hasListing && m_remote.directory.empty())
				|| (m_activeTab == TAB_UPLOAD && IsLikelyProtectedRemotePath(m_remote.directory, m_allDrivesMode)));
		SetTextColor(context, dropTarget ? GetSysColor(COLOR_HOTLIGHT)
			: (warnHint ? RGB(161, 98, 7) : (isTitle ? PANEL_TEXT_COLOR : PANEL_MUTED_TEXT_COLOR)));
		SetBkColor(context, onCanvas ? PANEL_CANVAS_COLOR : PANEL_CARD_COLOR);
		return reinterpret_cast<LRESULT>(onCanvas
			? (m_canvasBrush != nullptr ? m_canvasBrush : GetSysColorBrush(COLOR_WINDOW))
			: (m_cardBrush != nullptr ? m_cardBrush : GetSysColorBrush(COLOR_WINDOW)));
	}
	case WM_COMMAND:
		switch (LOWORD(word))
		{
		case LOCAL_COMBO_ID:
			if (HIWORD(word) == CBN_SELCHANGE && !m_updatingCombos)
				handleLocalComboSelection();
			break;
		case REMOTE_COMBO_ID:
			if (HIWORD(word) == CBN_SELCHANGE && !m_updatingCombos)
				handleRemoteComboSelection();
			break;
		case REMOTE_REFRESH_ID: browse(m_remote.directory); break;
		case REMOTE_UP_ID: browseUp(m_remote); break;
		case NEXT_PAGE_ID:
			if (!m_nextCursor.empty())
				browsePage(m_remote.directory, m_nextCursor, false);
			break;
		case LOCAL_FOLDER_ID: chooseLocalFolder(); break;
		case LOCAL_UP_ID: browseUp(m_local); break;
		case LOCAL_REFRESH_ID:
			if (!m_local.directory.empty())
				refreshLocal(m_local.directory);
			break;
		case LOCAL_PASTE_PATH_ID: pasteLocalPath(); break;
		case LOCAL_SELECT_ALL_ID: selectAllEntries(m_local); break;
		case REMOTE_PASTE_PATH_ID: pasteRemotePath(); break;
		case REMOTE_SELECT_ALL_ID: selectAllEntries(m_remote); break;
		case UPLOAD_FOLDER_ID: enqueueCurrentLocalFolder(); break;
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
		if (notification->hwndFrom == m_tabControl && notification->code == TCN_SELCHANGE)
		{
			const int selected = TabCtrl_GetCurSel(m_tabControl);
			if (selected >= TAB_UPLOAD && selected <= TAB_QUEUE)
				switchTab(selected);
			return 0;
		}
		if (notification->code == LVN_ITEMCHANGED)
		{
			const auto *change = reinterpret_cast<const NMLISTVIEW *>(parameter);
			if ((change->uChanged & LVIF_STATE) != 0 && ((change->uNewState ^ change->uOldState) & LVIS_SELECTED) != 0)
			{
				updateControls();
				if (notification->hwndFrom == m_queueList && (change->uNewState & LVIS_SELECTED) != 0
					&& change->iItem >= 0 && static_cast<std::size_t>(change->iItem) < m_queue.size())
				{
					const auto &entry = m_queue[static_cast<std::size_t>(change->iItem)];
					if (entry.progress.state == RDSFileProgressState::FailedFileProgressState
						&& !entry.progress.error.empty())
					{
						setStatus(entry.progress.error);
					}
				}
			}
		}
		if (notification->hwndFrom == m_uploadRemoteList)
		{
			if (notification->code == NM_DBLCLK)
			{
				openSelectedUploadRemoteFolder();
			}
			else if (notification->code == LVN_KEYDOWN)
			{
				const auto key = reinterpret_cast<const NMLVKEYDOWN *>(parameter)->wVKey;
				if (key == VK_RETURN)
					openSelectedUploadRemoteFolder();
				else if (key == VK_BACK)
					browseUp(m_remote);
				else if (key == VK_ESCAPE && !m_dragJobs.empty())
					endDrag();
			}
			return 0;
		}
		if (notification->hwndFrom == m_local.list && notification->code == LVN_ODSTATECHANGED)
			updateControls();
		if (notification->hwndFrom == m_local.list && notification->code == LVN_ODFINDITEMW)
		{
			const auto &search = *reinterpret_cast<const NMLVFINDITEMW *>(parameter);
			const UINT flags = search.lvfi.flags;
			const bool partial = (flags & (LVFI_PARTIAL | LVFI_SUBSTRING)) != 0;
			const std::size_t count = m_local.entries.size();
			if (!(flags & (LVFI_STRING | LVFI_PARTIAL | LVFI_SUBSTRING | LVFI_WRAP))
				|| (flags & LVFI_NEARESTXY) || !search.lvfi.psz || count == 0)
				return -1;
			const auto start = (std::min)(static_cast<std::size_t>((std::max)(search.iStart, 0)), count);
			const auto searchCount = (flags & LVFI_WRAP) != 0 ? count : count - start;
			const auto prefixLength = std::wcslen(search.lvfi.psz);
			for (std::size_t offset = 0; offset < searchCount; ++offset)
			{
				const auto row = (start + offset) % count;
				const auto *name = m_local.entries[row].name.c_str();
				const int comparison = partial ? _wcsnicmp(name, search.lvfi.psz, prefixLength)
					: _wcsicmp(name, search.lvfi.psz);
				if (comparison == 0)
					return static_cast<LRESULT>(row);
			}
			return -1;
		}
		if (notification->hwndFrom == m_local.list && notification->code == LVN_GETDISPINFOW)
		{
			auto &item = reinterpret_cast<NMLVDISPINFOW *>(parameter)->item;
			if ((item.mask & LVIF_TEXT) && item.iItem >= 0 && static_cast<std::size_t>(item.iItem) < m_local.entries.size())
			{
				const auto &entry = m_local.entries[item.iItem];
				const std::wstring &value = item.iSubItem == 0 ? entry.name
					: (item.iSubItem == 1 ? (entry.directory ? m_directoryLabel : m_fileLabel) : entry.size);
				if (item.pszText != nullptr && item.cchTextMax > 0)
					lstrcpynW(item.pszText, value.c_str(), item.cchTextMax);
			}
			return 0;
		}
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
			else if (key == VK_BACK)
				browseUp(*pane);
			else if (key == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0)
				selectAllEntries(*pane);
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
	// Every sibling child must set WS_CLIPSIBLINGS so overlapping controls (tab strip, dropdowns,
	// lists) never overpaint one another during scrolling or repainting.
	const HWND control = CreateWindowExW(0, type, label.c_str(),
		WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | style, 0, 0, 0, 0,
		m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(identifier)), m_instance, nullptr);
	if (control != nullptr)
	{
		SendMessageW(control, WM_SETFONT,
			reinterpret_cast<WPARAM>(m_font != nullptr ? m_font : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT))),
			FALSE);
	}
	return control;
}

bool RDSRemoteFilesPanel::addColumns(HWND list, const std::vector<UINT> &headers)
{
	ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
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
	constexpr DWORD BUTTON_STYLE = WS_TABSTOP | BS_PUSHBUTTON;
	constexpr DWORD CTA_STYLE = WS_TABSTOP | BS_OWNERDRAW;
	constexpr DWORD COMBO_STYLE = WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST;
	constexpr DWORD PATH_STYLE = SS_LEFTNOWORDWRAP | SS_NOPREFIX | SS_PATHELLIPSIS;
	constexpr DWORD LIST_STYLE = WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS;

	m_tabControl = createControl(WC_TABCONTROLW, 0, WS_TABSTOP | WS_CLIPSIBLINGS, TAB_CONTROL_ID);
	m_local.title = createControl(L"Static", IDS_FILES_LOCAL_TITLE, SS_NOPREFIX, 0);
	m_local.combo = createControl(L"ComboBox", 0, COMBO_STYLE, LOCAL_COMBO_ID);
	m_local.choose = createControl(L"Button", IDS_FILES_LOCAL_CHOOSE, BUTTON_STYLE, LOCAL_FOLDER_ID);
	m_local.up = createControl(L"Button", IDS_FILES_UP, BUTTON_STYLE, LOCAL_UP_ID);
	m_local.refresh = createControl(L"Button", IDS_FILES_LOCAL_REFRESH, BUTTON_STYLE, LOCAL_REFRESH_ID);
	m_localPastePath = createControl(L"Button", 0, BUTTON_STYLE, LOCAL_PASTE_PATH_ID);
	m_localSelectAll = createControl(L"Button", 0, BUTTON_STYLE, LOCAL_SELECT_ALL_ID);
	m_local.path = createControl(L"Static", IDS_FILES_LOCAL_NO_FOLDER, PATH_STYLE, 0);
	m_local.list = createControl(WC_LISTVIEWW, 0, LIST_STYLE | LVS_OWNERDATA, LOCAL_LIST_ID);

	m_remote.title = createControl(L"Static", IDS_FILES_REMOTE_TITLE, SS_NOPREFIX, 0);
	m_remote.combo = createControl(L"ComboBox", 0, COMBO_STYLE, REMOTE_COMBO_ID);
	m_remote.choose = createControl(L"Button", IDS_FILES_BROWSE, BUTTON_STYLE, REMOTE_REFRESH_ID);
	m_remote.up = createControl(L"Button", IDS_FILES_UP, BUTTON_STYLE, REMOTE_UP_ID);
	m_remotePastePath = createControl(L"Button", 0, BUTTON_STYLE, REMOTE_PASTE_PATH_ID);
	m_remoteSelectAll = createControl(L"Button", 0, BUTTON_STYLE, REMOTE_SELECT_ALL_ID);
	m_remote.path = createControl(L"Static", IDS_FILES_NO_FOLDER, PATH_STYLE, 0);
	m_remote.list = createControl(WC_LISTVIEWW, 0, LIST_STYLE, REMOTE_LIST_ID);
	m_nextPage = createControl(L"Button", IDS_FILES_NEXT_PAGE, BUTTON_STYLE, NEXT_PAGE_ID);

	m_targetTitle = createControl(L"Static", IDS_FILES_UPLOAD_TARGET_TITLE, SS_NOPREFIX, 0);
	m_uploadRemoteList = createControl(WC_LISTVIEWW, 0, LIST_STYLE | LVS_SINGLESEL, UPLOAD_REMOTE_LIST_ID);
	m_targetHint = createControl(L"Static", 0, SS_LEFTNOWORDWRAP | SS_NOPREFIX | SS_ENDELLIPSIS, TARGET_HINT_ID);
	m_uploadFolderButton = createControl(L"Button", 0, BUTTON_STYLE, UPLOAD_FOLDER_ID);
	m_sendButton = createControl(L"Button", IDS_FILES_SEND, CTA_STYLE, UPLOAD_ID);
	m_downloadButton = createControl(L"Button", IDS_FILES_DOWNLOAD, CTA_STYLE, DOWNLOAD_ID);

	m_queueTitle = createControl(L"Static", IDS_FILES_QUEUE, SS_NOPREFIX, 0);
	m_queueList = createControl(WC_LISTVIEWW, 0, LIST_STYLE | LVS_SINGLESEL, QUEUE_LIST_ID);
	m_resumeButton = createControl(L"Button", IDS_FILES_RESUME, BUTTON_STYLE, RESUME_ID);
	m_cancelButton = createControl(L"Button", IDS_FILES_CANCEL, BUTTON_STYLE, PAUSE_ID);
	m_removeButton = createControl(L"Button", IDS_FILES_REMOVE, BUTTON_STYLE, REMOVE_ID);

	m_progressBar = createControl(PROGRESS_CLASSW, 0, PBS_SMOOTH, 0);
	m_detailsButton = createControl(L"Button", IDS_FILES_DETAILS, BUTTON_STYLE, DETAILS_ID);
	m_historyButton = createControl(L"Button", IDS_FILES_HISTORY, BUTTON_STYLE, HISTORY_ID);
	m_disconnectButton = createControl(L"Button", IDS_FILES_DISCONNECT, BUTTON_STYLE, DISCONNECT_ID);
	m_statusLabel = createControl(L"Edit", IDS_FILES_CONNECTING,
		WS_TABSTOP | WS_VSCROLL | ES_READONLY | ES_MULTILINE | ES_AUTOVSCROLL, 0);

	for (HWND control : {m_tabControl, m_local.title, m_local.combo, m_local.choose, m_local.up, m_local.refresh,
		m_localPastePath, m_localSelectAll, m_local.path, m_local.list, m_remote.title, m_remote.combo,
		m_remote.choose, m_remote.up, m_remotePastePath, m_remoteSelectAll, m_remote.path,
		m_remote.list, m_nextPage, m_targetTitle, m_uploadRemoteList, m_targetHint, m_uploadFolderButton,
		m_sendButton, m_downloadButton,
		m_queueTitle, m_queueList, m_resumeButton, m_cancelButton, m_removeButton, m_progressBar,
		m_detailsButton, m_historyButton, m_disconnectButton, m_statusLabel})
	{
		if (control == nullptr)
			return false;
	}
	SetWindowTextW(m_localPastePath, L"粘贴路径");
	SetWindowTextW(m_localSelectAll, L"全选");
	SetWindowTextW(m_remotePastePath, L"粘贴路径");
	SetWindowTextW(m_remoteSelectAll, L"全选");
	SetWindowTextW(m_uploadFolderButton, L"上传整夹");

	if (m_boldFont != nullptr)
	{
		for (HWND heading : {m_local.title, m_remote.title, m_targetTitle, m_queueTitle, m_sendButton, m_downloadButton})
			SendMessageW(heading, WM_SETFONT, reinterpret_cast<WPARAM>(m_boldFont), FALSE);
	}

	const std::array<UINT, 3> tabTitles{IDS_FILES_TAB_UPLOAD, IDS_FILES_TAB_DOWNLOAD, IDS_FILES_TAB_QUEUE};
	for (int index = 0; index < static_cast<int>(tabTitles.size()); ++index)
	{
		std::wstring title = text(tabTitles[static_cast<std::size_t>(index)]);
		TCITEMW item{};
		item.mask = TCIF_TEXT;
		item.pszText = title.data();
		if (TabCtrl_InsertItem(m_tabControl, index, &item) == -1)
			return false;
	}
	SendMessageW(m_progressBar, PBM_SETRANGE32, 0, 1000);
	SendMessageW(m_progressBar, PBM_SETPOS, 0, 0);
	SendMessageW(m_local.combo, CB_SETMINVISIBLE, 12, 0);
	SendMessageW(m_remote.combo, CB_SETMINVISIBLE, 12, 0);
	InstallButtonHoverTracking(m_sendButton);
	InstallButtonHoverTracking(m_downloadButton);
	m_directoryLabel = text(IDS_FILES_DIRECTORY);
	m_fileLabel = text(IDS_FILES_FILE);
	// Keep SysTabControl32 at the bottom of sibling Z-order so it can never overpaint page controls.
	SetWindowPos(m_tabControl, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

	const std::vector<UINT> fileHeaders{IDS_FILES_NAME_COLUMN, IDS_FILES_TYPE_COLUMN, IDS_FILES_SIZE_COLUMN};
	ListView_SetExtendedListViewStyle(m_uploadRemoteList, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
	std::wstring uploadFolderCol = L"远程子文件夹 / 磁盘（双击直接进入，Backspace 返回上级）";
	std::wstring uploadTypeCol = L"类型";
	LVCOLUMNW col{};
	col.mask = LVCF_TEXT;
	col.pszText = uploadFolderCol.data();
	if (ListView_InsertColumn(m_uploadRemoteList, 0, &col) == -1)
		return false;
	col.pszText = uploadTypeCol.data();
	if (ListView_InsertColumn(m_uploadRemoteList, 1, &col) == -1)
		return false;
	return addColumns(m_local.list, fileHeaders) && addColumns(m_remote.list, fileHeaders)
		&& addColumns(m_queueList, {IDS_FILES_DIRECTION, IDS_FILES_SOURCE, IDS_FILES_DESTINATION, IDS_FILES_PROGRESS});
}

void RDSRemoteFilesPanel::paintPanelBackground(HDC context) const
{
	RECT client{};
	GetClientRect(m_window, &client);
	FillRect(context, &client, m_canvasBrush != nullptr ? m_canvasBrush : GetSysColorBrush(COLOR_WINDOW));
	if (IsRectEmpty(&m_cardRect))
		return;
	const HGDIOBJ oldBrush = SelectObject(context, m_cardBrush != nullptr ? m_cardBrush : GetStockObject(WHITE_BRUSH));
	const HGDIOBJ oldPen = SelectObject(context, GetStockObject(DC_PEN));
	SetDCPenColor(context, PANEL_BORDER_COLOR);
	Rectangle(context, m_cardRect.left, m_cardRect.top, m_cardRect.right, m_cardRect.bottom);
	SelectObject(context, oldPen);
	SelectObject(context, oldBrush);
}

void RDSRemoteFilesPanel::drawActionButton(const DRAWITEMSTRUCT &item) const
{
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const bool isUpload = item.CtlID == UPLOAD_ID;
	const bool hovered = !disabled && IsControlHovered(item.hwndItem);
	const bool pressed = (item.itemState & ODS_SELECTED) != 0
		|| (m_dropTargetHovered && m_activeTab == (isUpload ? TAB_UPLOAD : TAB_DOWNLOAD));
	COLORREF bg = isUpload
		? (disabled ? RGB(203, 213, 225) : (pressed ? UPLOAD_CTA_PRESSED : (hovered ? RGB(13, 148, 136) : UPLOAD_CTA_COLOR)))
		: (disabled ? RGB(203, 213, 225) : (pressed ? DOWNLOAD_CTA_PRESSED : (hovered ? RGB(59, 130, 246) : DOWNLOAD_CTA_COLOR)));
	COLORREF fg = disabled ? PANEL_MUTED_TEXT_COLOR : RGB(255, 255, 255);

	HIGHCONTRASTW hc{};
	hc.cbSize = sizeof(hc);
	if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, hc.cbSize, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0)
	{
		bg = GetSysColor(pressed ? COLOR_HIGHLIGHT : COLOR_BTNFACE);
		fg = GetSysColor(disabled ? COLOR_GRAYTEXT : (pressed ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
	}

	const HDC context = item.hDC;
	const int saved = SaveDC(context);
	FillRect(context, &item.rcItem, m_cardBrush != nullptr ? m_cardBrush : GetSysColorBrush(COLOR_WINDOW));
	SelectObject(context, GetStockObject(DC_BRUSH));
	SelectObject(context, GetStockObject(DC_PEN));
	SetDCBrushColor(context, bg);
	SetDCPenColor(context, bg);
	const int radius = MulDiv(6, m_dpi, 96);
	RoundRect(context, item.rcItem.left, item.rcItem.top, item.rcItem.right, item.rcItem.bottom, radius, radius);

	std::array<wchar_t, 128> label{};
	GetWindowTextW(item.hwndItem, label.data(), static_cast<int>(label.size()));
	const auto font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
	if (font != nullptr)
		SelectObject(context, font);
	SetBkMode(context, TRANSPARENT);
	SetTextColor(context, fg);
	RECT textBounds = item.rcItem;
	DrawTextW(context, label.data(), -1, &textBounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0)
	{
		InflateRect(&textBounds, -4, -4);
		DrawFocusRect(context, &textBounds);
	}
	if (saved != 0)
		RestoreDC(context, saved);
}

void RDSRemoteFilesPanel::switchTab(int tabIndex)
{
	m_activeTab = (std::clamp)(tabIndex, TAB_UPLOAD, TAB_QUEUE);
	if (m_tabControl != nullptr && TabCtrl_GetCurSel(m_tabControl) != m_activeTab)
		TabCtrl_SetCurSel(m_tabControl, m_activeTab);

	const bool uploadTab = m_activeTab == TAB_UPLOAD;
	const bool downloadTab = m_activeTab == TAB_DOWNLOAD;
	const bool queueTab = m_activeTab == TAB_QUEUE;

	SendMessageW(m_window, WM_SETREDRAW, FALSE, 0);
	ShowWindow(m_local.title, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.list, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.path, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.up, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.refresh, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_localSelectAll, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_localPastePath, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.combo, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_local.choose, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);

	ShowWindow(m_remote.title, downloadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remote.list, downloadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remote.path, downloadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remoteSelectAll, downloadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remotePastePath, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remote.combo, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remote.choose, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_remote.up, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);

	ShowWindow(m_targetTitle, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	ShowWindow(m_uploadRemoteList, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_targetHint, (uploadTab || downloadTab) ? SW_SHOW : SW_HIDE);
	updateTargetPrompt();

	ShowWindow(m_uploadFolderButton, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_sendButton, uploadTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_downloadButton, downloadTab ? SW_SHOW : SW_HIDE);

	ShowWindow(m_queueTitle, queueTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_queueList, queueTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_resumeButton, queueTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_cancelButton, queueTab ? SW_SHOW : SW_HIDE);
	ShowWindow(m_removeButton, queueTab ? SW_SHOW : SW_HIDE);

	RECT client{};
	if (GetClientRect(m_window, &client))
		layout(client.right, client.bottom);
	updateControls();
	SendMessageW(m_window, WM_SETREDRAW, TRUE, 0);
	RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void RDSRemoteFilesPanel::updateTabLabels()
{
	if (m_tabControl == nullptr)
		return;
	std::size_t activeOrPending = 0;
	for (const auto &entry : m_queue)
	{
		if (entry.progress.state != RDSFileProgressState::CompletedFileProgressState)
			++activeOrPending;
	}
	std::wstring queueTitle = text(IDS_FILES_TAB_QUEUE);
	if (activeOrPending > 0)
		queueTitle += L" (" + std::to_wstring(activeOrPending) + L")";
	TCITEMW item{};
	item.mask = TCIF_TEXT;
	item.pszText = queueTitle.data();
	TabCtrl_SetItem(m_tabControl, TAB_QUEUE, &item);
}

void RDSRemoteFilesPanel::layout(int width, int height)
{
	if (m_statusLabel == nullptr || m_tabControl == nullptr)
		return;
	const auto scale = [this](int value) { return MulDiv(value, m_dpi, 96); };
	const int margin = scale(12);
	const int gap = scale(8);
	const int innerPad = scale(12);
	const int contentWidth = (std::max)(0, width - 2 * margin);
	const int labelHeight = scale(20);
	const int rowHeight = scale(28);
	const int progressHeight = scale(10);
	const int footerHeight = scale(42);
	const int footerTop = (std::max)(margin, height - margin - footerHeight);
	const int progressTop = (std::max)(margin, footerTop - gap - progressHeight);
	const int tabHeight = (std::max)(scale(120), progressTop - gap - margin);

	// Size SysTabControl32 ONLY to its top tab header strip so it never overlaps the file list,
	// combo boxes, or labels below; paintPanelBackground() draws the crisp white card directly
	// beneath the tab strip with WS_CLIPCHILDREN preventing any overpaint or gray-box artifacts.
	RECT firstTab{};
	const int tabStripHeight = (TabCtrl_GetItemRect(m_tabControl, 0, &firstTab) && firstTab.bottom > firstTab.top)
		? (firstTab.bottom + scale(2))
		: scale(26);
	m_cardRect = RECT{
		margin,
		margin + tabStripHeight - 1,
		margin + contentWidth,
		(std::max)(margin + tabStripHeight, margin + tabHeight)
	};
	const int pageLeft = static_cast<int>(m_cardRect.left) + innerPad;
	const int pageTop = static_cast<int>(m_cardRect.top) + innerPad;
	const int pageWidth = (std::max)(0, static_cast<int>(m_cardRect.right - m_cardRect.left) - 2 * innerPad);
	const int pageBottom = static_cast<int>(m_cardRect.bottom) - innerPad;

	HDWP defer = BeginDeferWindowPos(36);
	auto place = [&](HWND target, int x, int y, int cx, int cy, HWND insertAfter = nullptr)
	{
		if (target == nullptr)
			return;
		const UINT flags = SWP_NOACTIVATE | (insertAfter == nullptr ? SWP_NOZORDER : 0U);
		if (defer != nullptr)
			defer = DeferWindowPos(defer, target, insertAfter, x, y, cx, cy, flags);
		if (defer == nullptr)
			SetWindowPos(target, insertAfter, x, y, cx, cy, flags);
	};

	place(m_tabControl, margin, margin, contentWidth, tabStripHeight, HWND_BOTTOM);

	const int typeWidth = (std::min)(scale(84), pageWidth / 5);
	const int sizeWidth = (std::min)(scale(116), pageWidth / 4);
	const int nameWidth = (std::max)(scale(120), pageWidth - typeWidth - sizeWidth - scale(26));

	if (m_activeTab == TAB_UPLOAD)
	{
		const int pathH = scale(18);
		const int hintH = scale(18);
		const int targetRowHeight = scale(30);
		const int navTop = pageTop + labelHeight + scale(4);
		const int pathTop = navTop + rowHeight + scale(4);
		const int listTop = pathTop + pathH + scale(4);
		const int remoteHeaderBlock = gap + labelHeight + scale(4) + targetRowHeight + scale(4);
		const int remoteFooterBlock = scale(4) + hintH;
		const int availListH = (std::max)(0, pageBottom - listTop - remoteHeaderBlock - remoteFooterBlock);
		const int localListH = (availListH * 56) / 100;
		const int remoteListH = (std::max)(0, availListH - localListH);
		const int targetTitleTop = listTop + localListH + gap;
		const int targetRowTop = targetTitleTop + labelHeight + scale(4);
		const int uploadRemoteListTop = targetRowTop + targetRowHeight + scale(4);
		const int targetHintTop = uploadRemoteListTop + remoteListH + scale(4);

		const int pasteW = scale(68);
		const int chooseW = scale(74);
		const int upW = scale(58);
		const int refreshW = scale(52);
		const int selectAllW = scale(48);
		const int smallGap = scale(5);
		const int comboW = (std::max)(scale(120), pageWidth - pasteW - chooseW - upW - refreshW - selectAllW - 5 * smallGap);

		place(m_local.title, pageLeft, pageTop, pageWidth, labelHeight);
		int lx = pageLeft;
		place(m_local.combo, lx, navTop, comboW, rowHeight); lx += comboW + smallGap;
		SendMessageW(m_local.combo, CB_SETDROPPEDWIDTH,
			static_cast<WPARAM>((std::max)(comboW, (std::min)(pageWidth, scale(460)))), 0);
		place(m_localPastePath, lx, navTop, pasteW, rowHeight); lx += pasteW + smallGap;
		place(m_local.choose, lx, navTop, chooseW, rowHeight); lx += chooseW + smallGap;
		place(m_local.up, lx, navTop, upW, rowHeight); lx += upW + smallGap;
		place(m_local.refresh, lx, navTop, refreshW, rowHeight); lx += refreshW + smallGap;
		place(m_localSelectAll, lx, navTop, selectAllW, rowHeight);
		place(m_local.path, pageLeft, pathTop, pageWidth, pathH);
		place(m_local.list, pageLeft, listTop, pageWidth, localListH);
		ListView_SetColumnWidth(m_local.list, 0, nameWidth);
		ListView_SetColumnWidth(m_local.list, 1, typeWidth);
		ListView_SetColumnWidth(m_local.list, 2, sizeWidth);

		// Inline Remote Target Pane (quick-jump combo + double-clickable persistent folder list)
		const bool hasNextPage = m_managed && !m_nextCursor.empty();
		const int ctaW = scale(122);
		const int folderW = scale(72);
		const int rPasteW = scale(66);
		const int browseW = scale(76);
		const int remoteUpW = scale(54);
		const int nextW = hasNextPage ? scale(58) : 0;
		const int extraGap = hasNextPage ? smallGap : 0;
		const int remoteComboW = (std::max)(scale(100), pageWidth - ctaW - folderW - rPasteW - browseW - remoteUpW - nextW - 5 * smallGap - extraGap);
		place(m_targetTitle, pageLeft, targetTitleTop, pageWidth, labelHeight);
		int rx = pageLeft;
		place(m_remote.combo, rx, targetRowTop + scale(1), remoteComboW, rowHeight); rx += remoteComboW + smallGap;
		SendMessageW(m_remote.combo, CB_SETDROPPEDWIDTH,
			static_cast<WPARAM>((std::max)(remoteComboW, (std::min)(pageWidth, scale(460)))), 0);
		place(m_remotePastePath, rx, targetRowTop + scale(1), rPasteW, rowHeight); rx += rPasteW + smallGap;
		place(m_remote.choose, rx, targetRowTop + scale(1), browseW, rowHeight); rx += browseW + smallGap;
		place(m_remote.up, rx, targetRowTop + scale(1), remoteUpW, rowHeight); rx += remoteUpW + smallGap;
		if (hasNextPage)
		{
			place(m_nextPage, rx, targetRowTop + scale(1), nextW, rowHeight);
			rx += nextW + smallGap;
		}
		place(m_uploadFolderButton, rx, targetRowTop + scale(1), folderW, rowHeight);
		place(m_sendButton, pageLeft + pageWidth - ctaW, targetRowTop, ctaW, targetRowHeight);
		place(m_uploadRemoteList, pageLeft, uploadRemoteListTop, pageWidth, remoteListH);
		const int uploadTypeW = (std::min)(scale(104), pageWidth / 4);
		const int uploadNameW = (std::max)(scale(140), pageWidth - uploadTypeW - scale(26));
		ListView_SetColumnWidth(m_uploadRemoteList, 0, uploadNameW);
		ListView_SetColumnWidth(m_uploadRemoteList, 1, uploadTypeW);
		place(m_targetHint, pageLeft, targetHintTop, pageWidth, hintH);
	}
	else if (m_activeTab == TAB_DOWNLOAD)
	{
		const int hintH = scale(18);
		const int navTop = pageTop + labelHeight + scale(6);
		const int pathTop = navTop + rowHeight + scale(6);
		const int listTop = pathTop + labelHeight + scale(6);
		const int targetRowHeight = scale(32);
		const int targetHintTop = (std::max)(listTop + scale(60), pageBottom - hintH);
		const int targetRowTop = (std::max)(listTop + scale(40), targetHintTop - scale(4) - targetRowHeight);
		const int targetTitleTop = targetRowTop - labelHeight - scale(4);
		const int listHeight = (std::max)(0, targetTitleTop - gap - listTop);

		const bool hasNextPage = m_managed && !m_nextCursor.empty();
		const int smallGap = scale(5);
		const int pasteW = scale(68);
		const int browseW = scale(80);
		const int upW = scale(58);
		const int selectAllW = scale(48);
		const int nextW = hasNextPage ? scale(60) : 0;
		const int extraGap = hasNextPage ? smallGap : 0;
		const int remoteComboW = (std::max)(scale(120), pageWidth - pasteW - browseW - upW - selectAllW - nextW - 4 * smallGap - extraGap);

		place(m_remote.title, pageLeft, pageTop, pageWidth, labelHeight);
		int rx = pageLeft;
		place(m_remote.combo, rx, navTop, remoteComboW, rowHeight); rx += remoteComboW + smallGap;
		SendMessageW(m_remote.combo, CB_SETDROPPEDWIDTH,
			static_cast<WPARAM>((std::max)(remoteComboW, (std::min)(pageWidth, scale(460)))), 0);
		place(m_remotePastePath, rx, navTop, pasteW, rowHeight); rx += pasteW + smallGap;
		place(m_remote.choose, rx, navTop, browseW, rowHeight); rx += browseW + smallGap;
		place(m_remote.up, rx, navTop, upW, rowHeight); rx += upW + smallGap;
		if (hasNextPage)
		{
			place(m_nextPage, rx, navTop, nextW, rowHeight);
			rx += nextW + smallGap;
		}
		place(m_remoteSelectAll, rx, navTop, selectAllW, rowHeight);
		place(m_remote.path, pageLeft, pathTop, pageWidth, labelHeight);
		place(m_remote.list, pageLeft, listTop, pageWidth, listHeight);
		ListView_SetColumnWidth(m_remote.list, 0, nameWidth);
		ListView_SetColumnWidth(m_remote.list, 1, typeWidth);
		ListView_SetColumnWidth(m_remote.list, 2, sizeWidth);

		// Bottom Download Destination bar
		const int ctaW = scale(134);
		const int chooseW = scale(86);
		const int localComboW = (std::max)(scale(120), pageWidth - ctaW - pasteW - chooseW - 3 * smallGap);
		place(m_targetTitle, pageLeft, targetTitleTop, pageWidth, labelHeight);
		int lx = pageLeft;
		place(m_local.combo, lx, targetRowTop + scale(2), localComboW, rowHeight); lx += localComboW + smallGap;
		SendMessageW(m_local.combo, CB_SETDROPPEDWIDTH,
			static_cast<WPARAM>((std::max)(localComboW, (std::min)(pageWidth, scale(460)))), 0);
		place(m_localPastePath, lx, targetRowTop + scale(2), pasteW, rowHeight); lx += pasteW + smallGap;
		place(m_local.choose, lx, targetRowTop + scale(2), chooseW, rowHeight);
		place(m_downloadButton, pageLeft + pageWidth - ctaW, targetRowTop, ctaW, targetRowHeight);
		place(m_targetHint, pageLeft, targetHintTop, pageWidth, hintH);
	}
	else
	{
		const int listTop = pageTop + labelHeight + scale(6);
		const int actionTop = (std::max)(listTop + scale(60), pageBottom - rowHeight);
		const int listHeight = (std::max)(0, actionTop - gap - listTop);
		place(m_queueTitle, pageLeft, pageTop, pageWidth, labelHeight);
		place(m_queueList, pageLeft, listTop, pageWidth, listHeight);
		const int directionWidth = (std::min)(scale(66), pageWidth / 7);
		const int progressWidth = (std::min)(scale(210), pageWidth / 3);
		const int pathWidth = (std::max)(scale(80), pageWidth - directionWidth - progressWidth - scale(24)) / 2;
		ListView_SetColumnWidth(m_queueList, 0, directionWidth);
		ListView_SetColumnWidth(m_queueList, 1, pathWidth);
		ListView_SetColumnWidth(m_queueList, 2, pathWidth);
		ListView_SetColumnWidth(m_queueList, 3, progressWidth);

		const int btnW = scale(104);
		int x = pageLeft;
		for (HWND control : {m_resumeButton, m_cancelButton, m_removeButton})
		{
			place(control, x, actionTop, btnW, rowHeight);
			x += btnW + gap;
		}
	}

	// Shared live progress bar & bottom status + utility buttons
	place(m_progressBar, margin, progressTop, contentWidth, progressHeight);
	const int utilityW = scale(88);
	const int utilityGroupW = 3 * utilityW + 2 * gap;
	const int statusW = (std::max)(scale(120), contentWidth - utilityGroupW - gap);
	place(m_statusLabel, margin, footerTop, statusW, footerHeight);
	const int utilityTop = footerTop + (footerHeight - rowHeight) / 2;
	int ux = width - margin - utilityGroupW;
	for (HWND control : {m_historyButton, m_detailsButton, m_disconnectButton})
	{
		place(control, ux, utilityTop, utilityW, rowHeight);
		ux += utilityW + gap;
	}
	if (defer != nullptr)
		EndDeferWindowPos(defer);
	RedrawWindow(m_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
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
		if (managed && !m_requireHostAuth)
		{
			m_initialDriveAutoEnterPending = true;
			setStatus(L"免远端授权模式已连接，正在加载远程磁盘列表（全磁盘免确认直传，含 C 盘）…");
			browsePage(L"", L"", true);
		}
		else if (managed && m_canSaveQueue)
		{
			setStatus(L"安全授权模式已连接：请点击「选择远程目录」由被控端授权目录，上传前亦需被控端确认。");
		}
		else
		{
			setStatus(text(!managed ? IDS_FILES_LEGACY : (m_canSaveQueue ? IDS_FILES_SELECT_OR_REFRESH : IDS_FILES_STORE_FAILED)));
		}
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
		m_allDrivesMode = false;
		m_initialDriveAutoEnterPending = false;
		m_remoteDrives.clear();
		m_remoteScope.clear();
		m_pageCursor.clear();
		m_nextCursor.clear();
		m_remote.directory.clear();
		m_requestedPath.clear();
		m_requestedCursor.clear();
		m_remote.entries.clear();
		ListView_DeleteAllItems(m_remote.list);
		populateUploadRemoteFolders();
		SetWindowTextW(m_remote.path, text(IDS_FILES_NO_FOLDER).c_str());
		populateRemoteCombo();
		updateTargetPrompt();
		updateProgressBar();
		setStatus(text(IDS_FILES_RECONNECT));
	}
	updateTabLabels();
	updateControls();
}

void RDSRemoteFilesPanel::setStatus(const std::wstring &status)
{
	if (m_statusLabel != nullptr && !status.empty())
		SetWindowTextW(m_statusLabel, status.c_str());
}

void RDSRemoteFilesPanel::requestFailed(const std::wstring &status)
{
	if (m_browsePending)
		populateRemoteCombo();
	m_browsePending = false;
	if (!m_automaticBrowse)
		setStatus(status);
	m_automaticBrowse = false;
	updateControls();
}

void RDSRemoteFilesPanel::populateLocalCombo()
{
	if (m_local.combo == nullptr)
		return;
	m_updatingCombos = true;
	SendMessageW(m_local.combo, CB_RESETCONTENT, 0, 0);
	m_local.comboPaths.clear();

	auto addItem = [this](const std::wstring &label, const std::wstring &path) -> int
	{
		if (path.empty())
			return -1;
		for (std::size_t index = 0; index < m_local.comboPaths.size(); ++index)
		{
			if (SamePathInsensitive(m_local.comboPaths[index], path))
				return static_cast<int>(index);
		}
		const int inserted = static_cast<int>(SendMessageW(
			m_local.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())));
		if (inserted >= 0)
			m_local.comboPaths.push_back(path);
		return inserted;
	};

	int selectedIndex = -1;
	if (!m_local.directory.empty())
		selectedIndex = addItem(L"当前目录：" + m_local.directory, m_local.directory);

	std::size_t subfolderCount = 0;
	for (const auto &entry : m_local.entries)
	{
		if (subfolderCount >= MAXIMUM_COMBO_SUBFOLDERS || !entry.directory)
			break;
		addItem(L"    └ [文件夹] " + entry.name, ChildPath(m_local.directory, entry.name));
		++subfolderCount;
	}

	struct RDSKnownEntry
	{
		const KNOWNFOLDERID *id;
		const wchar_t *label;
	};
	const std::array<RDSKnownEntry, 4> knownFolders{{
		{&FOLDERID_Desktop, L"桌面"},
		{&FOLDERID_Downloads, L"下载"},
		{&FOLDERID_Documents, L"文档"},
		{&FOLDERID_Pictures, L"图片"},
	}};
	for (const auto &known : knownFolders)
	{
		const std::wstring folder = KnownFolder(*known.id);
		if (!folder.empty())
			addItem(std::wstring(known.label) + L" (" + folder + L")", folder);
	}

	std::array<wchar_t, 512> drives{};
	const DWORD driveLength = GetLogicalDriveStringsW(static_cast<DWORD>(drives.size() - 1), drives.data());
	if (driveLength > 0 && driveLength < drives.size())
	{
		const wchar_t *cursor = drives.data();
		while (*cursor != L'\0')
		{
			const std::wstring drive(cursor);
			addItem(L"磁盘 " + drive, drive);
			cursor += drive.size() + 1;
		}
	}

	if (selectedIndex >= 0)
		SendMessageW(m_local.combo, CB_SETCURSEL, static_cast<WPARAM>(selectedIndex), 0);
	else if (!m_local.comboPaths.empty())
		SendMessageW(m_local.combo, CB_SETCURSEL, 0, 0);
	m_updatingCombos = false;
}

void RDSRemoteFilesPanel::populateRemoteCombo()
{
	if (m_remote.combo == nullptr)
		return;
	m_updatingCombos = true;
	SendMessageW(m_remote.combo, CB_RESETCONTENT, 0, 0);
	m_remote.comboPaths.clear();

	if (!m_hasListing)
	{
		const std::wstring placeholder = text(IDS_FILES_REMOTE_UNAVAILABLE);
		SendMessageW(m_remote.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(placeholder.c_str()));
		SendMessageW(m_remote.combo, CB_SETCURSEL, 0, 0);
		m_updatingCombos = false;
		return;
	}

	auto addRemoteItem = [this](const std::wstring &label, const std::wstring &relativePath) -> int
	{
		for (std::size_t index = 0; index < m_remote.comboPaths.size(); ++index)
		{
			if (SamePathInsensitive(m_remote.comboPaths[index], relativePath))
				return static_cast<int>(index);
		}
		const int inserted = static_cast<int>(SendMessageW(
			m_remote.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())));
		if (inserted >= 0)
			m_remote.comboPaths.push_back(relativePath);
		return inserted;
	};

	int selectedIndex = 0;
	if (m_allDrivesMode)
	{
		addRemoteItem(L"远程此电脑（全部磁盘）", L"");
		for (const auto &drive : m_remoteDrives)
		{
			const std::wstring driveLabel = L"磁盘 " + drive + L":\\（免授权直传）";
			const int idx = addRemoteItem(driveLabel, drive);
			if (SamePathInsensitive(m_remote.directory, drive))
				selectedIndex = idx;
		}
		if (!m_remote.directory.empty())
		{
			std::wstring accumulated;
			std::size_t start = 0;
			while (start < m_remote.directory.size())
			{
				const std::size_t slash = m_remote.directory.find_first_of(L"/\\", start);
				const std::wstring segment = slash == std::wstring::npos
					? m_remote.directory.substr(start)
					: m_remote.directory.substr(start, slash - start);
				if (!segment.empty())
				{
					accumulated = accumulated.empty() ? segment : (accumulated + L"\\" + segment);
					selectedIndex = addRemoteItem(formatRemoteDisplayPath(accumulated), accumulated);
				}
				if (slash == std::wstring::npos)
					break;
				start = slash + 1;
			}
		}
		if (!m_remote.directory.empty())
		{
			std::size_t subfolderCount = 0;
			for (const auto &entry : m_remote.entries)
			{
				if (!entry.directory)
					continue;
				if (subfolderCount >= MAXIMUM_COMBO_SUBFOLDERS)
					break;
				const std::wstring child = m_remote.directory + L"\\" + entry.name;
				addRemoteItem(L"    └ [文件夹] " + entry.name, child);
				++subfolderCount;
			}
		}
	}
	else
	{
		addRemoteItem(L"远程授权根目录 (/)", L"");
		if (!m_remote.directory.empty())
		{
			std::wstring accumulated;
			std::size_t start = 0;
			while (start < m_remote.directory.size())
			{
				const std::size_t slash = m_remote.directory.find_first_of(L"/\\", start);
				const std::wstring segment = slash == std::wstring::npos
					? m_remote.directory.substr(start)
					: m_remote.directory.substr(start, slash - start);
				if (!segment.empty())
				{
					accumulated = accumulated.empty() ? segment : (accumulated + L"/" + segment);
					selectedIndex = addRemoteItem(L"/" + accumulated, accumulated);
				}
				if (slash == std::wstring::npos)
					break;
				start = slash + 1;
			}
		}

		std::size_t subfolderCount = 0;
		for (const auto &entry : m_remote.entries)
		{
			if (!entry.directory)
				continue;
			if (subfolderCount >= MAXIMUM_COMBO_SUBFOLDERS)
				break;
			const std::wstring child = m_remote.directory.empty()
				? entry.name
				: (m_remote.directory + L"/" + entry.name);
			addRemoteItem(L"    └ [文件夹] " + entry.name, child);
			++subfolderCount;
		}
	}

	SendMessageW(m_remote.combo, CB_SETCURSEL, static_cast<WPARAM>(selectedIndex), 0);
	m_updatingCombos = false;
}

void RDSRemoteFilesPanel::handleLocalComboSelection()
{
	if (m_local.combo == nullptr)
		return;
	const LRESULT selected = SendMessageW(m_local.combo, CB_GETCURSEL, 0, 0);
	if (selected == CB_ERR || static_cast<std::size_t>(selected) >= m_local.comboPaths.size())
		return;
	const std::wstring target = m_local.comboPaths[static_cast<std::size_t>(selected)];
	if (!SamePathInsensitive(target, m_local.directory))
		refreshLocal(target);
}

void RDSRemoteFilesPanel::handleRemoteComboSelection()
{
	if (m_remote.combo == nullptr || !m_hasListing)
		return;
	const LRESULT selected = SendMessageW(m_remote.combo, CB_GETCURSEL, 0, 0);
	if (selected == CB_ERR || static_cast<std::size_t>(selected) >= m_remote.comboPaths.size())
		return;
	const std::wstring target = m_remote.comboPaths[static_cast<std::size_t>(selected)];
	if (!SamePathInsensitive(target, m_remote.directory))
		browse(target);
}

void RDSRemoteFilesPanel::updateProgressBar()
{
	if (m_progressBar == nullptr)
		return;
	int position = 0;
	if (m_activeId != 0 && m_activeRow < m_queue.size())
	{
		const auto &progress = m_queue[m_activeRow].progress;
		if (progress.totalBytes > 0)
		{
			const auto scaled = (progress.confirmedBytes * 1000ULL) / progress.totalBytes;
			position = static_cast<int>((std::min)(1000ULL, scaled));
		}
		else if (progress.state == RDSFileProgressState::CompletedFileProgressState)
		{
			position = 1000;
		}
	}
	SendMessageW(m_progressBar, PBM_SETPOS, static_cast<WPARAM>(position), 0);
}

void RDSRemoteFilesPanel::chooseLocalFolder()
{
	if (m_window == nullptr)
		return;
	const HWND owner = GetAncestor(m_window, GA_ROOT);
	const auto title = text(IDS_FILES_LOCAL_CHOOSE);
	std::wstring picked;
	if (PickFolderModern(owner, title, &picked))
	{
		if (!picked.empty() && m_window != nullptr)
			refreshLocal(picked);
		return;
	}
	BROWSEINFOW picker{};
	picker.hwndOwner = owner;
	picker.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
	picker.lpszTitle = title.c_str();
	PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&picker);
	if (item == nullptr)
		return;
	const bool opened = FileSystemPathFromIdList(item, &picked);
	CoTaskMemFree(item);
	if (opened && m_window != nullptr)
		refreshLocal(picked);
}

RDSRemoteFilesPanel::RDSLocalListing RDSRemoteFilesPanel::readLocalDirectory(
	const std::wstring &path, const std::atomic<bool> &cancelled)
{
	RDSLocalListing listing;
	if (cancelled.load() || !HasSafePathComponents(path, false))
		return listing;
	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
		return listing;
	WIN32_FIND_DATAW data{};
	const HANDLE search = FindFirstFileW(ChildPath(path, L"*").c_str(), &data);
	if (search == INVALID_HANDLE_VALUE)
	{
		listing.complete = GetLastError() == ERROR_FILE_NOT_FOUND;
		return listing;
	}
	const std::unique_ptr<void, decltype(&FindClose)> closeSearch(search, &FindClose);
	do
	{
		if (cancelled.load())
			return {};
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
			|| !IsSafeRemoteRelativePath(data.cFileName, false))
			continue;
		RDSFileEntry entry{};
		entry.name = data.cFileName;
		entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		if (!entry.directory)
			entry.size = FormatByteCount((static_cast<std::uint64_t>(data.nFileSizeHigh) << 32U) | data.nFileSizeLow);
		listing.entries.push_back(std::move(entry));
	} while (FindNextFileW(search, &data));
	if (GetLastError() != ERROR_NO_MORE_FILES || cancelled.load())
		return {};
	std::sort(listing.entries.begin(), listing.entries.end(), [](const RDSFileEntry &lhs, const RDSFileEntry &rhs)
	{
		return lhs.directory != rhs.directory ? lhs.directory : _wcsicmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
	});
	listing.complete = true;
	return listing;
}

void RDSRemoteFilesPanel::refreshLocal(const std::wstring &path)
{
	if (path.empty())
		return;
	if (m_localScan.valid())
	{
		if (!SamePathInsensitive(path, m_requestedLocalDirectory))
		{
			m_requestedLocalDirectory = path;
			m_cancelLocalScan->store(true);
		}
		return;
	}
	m_requestedLocalDirectory = path;
	try
	{
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		std::packaged_task<RDSLocalListing()> task([path, cancelled]() { return readLocalDirectory(path, *cancelled); });
		auto pending = task.get_future();
		std::thread(std::move(task)).detach();
		m_localScan = std::move(pending);
		m_cancelLocalScan = std::move(cancelled);
		SetWindowTextW(m_local.path, (text(IDS_FILES_READING) + L" " + path).c_str());
	}
	catch (const std::exception &)
	{
		setStatus(text(IDS_FILES_INVALID_LIST));
	}
	updateControls();
}

void RDSRemoteFilesPanel::pollLocalDirectory()
{
	if (!m_localScan.valid() || m_localScan.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return;
	RDSLocalListing listing;
	try
	{
		listing = m_localScan.get();
	}
	catch (const std::exception &)
	{
		listing.complete = false;
	}
	if (std::exchange(m_cancelLocalScan, nullptr)->load())
	{
		refreshLocal(m_requestedLocalDirectory);
		return;
	}
	if (listing.complete)
	{
		ListView_SetItemState(m_local.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
		m_local.directory = m_requestedLocalDirectory;
		m_local.entries = std::move(listing.entries);
		ListView_SetItemCountEx(m_local.list, static_cast<int>(m_local.entries.size()), 0);
		RedrawWindow(m_local.list, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
	}
	else
	{
		setStatus(text(IDS_FILES_INVALID_LIST));
	}
	SetWindowTextW(m_local.path, m_local.directory.empty() ? text(IDS_FILES_LOCAL_NO_FOLDER).c_str() : m_local.directory.c_str());
	populateLocalCombo();
	updateControls();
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
	bool allDrivesMode = false;
	if (!parseListing(rawListing, &path, &scope, &next, &entries, &limited, &allDrivesMode) || path != m_requestedPath)
	{
		requestFailed(text(IDS_FILES_INVALID_LIST));
		return;
	}
	m_browsePending = false;
	const bool automatic = std::exchange(m_automaticBrowse, false);
	if (m_remoteScope != scope || m_remote.directory != path)
		m_refreshRemoteListing = false;
	m_allDrivesMode = allDrivesMode;
	m_remote.directory = std::move(path);
	m_remote.entries = std::move(entries);
	m_remoteScope = std::move(scope);
	m_pageCursor = std::move(m_requestedCursor);
	m_nextCursor = std::move(next);
	m_hasListing = true;
	if (m_allDrivesMode && m_remote.directory.empty())
	{
		m_remoteDrives.clear();
		for (const auto &entry : m_remote.entries)
		{
			if (entry.directory && entry.name.size() == 1)
				m_remoteDrives.push_back(entry.name);
		}
	}
	SetWindowTextW(m_remote.path, formatRemoteDisplayPath(m_remote.directory).c_str());
	populateRemoteCombo();
	populateUploadRemoteFolders();
	updateTargetPrompt();
	showEntries(m_remote);
	RECT client{};
	if (GetClientRect(m_window, &client))
		layout(client.right, client.bottom);
	if (m_allDrivesMode && m_remote.directory.empty() && m_initialDriveAutoEnterPending)
	{
		m_initialDriveAutoEnterPending = false;
		std::wstring preferredDrive;
		for (const auto &drive : m_remoteDrives)
		{
			if (_wcsicmp(drive.c_str(), L"D") == 0)
			{
				preferredDrive = drive;
				break;
			}
			if (preferredDrive.empty() && !IsSystemDriveRelativePath(drive))
				preferredDrive = drive;
		}
		if (preferredDrive.empty() && !m_remoteDrives.empty())
			preferredDrive = m_remoteDrives.front();
		if (!preferredDrive.empty())
		{
			browsePage(preferredDrive, L"", true);
			return;
		}
	}
	if (!automatic)
	{
		if (m_allDrivesMode && m_remote.directory.empty())
		{
			if (m_remoteDrives.size() == 1U)
			{
				setStatus(L"当前在「远程此电脑」总览：仅检测到 1 个已就绪磁盘 " + m_remoteDrives.front()
					+ L":\\（空光驱/未就绪盘已自动跳过）。请双击该磁盘进入后再上传或下载。");
			}
			else
			{
				setStatus(L"当前在「远程此电脑」总览（共 " + std::to_wstring(m_remoteDrives.size())
					+ L" 个已就绪磁盘）。请双击具体磁盘进入后再上传或下载。");
			}
		}
		else
		{
			setStatus(text(limited ? IDS_FILES_LIMITED : IDS_FILES_DIRECTORY_READY));
		}
	}
	else if (m_allDrivesMode && !m_remote.directory.empty())
	{
		std::wstring readyMsg = L"已进入远程磁盘（免授权直传）；双击下方文件夹可直接逐级进入，无需反复展开下拉框。";
		if (m_remoteDrives.size() == 1U)
		{
			readyMsg += L"（远端仅检测到 1 个已就绪磁盘 " + m_remoteDrives.front()
				+ L":\\，空光驱/未就绪盘已跳过。）";
		}
		setStatus(readyMsg);
	}
}

void RDSRemoteFilesPanel::populateUploadRemoteFolders()
{
	m_uploadRemoteFolders.clear();
	if (m_uploadRemoteList == nullptr)
		return;
	const bool redraw = (GetWindowLongPtrW(m_uploadRemoteList, GWL_STYLE) & WS_VISIBLE) != 0;
	if (redraw)
		SendMessageW(m_uploadRemoteList, WM_SETREDRAW, FALSE, 0);
	ListView_DeleteAllItems(m_uploadRemoteList);
	if (m_hasListing)
	{
		const bool showDriveLabels = m_allDrivesMode && m_remote.directory.empty();
		std::wstring driveType = L"已就绪磁盘";
		std::wstring folderType = text(IDS_FILES_DIRECTORY);
		for (const auto &entry : m_remote.entries)
		{
			if (!entry.directory)
				continue;
			m_uploadRemoteFolders.push_back(entry);
			std::wstring displayName = showDriveLabels
				? (entry.name + L":\\（双击进入 · 免授权直传）")
				: entry.name;
			LVITEMW item{};
			item.mask = LVIF_TEXT;
			item.iItem = static_cast<int>(m_uploadRemoteFolders.size() - 1U);
			item.pszText = displayName.data();
			const int row = ListView_InsertItem(m_uploadRemoteList, &item);
			if (row < 0)
				break;
			ListView_SetItemText(m_uploadRemoteList, row, 1,
				showDriveLabels ? driveType.data() : folderType.data());
		}
	}
	if (redraw)
	{
		SendMessageW(m_uploadRemoteList, WM_SETREDRAW, TRUE, 0);
		RedrawWindow(m_uploadRemoteList, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
	}
}

void RDSRemoteFilesPanel::showEntries(RDSFilePane &pane)
{
	const bool redraw = (GetWindowLongPtrW(pane.list, GWL_STYLE) & WS_VISIBLE) != 0;
	if (redraw)
		SendMessageW(pane.list, WM_SETREDRAW, FALSE, 0);
	ListView_DeleteAllItems(pane.list);
	const bool showDriveLabels = (&pane == &m_remote) && m_allDrivesMode && m_remote.directory.empty();
	std::wstring folder = text(IDS_FILES_DIRECTORY);
	std::wstring file = text(IDS_FILES_FILE);
	std::wstring driveType = L"本地磁盘";
	for (std::size_t index = 0; index < pane.entries.size(); ++index)
	{
		auto &entry = pane.entries[index];
		std::wstring displayName = showDriveLabels
			? (entry.name + L":\\（免授权直传）")
			: entry.name;
		LVITEMW item{};
		item.mask = LVIF_TEXT;
		item.iItem = static_cast<int>(index);
		item.pszText = displayName.data();
		const int row = ListView_InsertItem(pane.list, &item);
		if (row < 0)
			break;
		ListView_SetItemText(pane.list, row, 1,
			showDriveLabels ? driveType.data() : (entry.directory ? folder.data() : file.data()));
		if (!entry.directory)
		{
			std::wstring formattedSize = FormatSizeText(entry.size);
			ListView_SetItemText(pane.list, row, 2, formattedSize.data());
		}
	}
	if (redraw)
	{
		SendMessageW(pane.list, WM_SETREDRAW, TRUE, 0);
		RedrawWindow(pane.list, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
	}
	updateControls();
}

bool RDSRemoteFilesPanel::parseListing(const std::wstring &raw, std::wstring *path, std::wstring *scope,
	std::wstring *next, std::vector<RDSFileEntry> *entries, bool *limited, bool *allDrivesMode) const
{
	*allDrivesMode = false;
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
		if (line.substr(0, 2) == L"M\t" && entries->empty() && !scope->empty())
		{
			if (line.substr(2) == L"DRIVES")
				*allDrivesMode = true;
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
	const auto browseLabel = !m_hasListing
		? (m_browsePending ? (m_requireHostAuth ? IDS_FILES_WAIT_AUTHORIZATION : IDS_FILES_READING) : IDS_FILES_BROWSE)
		: (m_browsePending ? IDS_FILES_READING : IDS_FILES_REFRESH);
	SetWindowTextW(m_remote.choose, text(browseLabel).c_str());
	EnableWindow(m_remote.choose, canBrowse);
	EnableWindow(m_remote.combo, canBrowse && m_hasListing);
	EnableWindow(m_uploadRemoteList, canBrowse && m_hasListing);
	EnableWindow(m_remote.up, canBrowse && m_hasListing && !m_remote.directory.empty());
	EnableWindow(m_remotePastePath, canBrowse && m_hasListing);
	EnableWindow(m_remoteSelectAll, m_hasListing && !m_remote.entries.empty());
	ShowWindow(m_nextPage, (m_activeTab == TAB_UPLOAD || m_activeTab == TAB_DOWNLOAD)
		&& m_managed && !m_nextCursor.empty() ? SW_SHOW : SW_HIDE);
	EnableWindow(m_nextPage, canBrowse && m_managed && !m_nextCursor.empty());
	EnableWindow(m_local.up, !m_local.directory.empty()
		&& std::filesystem::path(m_local.directory).has_relative_path());
	EnableWindow(m_local.refresh, !m_local.directory.empty());
	EnableWindow(m_localSelectAll, !m_local.entries.empty() && !m_localScan.valid());
	const bool canTransfer = m_ready && !m_browsePending && !m_localScan.valid();
	const bool atVirtualDriveRoot = m_allDrivesMode && m_remote.directory.empty();
	EnableWindow(m_downloadButton, canTransfer && !atVirtualDriveRoot && selectedRemote != 0
		&& (m_managed ? canQueue && !m_local.directory.empty() : selectedRemote == 1));
	EnableWindow(m_uploadFolderButton, canTransfer && !atVirtualDriveRoot && m_managed && canQueue
		&& !m_local.directory.empty() && std::filesystem::path(m_local.directory).has_relative_path());
	EnableWindow(m_sendButton, canTransfer && !atVirtualDriveRoot && selectedLocal != 0
		&& (m_managed ? canQueue : selectedLocal == 1));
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
	updateTargetHint();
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
		{
			if (m_hasListing)
				setStatus(text(IDS_FILES_LOADING));
			else if (m_requireHostAuth)
				setStatus(text(IDS_FILES_AUTHORIZATION_PENDING));
			else
				setStatus(L"正在读取远程磁盘与目录（免授权直传）…");
		}
	}
	else if (!automatic)
	{
		populateRemoteCombo();
		handleActionResult(result, status);
	}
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

void RDSRemoteFilesPanel::openSelectedUploadRemoteFolder()
{
	if (m_uploadRemoteList == nullptr)
		return;
	const int index = ListView_GetNextItem(m_uploadRemoteList, -1, LVNI_SELECTED);
	if (index < 0 || static_cast<std::size_t>(index) >= m_uploadRemoteFolders.size())
		return;
	const auto path = ChildPath(m_remote.directory, m_uploadRemoteFolders[static_cast<std::size_t>(index)].name);
	browse(path);
}

void RDSRemoteFilesPanel::pasteLocalPath()
{
	const std::wstring raw = ReadClipboardPathText(m_window);
	if (raw.empty())
	{
		setStatus(L"剪贴板为空：请先复制本地文件夹路径（例如 D:\\vs2022application\\Common7\\IDE\\Remote Debugger\\x64），再点「粘贴路径」。");
		return;
	}
	std::error_code ec;
	std::filesystem::path target(raw);
	if (std::filesystem::is_regular_file(target, ec))
		target = target.parent_path();
	if (target.empty() || !std::filesystem::is_directory(target, ec))
	{
		setStatus(L"剪贴板中的本地路径不存在或不是文件夹：" + raw);
		return;
	}
	refreshLocal(target.wstring());
	setStatus(L"已跳转到本地目录：" + target.wstring());
}

void RDSRemoteFilesPanel::pasteRemotePath()
{
	if (!m_ready || m_browsePending || !m_hasListing)
		return;
	std::wstring raw = ReadClipboardPathText(m_window);
	if (raw.empty())
	{
		setStatus(L"剪贴板为空：请先复制远端路径（例如 C:\\Users\\wps\\Desktop），再点「粘贴路径」。");
		return;
	}
	std::replace(raw.begin(), raw.end(), L'/', L'\\');
	while (raw.size() > 1U && raw.back() == L'\\' && !(raw.size() == 3U && raw[1] == L':'))
		raw.pop_back();
	std::wstring normalized;
	if (m_allDrivesMode)
	{
		if (raw.size() >= 2U && std::iswalpha(raw[0]) && raw[1] == L':')
		{
			normalized.push_back(static_cast<wchar_t>(std::towupper(raw[0])));
			std::size_t restStart = 2U;
			while (restStart < raw.size() && raw[restStart] == L'\\')
				++restStart;
			if (restStart < raw.size())
			{
				normalized.push_back(L'\\');
				normalized += raw.substr(restStart);
			}
		}
		else
		{
			while (!raw.empty() && raw.front() == L'\\')
				raw.erase(raw.begin());
			normalized = raw;
		}
	}
	else
	{
		while (!raw.empty() && raw.front() == L'\\')
			raw.erase(raw.begin());
		std::replace(raw.begin(), raw.end(), L'\\', L'/');
		normalized = raw;
	}
	browse(normalized);
}

void RDSRemoteFilesPanel::selectAllEntries(RDSFilePane &pane)
{
	if (pane.list == nullptr || pane.entries.empty())
		return;
	const int count = ListView_GetItemCount(pane.list);
	if (count <= 0)
		return;
	const UINT selected = ListView_GetSelectedCount(pane.list);
	const UINT nextState = (selected == static_cast<UINT>(count)) ? 0U : LVIS_SELECTED;
	ListView_SetItemState(pane.list, -1, nextState, LVIS_SELECTED);
	SetFocus(pane.list);
	updateControls();
	setStatus(nextState != 0U
		? (L"已全选当前目录全部 " + std::to_wstring(count) + L" 项（支持 Ctrl+A 快捷全选）。")
		: L"已取消全选。");
}

void RDSRemoteFilesPanel::enqueueCurrentLocalFolder()
{
	if (!m_ready || !m_managed || m_browsePending || m_localScan.valid() || m_local.directory.empty())
		return;
	std::filesystem::path folder(m_local.directory);
	if (!folder.has_relative_path())
	{
		setStatus(L"请先进入具体的子文件夹后再点击「上传整夹」（不支持直接上传整个磁盘根目录）。");
		return;
	}
	if (m_allDrivesMode && m_remote.directory.empty())
	{
		setStatus(L"请先在下方选择一个具体的远程磁盘（如 C:\\）后再点击「上传整夹」。");
		return;
	}
	RDSFileJob job{};
	job.upload = true;
	job.directory = true;
	job.source = m_local.directory;
	job.scope = m_remoteScope;
	enqueueJobs({std::move(job)}, m_remote.directory);
}

void RDSRemoteFilesPanel::enqueueSelected(bool upload)
{
	if (!m_ready || m_browsePending || m_localScan.valid())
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
	if (jobs.front().upload && m_allDrivesMode && directory.empty())
	{
		setStatus(L"请先在下方选择一个具体的远程磁盘（如 C:\\）后再上传。");
		return;
	}
	const auto previousCount = m_queue.size();
	const bool hadPending = m_activeId != 0 || m_queueRunning
		|| std::any_of(m_queue.begin(), m_queue.end(), [this](const RDSQueuedFile &job)
	{
		return job.progress.state == RDSFileProgressState::IdleFileProgressState && job.job.scope == m_remoteScope;
	});
	const bool upload = jobs.front().upload;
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
	const std::size_t addedCount = m_queue.size() - previousCount;
	updateQueueList();
	if (upload && m_requireHostAuth)
	{
		setStatus(L"已加入上传队列（新增 " + std::to_wstring(addedCount)
			+ L" 项，安全授权模式，等待被控端确认）…");
	}
	else
	{
		setStatus(L"已加入传输队列（新增 " + std::to_wstring(addedCount)
			+ L" 项，免授权直传），正在自动传输。可切换到「传输队列」查看进度或暂停。");
	}
	if (!hadPending)
		resumeQueue(false);
}

bool RDSRemoteFilesPanel::canDrop() const
{
	return m_ready && m_managed && m_canSaveQueue && !m_remoteScope.empty() && !m_browsePending && !m_localScan.valid();
}

bool RDSRemoteFilesPanel::isTransferDropTarget(bool upload, POINT point) const
{
	const auto &destination = upload ? m_remote : m_local;
	if (!canDrop() || m_activeTab != (upload ? TAB_UPLOAD : TAB_DOWNLOAD)
		|| (!upload && destination.directory.empty()))
		return false;

	const HWND action = upload ? m_sendButton : m_downloadButton;
	RECT title{}, button{}, target{};
	if (!GetWindowRect(m_targetTitle, &title) || !GetWindowRect(action, &button))
		return false;
	UnionRect(&target, &title, &button);
	if (upload && m_uploadRemoteList != nullptr && IsWindowVisible(m_uploadRemoteList))
	{
		RECT folderListRect{};
		if (GetWindowRect(m_uploadRemoteList, &folderListRect))
			UnionRect(&target, &target, &folderListRect);
	}
	ClientToScreen(m_window, &point);
	return PtInRect(&target, point) != FALSE;
}

void RDSRemoteFilesPanel::setDropTargetHovered(bool hovered)
{
	if (m_dropTargetHovered == hovered)
		return;
	m_dropTargetHovered = hovered;
	InvalidateRect(m_targetTitle, nullptr, TRUE);
	InvalidateRect(m_sendButton, nullptr, FALSE);
	InvalidateRect(m_downloadButton, nullptr, FALSE);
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
	setDropTargetHovered(false);
	if (GetCapture() == m_window)
		ReleaseCapture();
}

void RDSRemoteFilesPanel::acceptDrop(POINT point)
{
	if (m_dragJobs.empty())
		return;
	auto jobs = std::move(m_dragJobs);
	endDrag();
	const bool upload = jobs.front().upload;
	if (isTransferDropTarget(upload, point))
	{
		std::wstring directory = upload ? m_remote.directory : m_local.directory;
		if (upload && m_uploadRemoteList != nullptr && IsWindowVisible(m_uploadRemoteList))
		{
			LVHITTESTINFO hit{};
			hit.pt = point;
			MapWindowPoints(m_window, m_uploadRemoteList, &hit.pt, 1);
			const int row = ListView_SubItemHitTest(m_uploadRemoteList, &hit);
			if (row >= 0 && static_cast<std::size_t>(row) < m_uploadRemoteFolders.size())
				directory = ChildPath(directory, m_uploadRemoteFolders[static_cast<std::size_t>(row)].name);
		}
		enqueueJobs(std::move(jobs), directory);
	}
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
	if (!canDrop())
	{
		setStatus(text(IDS_FILES_DROP_TARGET));
		return;
	}
	std::wstring directory = m_remote.directory;
	if (IsWindowVisible(m_remote.list))
	{
		LVHITTESTINFO hit{};
		hit.pt = point;
		MapWindowPoints(m_window, m_remote.list, &hit.pt, 1);
		const int row = ListView_SubItemHitTest(m_remote.list, &hit);
		if (row >= 0 && static_cast<std::size_t>(row) < m_remote.entries.size() && m_remote.entries[row].directory)
			directory = ChildPath(directory, m_remote.entries[row].name);
	}
	else if (m_uploadRemoteList != nullptr && IsWindowVisible(m_uploadRemoteList))
	{
		LVHITTESTINFO hit{};
		hit.pt = point;
		MapWindowPoints(m_window, m_uploadRemoteList, &hit.pt, 1);
		const int row = ListView_SubItemHitTest(m_uploadRemoteList, &hit);
		if (row >= 0 && static_cast<std::size_t>(row) < m_uploadRemoteFolders.size())
			directory = ChildPath(directory, m_uploadRemoteFolders[static_cast<std::size_t>(row)].name);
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
	updateTabLabels();
	updateProgressBar();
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
	{
		const std::uint64_t percent = progress.totalBytes > 0
			? (std::min)(100ULL, (progress.confirmedBytes * 100ULL) / progress.totalBytes)
			: 0ULL;
		state = std::to_wstring(percent) + L"% (" + FormatByteCount(progress.confirmedBytes)
			+ L" / " + FormatByteCount(progress.totalBytes) + L")";
		break;
	}
	case RDSFileProgressState::CompletedFileProgressState:
		state = text(IDS_FILES_QUEUE_COMPLETED);
		break;
	case RDSFileProgressState::FailedFileProgressState:
		state = text(IDS_FILES_QUEUE_FAILED);
		if (!progress.error.empty())
		{
			std::wstring summary = progress.error;
			constexpr std::wstring_view ABORT_PREFIX = L"文件传输已中止：";
			if (summary.size() > ABORT_PREFIX.size() && summary.compare(0, ABORT_PREFIX.size(), ABORT_PREFIX) == 0)
				summary.erase(0, ABORT_PREFIX.size());
			if (summary.size() > 36U)
				summary = summary.substr(0, 35U) + L"…";
			state += L" · " + summary;
		}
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
	updateProgressBar();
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
	pollLocalDirectory();
	if (!m_ready || !m_managed || (!m_queueRunning && m_activeId == 0
		&& (!m_refreshRemoteListing || m_browsePending || !m_hasListing)
		&& (m_refreshLocalDirectory.empty() || m_localScan.valid())))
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
			auto &previous = m_queue[m_activeRow].progress;
			if (previous.state != progress.state || previous.confirmedBytes != progress.confirmedBytes
				|| previous.totalBytes != progress.totalBytes)
			{
				previous = progress;
				updateQueueRow(m_activeRow);
				updateProgressBar();
			}
			return;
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
	if (!m_refreshLocalDirectory.empty() && !m_queueRunning && m_activeId == 0 && !m_localScan.valid())
	{
		const auto directory = std::exchange(m_refreshLocalDirectory, {});
		if (SamePathInsensitive(directory, m_local.directory))
			refreshLocal(directory);
	}
	if (m_refreshRemoteListing && m_hasListing && !m_queueRunning && m_activeId == 0 && !m_browsePending)
	{
		m_refreshRemoteListing = false;
		browsePage(m_remote.directory, m_pageCursor, true);
	}
	updateProgressBar();
	updateControls();
}

void RDSRemoteFilesPanel::finishQueueJob(std::size_t row, const RDSFileProgress &progress)
{
	auto &entry = m_queue[row];
	entry.progress = progress;
	updateQueueRow(row);
	updateTabLabels();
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
	if (!job.upload && SamePathInsensitive(job.destination, m_local.directory))
		m_refreshLocalDirectory = m_local.directory;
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
