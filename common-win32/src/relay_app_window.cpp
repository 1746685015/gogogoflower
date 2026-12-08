/*
 * File: relay_app_window.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the native Win32 Relay connection window.
 * SPDX-License-Identifier: MIT
 */

#include "remote/relay_app_window.h"
#include "remote/remote_files_panel.h"
#include "remote/task_protocol.h"

#include <windows.h>
#include <VersionHelpers.h>
#include <commctrl.h>
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "remote/com_apartment.h"
#include "remote/connection_details.h"
#include "remote/connection_details_ids.h"
#include "remote/device_access.h"
#include "remote/diagnostics.h"
#include "remote/loopback_bridge.h"
#include "remote/pairing_token.h"
#include "remote/persistent_config.h"
#include "remote/process_privilege.h"
#include "remote/session_ui_text.h"
#include "remote/shell_path.h"
#include "remote/scoped_display_dpi.h"
#include "remote/trusted_device_store.h"
#include "remote/win32_ui_chrome.h"

namespace
{
constexpr wchar_t WINDOW_CLASS_NAME[] = L"RDSRelayApplicationWindow";
constexpr wchar_t FULLSCREEN_BASKET_CLASS_NAME[] = L"RDSFullscreenToolbarBasket";
constexpr UINT RELAY_EVENT_MESSAGE = WM_APP + 1U;
constexpr UINT RELAY_INVITATION_MESSAGE = WM_APP + 2U;
constexpr UINT RELAY_CONTROL_MESSAGE = WM_APP + 3U;
constexpr UINT RELAY_TASK_MESSAGE = WM_APP + 4U;
constexpr UINT RELAY_DATA_OFFER_MESSAGE = WM_APP + 5U;
constexpr UINT_PTR CONTROL_LEASE_TIMER_ID = 1U;
constexpr UINT CONTROL_LEASE_TIMER_INTERVAL_MILLISECONDS = 25U;
constexpr UINT_PTR REGISTRATION_RETRY_TIMER_ID = 2U;
constexpr UINT_PTR DEVICE_ACCESS_RENEWAL_TIMER_ID = 3U;
constexpr UINT_PTR FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID = 4U;
constexpr UINT FULLSCREEN_BASKET_AUTOHIDE_MS = 3500U;
constexpr int FULLSCREEN_BASKET_PIN_CMD = 1091;
constexpr int FULLSCREEN_BASKET_TOGGLE_CMD = 1092;
constexpr COLORREF VIEWER_TOOLBAR_BG = RGB(248, 250, 252);
constexpr COLORREF VIEWER_TOOLBAR_BORDER = RGB(226, 232, 240);
constexpr COLORREF VIEWER_CANVAS_BG = RGB(244, 246, 249);
constexpr UINT DEVICE_ACCESS_RENEWAL_MILLISECONDS = 60U * 1000U;
constexpr auto TEMPORARY_DEVICE_ACCESS_LIFETIME = std::chrono::minutes(5);
constexpr UINT REGISTRATION_RETRY_BASE_DELAY_MILLISECONDS = 2000U;
constexpr UINT REGISTRATION_RETRY_MAX_DELAY_MILLISECONDS = 16000U;
constexpr unsigned int MAXIMUM_REGISTRATION_RETRIES = 6U;
constexpr int CONNECT_CONTROL_ID = 1001;
constexpr int CONTROL_PERMISSION_ID = 1002;
constexpr int SUBMIT_COMMAND_ID = 1003;
constexpr int COMMAND_EDIT_ID = 1004;
constexpr int FULLSCREEN_CONTROL_ID = 1005;
constexpr int CONNECTION_DETAILS_CONTROL_ID = 1006;
constexpr int WHITEBOARD_CONTROL_ID = 1007;
constexpr int CLEAR_WHITEBOARD_CONTROL_ID = 1008;
constexpr int QUICK_FILE_CONTROL_ID = 1009;
constexpr int QUICK_DISPLAY_CONTROL_ID = 1010;
constexpr int QUICK_TERMINAL_CONTROL_ID = 1011;
constexpr int TOGGLE_DRAWER_CONTROL_ID = 1012;
constexpr int QUALITY_CONTROL_ID = 1013;
constexpr int WALLPAPER_CONTROL_ID = 1014;
constexpr int CURSOR_CONTROL_ID = 1015;
constexpr int QUICK_RECORD_CONTROL_ID = 1016;
constexpr int QUICK_DIAGNOSTICS_CONTROL_ID = 1017;
constexpr int COPY_AI_PROMPT_CONTROL_ID = 1018;
constexpr int QUICK_BATCH_CONTROL_ID = 1019;
constexpr int WINDOWED_BASKET_TOGGLE_ID = 1020;
constexpr int SHOW_LAUNCHER_CONTROL_ID = 1021;
constexpr int SCALE_MODE_CONTROL_ID = 1022;
constexpr int LOG_VIEW_SWITCH_ID = 1023;
constexpr int REMOTE_AUDIO_CONTROL_ID = 1024;
constexpr int COMMAND_HISTORY_PREV_CMD = 1093;
constexpr int COMMAND_HISTORY_NEXT_CMD = 1094;
constexpr int COMMAND_CLEAR_LOG_CMD = 1095;
constexpr int FULLSCREEN_SHORTCUT_ID = 1;
constexpr UINT_PTR COMMAND_EDIT_SUBCLASS_ID = 101U;
constexpr UINT_PTR LOG_EDIT_SUBCLASS_ID = 102U;
constexpr std::size_t MAXIMUM_LOG_EDIT_CHARS = 262144U;
constexpr std::size_t TRIM_LOG_EDIT_THRESHOLD = 200000U;
constexpr int EXIT_MENU_ID = 2001;
constexpr int CONNECT_MENU_ID = 2002;
constexpr int DISCONNECT_MENU_ID = 2003;
constexpr int ABOUT_MENU_ID = 2004;
constexpr int SEND_FILE_MENU_ID = 2005;
constexpr int REQUEST_DIAGNOSTICS_MENU_ID = 2006;
constexpr int CYCLE_DISPLAY_MENU_ID = 2007;
constexpr int TOGGLE_RECORDING_MENU_ID = 2008;
constexpr int SAVE_PAIRING_MENU_ID = 2009;
constexpr int FORGET_PAIRING_MENU_ID = 2010;
constexpr int ENABLE_STARTUP_MENU_ID = 2011;
constexpr int DISABLE_STARTUP_MENU_ID = 2012;
constexpr int TOGGLE_TERMINAL_MENU_ID = 2013;
constexpr int OFFER_BACKUP_MENU_ID = 2014;
constexpr int BROWSE_REMOTE_FILES_MENU_ID = 2015;
constexpr int DOWNLOAD_REMOTE_FILE_MENU_ID = 2016;
constexpr int GENERATE_PAIRING_TOKEN_MENU_ID = 2017;
constexpr int COPY_PAIRING_TOKEN_MENU_ID = 2018;
constexpr int VIEW_TRUSTED_DEVICES_MENU_ID = 2019;
constexpr int REVOKE_TRUSTED_DEVICES_MENU_ID = 2020;
constexpr int CANCEL_FILE_TASKS_MENU_ID = 2021;
constexpr int RESTART_ELEVATED_MENU_ID = 2022;
constexpr int REGISTRATION_RECOVERY_MENU_ID = 2023;
constexpr int CANCEL_EXECUTION_MENU_ID = 2024;
constexpr int RDP_BACKEND_AUTO_MENU_ID = 2025;
constexpr int RDP_BACKEND_DIRECT_MENU_ID = 2026;
constexpr int RDP_BACKEND_LOOPBACK_MENU_ID = 2027;
constexpr int SUBMIT_RDP_BATCH_MENU_ID = 2028;
constexpr int COPY_AI_PROMPT_MENU_ID = 2029;
constexpr int SEND_BATCH_FILE_MENU_ID = 2030;
constexpr wchar_t PERSISTED_ONE_TIME_TOKEN_MARKER[] = L"ONE_TIME_TOKEN";

struct RDSRdpBackendMenuItem
{
	UINT id;
	const wchar_t *label;
	remote::RDSRdpBackendPolicy policy;
};

constexpr RDSRdpBackendMenuItem RDP_BACKEND_MENU_ITEMS[] = {
	{RDP_BACKEND_AUTO_MENU_ID, L"RDP 传输后端：自动（推荐）", remote::RDSRdpBackendPolicy::AutomaticRdpBackendPolicy},
	{RDP_BACKEND_DIRECT_MENU_ID, L"RDP 传输后端：Direct COM", remote::RDSRdpBackendPolicy::DirectOnlyRdpBackendPolicy},
	{RDP_BACKEND_LOOPBACK_MENU_ID, L"RDP 传输后端：回环兼容模式", remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy},
};

struct RDSRelayInvitationEvent
{
	remote::RDSRelaySessionId sessionId;
	std::vector<std::uint8_t> invitation;
};

struct RDSRelayDataOfferEvent
{
	remote::RDSRelaySessionId sessionId;
	remote::RDSDataOffer offer;
};

struct RDSRelayControlEvent
{
	remote::RDSRelayMessageType messageType;
	remote::RDSRelaySessionId sessionId;
};

struct RDSRelayTaskEvent
{
	remote::RDSRelayMessageType messageType;
	std::uint64_t requestId;
	remote::RDSRelaySessionId sessionId;
	std::vector<std::uint8_t> payload;
};

std::wstring WindowText(HWND window)
{
	const int length = GetWindowTextLengthW(window);
	if (length <= 0)
		return std::wstring();

	std::vector<wchar_t> buffer(static_cast<std::size_t>(length) + 1U, L'\0');
	if (GetWindowTextW(window, buffer.data(), static_cast<int>(buffer.size())) <= 0)
		return std::wstring();
	return std::wstring(buffer.data());
}

std::wstring NormalizeLogLineEndings(const std::wstring &input)
{
	std::wstring normalized;
	normalized.reserve(input.size() + 8U);
	for (std::size_t index = 0; index < input.size(); ++index)
	{
		const wchar_t ch = input[index];
		if (ch == L'\r')
		{
			if (index + 1U < input.size() && input[index + 1U] == L'\n')
				++index;
			normalized += L"\r\n";
		}
		else if (ch == L'\n')
		{
			normalized += L"\r\n";
		}
		else
		{
			normalized.push_back(ch);
		}
	}
	while (normalized.size() >= 2U
		&& normalized[normalized.size() - 2U] == L'\r'
		&& normalized[normalized.size() - 1U] == L'\n')
	{
		normalized.resize(normalized.size() - 2U);
	}
	return normalized;
}

LRESULT CALLBACK CommandEditSubclassProc(
	HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
	UINT_PTR subclassId, DWORD_PTR referenceData)
{
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &CommandEditSubclassProc, subclassId);
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}
	if (message == WM_KEYDOWN && wordParameter == VK_RETURN)
	{
		const HWND owner = reinterpret_cast<HWND>(referenceData);
		if (owner != nullptr)
			PostMessageW(owner, WM_COMMAND, MAKEWPARAM(SUBMIT_COMMAND_ID, BN_CLICKED), 0);
		return 0;
	}
	if (message == WM_KEYDOWN && (wordParameter == VK_UP || wordParameter == VK_DOWN))
	{
		const HWND owner = reinterpret_cast<HWND>(referenceData);
		if (owner != nullptr)
		{
			const int cmd = wordParameter == VK_UP ? COMMAND_HISTORY_PREV_CMD : COMMAND_HISTORY_NEXT_CMD;
			PostMessageW(owner, WM_COMMAND, MAKEWPARAM(cmd, BN_CLICKED), 0);
		}
		return 0;
	}
	if (message == WM_KEYDOWN && wordParameter == 'L' && (GetKeyState(VK_CONTROL) & 0x8000) != 0)
	{
		const HWND owner = reinterpret_cast<HWND>(referenceData);
		if (owner != nullptr)
			PostMessageW(owner, WM_COMMAND, MAKEWPARAM(COMMAND_CLEAR_LOG_CMD, BN_CLICKED), 0);
		return 0;
	}
	if (message == WM_CHAR && (wordParameter == L'\r' || wordParameter == 12))
		return 0;
	return DefSubclassProc(window, message, wordParameter, longParameter);
}

LRESULT CALLBACK LogEditSubclassProc(
	HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
	UINT_PTR subclassId, DWORD_PTR referenceData)
{
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &LogEditSubclassProc, subclassId);
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}
	// If the user clicks the large read-only terminal output area and starts typing a command,
	// seamlessly redirect keyboard input to the active command input box.
	if (message == WM_CHAR && wordParameter >= 0x20U && (GetKeyState(VK_CONTROL) & 0x8000) == 0)
	{
		const HWND commandEdit = reinterpret_cast<HWND>(referenceData);
		if (commandEdit != nullptr && IsWindowVisible(commandEdit) && IsWindowEnabled(commandEdit))
		{
			SetFocus(commandEdit);
			PostMessageW(commandEdit, WM_CHAR, wordParameter, longParameter);
			return 0;
		}
	}
	return DefSubclassProc(window, message, wordParameter, longParameter);
}

void ApplyFont(HWND window, HFONT font)
{
	SendMessageW(
		window,
		WM_SETFONT,
		reinterpret_cast<WPARAM>(font != nullptr ? font : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT))),
		TRUE);
}

HFONT CreateUiFont(int dpi)
{
	return CreateFontW(
		-MulDiv(9, dpi, 72),
		0,
		0,
		0,
		FW_NORMAL,
		FALSE,
		FALSE,
		FALSE,
		DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS,
		CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE,
		L"Microsoft YaHei UI");
}

HFONT CreateMonoFont(int dpi)
{
	return CreateFontW(
		-MulDiv(9, dpi, 72),
		0,
		0,
		0,
		FW_NORMAL,
		FALSE,
		FALSE,
		FALSE,
		DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS,
		CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY,
		FIXED_PITCH | FF_MODERN,
		L"Consolas");
}

void MarkFullscreenWindow(HWND window, bool fullscreen)
{
	ITaskbarList2 *taskbar = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbar))))
	{
		if (SUCCEEDED(taskbar->HrInit()))
			taskbar->MarkFullscreenWindow(window, fullscreen ? TRUE : FALSE);
		taskbar->Release();
	}
}

void ApplyCaptureExclusion(HWND window, bool exclude)
{
	if (window == nullptr || !IsWindow(window) || IsWindows10OrGreater() == FALSE)
		return;
	const HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (user32 == nullptr)
		return;
	using SetAffinityFn = BOOL (WINAPI *)(HWND, DWORD);
	const auto setAffinity = reinterpret_cast<SetAffinityFn>(
		GetProcAddress(user32, "SetWindowDisplayAffinity"));
	if (setAffinity == nullptr)
		return;
	constexpr DWORD WDA_NONE_VALUE = 0x00000000U;
	constexpr DWORD WDA_EXCLUDEFROMCAPTURE_VALUE = 0x00000011U;
	// Safe no-op on Win10 < 2004 (returns FALSE without affecting visibility).
	(void)setAffinity(window, exclude ? WDA_EXCLUDEFROMCAPTURE_VALUE : WDA_NONE_VALUE);
}

std::wstring HresultMessage(const wchar_t *operation, HRESULT result)
{
	std::wostringstream message;
	message << operation << L" failed with HRESULT 0x"
		<< std::hex << std::uppercase << static_cast<unsigned long>(result) << L".";
	return message.str();
}

const wchar_t *RelayStageName(remote::RDSRelayConnectionStage stage)
{
	switch (stage)
	{
	case remote::RDSRelayConnectionStage::TcpConnectingRelayConnectionStage:
		return L"tcp_connect";
	case remote::RDSRelayConnectionStage::TlsAuthenticatingRelayConnectionStage:
		return L"tls_auth";
	case remote::RDSRelayConnectionStage::HelloNegotiatingRelayConnectionStage:
		return L"hello";
	case remote::RDSRelayConnectionStage::RegisteringRelayConnectionStage:
		return L"pairing_auth";
	case remote::RDSRelayConnectionStage::WaitingForPeerRelayConnectionStage:
		return L"waiting_peer";
	case remote::RDSRelayConnectionStage::PairedRelayConnectionStage:
		return L"paired";
	case remote::RDSRelayConnectionStage::ClosingRelayConnectionStage:
		return L"closing";
	case remote::RDSRelayConnectionStage::ClosedRelayConnectionStage:
		return L"closed";
	default:
		return L"idle";
	}
}

std::wstring AnonymousSessionPrefix(const remote::RDSRelaySessionId &sessionId)
{
	if (sessionId == remote::RDSRelaySessionId())
		return L"none";
	std::wostringstream prefix;
	prefix << std::hex << std::setfill(L'0');
	for (std::size_t index = 0; index < 4U; ++index)
		prefix << std::setw(2) << static_cast<unsigned int>(sessionId[index]);
	return prefix.str();
}

std::wstring FormatRelayEvent(const remote::RDSRelayEvent &event)
{
	if (event.stage == remote::RDSRelayConnectionStage::IdleRelayConnectionStage)
		return event.message;
	std::wostringstream formatted;
	formatted << L"[stage=" << RelayStageName(event.stage)
		<< L" result=";
	if (!event.stageCompleted)
		formatted << L"started";
	else if (event.errorCode == ERROR_SUCCESS)
		formatted << L"ok";
	else
		formatted << L"error";
	formatted << L" duration_ms=" << event.durationMilliseconds;
	if (event.errorCode != ERROR_SUCCESS)
		formatted << L" error=" << event.errorCode;
	if (event.sessionId != remote::RDSRelaySessionId())
		formatted << L" session=" << AnonymousSessionPrefix(event.sessionId);
	formatted << L"] " << event.message;
	return formatted.str();
}

bool CopyUnicodeTextToClipboard(HWND owner, const std::wstring &text)
{
	if (text.empty())
		return false;
	const SIZE_T byteCount = (text.size() + 1U) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, byteCount);
	if (memory == nullptr)
		return false;
	void *destination = GlobalLock(memory);
	if (destination == nullptr)
	{
		GlobalFree(memory);
		return false;
	}
	CopyMemory(destination, text.c_str(), byteCount);
	GlobalUnlock(memory);
	bool copied = false;
	if (OpenClipboard(owner))
	{
		if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory) != nullptr)
		{
			memory = nullptr;
			copied = true;
		}
		CloseClipboard();
	}
	if (memory != nullptr)
		GlobalFree(memory);
	return copied;
}

std::wstring FormatBytesCompact(std::uint64_t bytes)
{
	std::wostringstream out;
	out << std::fixed << std::setprecision(1);
	if (bytes >= 1024ULL * 1024ULL * 1024ULL)
		out << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << L" GB";
	else if (bytes >= 1024ULL * 1024ULL)
		out << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << L" MB";
	else if (bytes >= 1024ULL)
		out << (static_cast<double>(bytes) / 1024.0) << L" KB";
	else
		out << bytes << L" B";
	return out.str();
}

std::wstring FormatPeerCodeDisplay(const std::wstring &code)
{
	if (code.empty())
		return L"未指定";
	std::wstring out;
	const std::size_t group = code.size() == 9U ? 3U : 4U;
	for (std::size_t i = 0; i < code.size(); ++i)
	{
		if (i != 0 && i % group == 0)
			out.push_back(group == 3U ? L' ' : L'-');
		out.push_back(code[i]);
	}
	return out;
}

bool ReadBatchScriptAsSingleLine(const std::wstring &path, std::wstring *outCommand, std::wstring *outError)
{
	if (outCommand == nullptr || outError == nullptr)
		return false;
	outCommand->clear();
	outError->clear();
	const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		*outError = L"无法打开所选批处理脚本文件。";
		return false;
	}
	LARGE_INTEGER fileSize{};
	if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0)
	{
		CloseHandle(file);
		*outError = L"所选批处理脚本为空。";
		return false;
	}
	if (fileSize.QuadPart > 64 * 1024)
	{
		CloseHandle(file);
		*outError = L"批处理脚本超过 64 KB 限制，请拆分后执行或先通过「传文件」上传。";
		return false;
	}
	std::string raw(static_cast<std::size_t>(fileSize.QuadPart), '\0');
	DWORD readBytes = 0;
	const BOOL readOk = ReadFile(file, raw.data(), static_cast<DWORD>(raw.size()), &readBytes, nullptr);
	CloseHandle(file);
	if (!readOk || readBytes == 0)
	{
		*outError = L"读取批处理脚本失败。";
		return false;
	}
	raw.resize(readBytes);
	const char *bytes = raw.data();
	int byteLen = static_cast<int>(raw.size());
	if (byteLen >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF
		&& static_cast<unsigned char>(bytes[1]) == 0xBB
		&& static_cast<unsigned char>(bytes[2]) == 0xBF)
	{
		bytes += 3;
		byteLen -= 3;
	}
	auto decode = [&](UINT cp, DWORD flags) -> std::wstring
	{
		if (byteLen <= 0)
			return {};
		const int needed = MultiByteToWideChar(cp, flags, bytes, byteLen, nullptr, 0);
		if (needed <= 0)
			return {};
		std::wstring text(static_cast<std::size_t>(needed), L'\0');
		MultiByteToWideChar(cp, flags, bytes, byteLen, text.data(), needed);
		return text;
	};
	std::wstring wide = decode(CP_UTF8, MB_ERR_INVALID_CHARS);
	if (wide.empty())
		wide = decode(CP_ACP, 0);
	if (wide.empty())
	{
		*outError = L"无法解码批处理脚本编码（仅支持 UTF-8 或系统 ANSI/GBK 文本）。";
		return false;
	}

	std::wstring joined;
	std::size_t pos = 0;
	while (pos < wide.size())
	{
		const std::size_t end = wide.find_first_of(L"\r\n", pos);
		std::wstring line = wide.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
		pos = end == std::wstring::npos ? wide.size() : end + 1;
		line.erase(std::remove(line.begin(), line.end(), L'\0'), line.end());
		const std::size_t first = line.find_first_not_of(L" \t");
		if (first == std::wstring::npos)
			continue;
		const std::size_t last = line.find_last_not_of(L" \t");
		line = line.substr(first, last - first + 1U);
		if (line.empty())
			continue;
		if (line.size() >= 2 && line[0] == L':' && line[1] == L':')
			continue;
		if (_wcsnicmp(line.c_str(), L"rem", 3) == 0
			&& (line.size() == 3 || line[3] == L' ' || line[3] == L'\t'))
			continue;
		if (_wcsicmp(line.c_str(), L"@echo off") == 0 || _wcsicmp(line.c_str(), L"echo off") == 0)
			continue;
		if (!joined.empty())
			joined += L" & ";
		joined += line;
	}
	if (joined.empty())
	{
		*outError = L"所选脚本中未包含可执行的有效命令（可能仅含注释或空行）。";
		return false;
	}
	if (joined.size() > 3800U)
	{
		*outError = L"展开后的批处理命令超过 3800 字符上限，请通过「传文件」上传 .bat 后在终端中直接运行。";
		return false;
	}
	*outCommand = std::move(joined);
	return true;
}

}

namespace remote
{
RDSRelayAppWindow::RDSRelayAppWindow(
	RDSRelayRole role,
	IRDSRelayApplicationController *controller,
	bool autoConnect)
	: m_role(role)
	, m_instance(nullptr)
	, m_window(nullptr)
	, m_ownerWindow(nullptr)
	, m_addressLabel(nullptr)
	, m_addressEdit(nullptr)
	, m_portLabel(nullptr)
	, m_portEdit(nullptr)
	, m_keyLabel(nullptr)
	, m_keyEdit(nullptr)
	, m_connectButton(nullptr)
	, m_controlButton(nullptr)
	, m_commandLabel(nullptr)
	, m_commandEdit(nullptr)
	, m_commandButton(nullptr)
	, m_statusLabel(nullptr)
	, m_sessionHost(nullptr)
	, m_logEdit(nullptr)
	, m_fullscreenButton(nullptr)
	, m_sessionMenu(nullptr)
	, m_windowedMenu(nullptr)
	, m_windowedPlacement{}
	, m_windowedStyle(0)
	, m_sessionHostStyle(0)
	, m_dpi(96)
	, m_connection(this)
	, m_controller(controller)
	, m_autoConnect(autoConnect)
	, m_backendPolicy(RDSRdpBackendPolicy::AutomaticRdpBackendPolicy)
	, m_isElevated(false)
	, m_privilegeStatusKnown(false)
	, m_elevationPending(false)
	, m_stoppingSession(false)
	, m_connectionActive(false)
	, m_registered(false)
	, m_registrationAttempted(false)
	, m_registrationRecoveryEnabled(false)
	, m_viewerStreaming(false)
	, m_fullscreen(false)
	, m_enterFullscreenOnRestore(false)
	, m_fullscreenShortcutRegistered(false)
	, m_registrationRetry(0)
	, m_registeredRelayAddress()
	, m_registeredRelayPort(0)
	, m_deviceAccessToken()
	, m_deviceAccessPersistent(false)
	, m_fileOnly(false)
	, m_temporaryAccessConsumed(false)
	, m_deviceAccessEnabledAt()
	, m_remoteFiles()
{
	m_connection.setDataOfferObserver(this);
	m_connection.setInvitationObserver(this);
	m_connection.setControlObserver(this);
	m_connection.setTaskObserver(this);
}

RDSRelayAppWindow::~RDSRelayAppWindow()
{
	close();
	if (m_uiFont != nullptr)
	{
		DeleteObject(m_uiFont);
		m_uiFont = nullptr;
	}
	if (m_monoFont != nullptr)
	{
		DeleteObject(m_monoFont);
		m_monoFont = nullptr;
	}
	for (HBRUSH *brush : {&m_noticeAmberBrush, &m_noticeBlueBrush, &m_noticeGreenBrush, &m_noticeRedBrush, &m_viewerCanvasBrush, &m_terminalBgBrush})
	{
		if (*brush != nullptr)
		{
			DeleteObject(*brush);
			*brush = nullptr;
		}
	}
	if (m_controller != nullptr)
	{
		m_controller->stop();
		m_controller->setDeviceAccess(RDSSha256Digest{}, L"");
	}
	m_connection.stop();
	SecureZeroMemory(m_deviceAccessToken.data(), m_deviceAccessToken.size() * sizeof(wchar_t));
}

void RDSRelayAppWindow::setOwnerWindow(HWND ownerWindow)
{
	if (!isOpen())
		m_ownerWindow = ownerWindow;
}

void RDSRelayAppWindow::show()
{
	if (isOpen())
	{
		ShowWindow(m_window, IsIconic(m_window) ? SW_RESTORE : SW_SHOW);
		SetForegroundWindow(m_window);
	}
}

void RDSRelayAppWindow::close()
{
	if (isOpen())
		DestroyWindow(m_window);
}

bool RDSRelayAppWindow::isOpen() const
{
	return m_window != nullptr;
}

bool RDSRelayAppWindow::isRegistered() const
{
	return m_registered;
}

bool RDSRelayAppWindow::isConnectionActive() const
{
	return m_connectionActive || m_registrationRetry != 0;
}

bool RDSRelayAppWindow::isTemporaryAccessConsumed() const
{
	return m_temporaryAccessConsumed
		|| (m_controller != nullptr && m_controller->isTemporaryAccessConsumed());
}

unsigned int RDSRelayAppWindow::authLockoutRemainingSeconds() const
{
	return m_controller != nullptr ? m_controller->authLockoutRemainingSeconds() : 0;
}

bool RDSRelayAppWindow::hasAuthenticatedSession() const
{
	return m_authenticatedSession;
}

bool RDSRelayAppWindow::didAuthenticateSession() const
{
	return m_didAuthenticateSession;
}

std::wstring RDSRelayAppWindow::status() const
{
	return isOpen() ? WindowText(m_statusLabel) : std::wstring{};
}

int RDSRelayAppWindow::configureDeviceAccess(
	const std::wstring &address, std::uint16_t port, const std::wstring &relayToken,
	const std::wstring &bindingKey, const std::wstring &expectedId, bool persistent,
	bool fileOnly, bool fileRequireHostAuth, bool terminalOnly)
{
	const bool server = m_role == RDSRelayRole::ServerRelayRole;
	RDSSha256Digest binding{};
	if (isOpen() || m_controller == nullptr || address.empty() || port == 0
		|| (!IsValidPairingToken(relayToken) && !IsNumericDeviceCode(relayToken))
		|| (!server && expectedId.empty())
		|| (persistent && !server) || ((fileOnly || terminalOnly) && server)
		|| (fileOnly && terminalOnly)
		|| !DecodeDeviceAccessBinding(bindingKey, &binding) || binding == RDSSha256Digest{})
	{
		SecureZeroMemory(binding.data(), binding.size());
		return ERROR_INVALID_PARAMETER;
	}
	SecureZeroMemory(m_deviceAccessToken.data(), m_deviceAccessToken.size() * sizeof(wchar_t));
	m_deviceAccessToken = relayToken;
	m_fileQueueKey = !server ? address + L"\n" + std::to_wstring(port) + L"\n" + expectedId : L"";
	m_filePeerCode = !server ? expectedId : L"";
	m_registeredRelayAddress = address;
	m_registeredRelayPort = port;
	m_deviceAccessPersistent = persistent;
	m_fileOnly = fileOnly;
	m_fileRequireHostAuth = fileOnly && fileRequireHostAuth;
	m_terminalOnly = terminalOnly;
	m_terminalOnlyWelcomeShown = false;
	m_lastDiagnosticReport.clear();
	m_aiPromptCopiedUntil = 0;
	m_didAuthenticateSession = false;
	m_temporaryAccessConsumed = false;
	m_deviceAccessEnabledAt = std::chrono::steady_clock::now();
	m_registrationRecoveryEnabled = server;
	m_controller->setDeviceAccess(binding, expectedId);
	m_controller->setFileRequireHostAuth(m_fileRequireHostAuth);
	m_controller->setTerminalOnlyMode(m_terminalOnly);
	if (server)
	{
		m_controller->setDeviceAccessPolicy(
			persistent,
			persistent ? std::chrono::steady_clock::time_point{} : m_deviceAccessEnabledAt + TEMPORARY_DEVICE_ACCESS_LIFETIME);
	}
	SecureZeroMemory(binding.data(), binding.size());
	return ERROR_SUCCESS;
}

int RDSRelayAppWindow::init(HINSTANCE instance, int showCommand)
{
	if (instance == nullptr || !LoadRdpBackendPolicy(&m_backendPolicy))
		return ERROR_INVALID_PARAMETER;
	m_instance = instance;
	std::optional<RDSScopedDisplayDpi> displayDpi;
	if (isManagedSessionUi() || m_fileOnly)
		displayDpi.emplace();

	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.style = 0;
	windowClass.lpfnWndProc = &RDSRelayAppWindow::windowProcedure;
	windowClass.hInstance = instance;
	windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
	windowClass.lpszClassName = WINDOW_CLASS_NAME;
	windowClass.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
	if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return static_cast<int>(GetLastError());

	const wchar_t *title = m_fileOnly
		? (m_fileRequireHostAuth ? L"远程文件传输（需远端授权安全模式）" : L"远程文件传输（免远端授权直传）")
		: m_terminalOnly
			? L"远程终端与 AI 排障（纯 TLS 通道 · 无需 RDP）"
			: m_role == RDSRelayRole::ServerRelayRole
				? L"远程桌面 - 被控控制台"
				: L"远程桌面 - 远控会话";
	m_window = CreateWindowExW(
		0,
		WINDOW_CLASS_NAME,
		title,
		WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT,
		CW_USEDEFAULT,
		m_fileOnly ? 980 : (m_terminalOnly ? 960 : 1120),
		m_fileOnly ? 680 : (m_terminalOnly ? 680 : 720),
		nullptr,
		nullptr,
		instance,
		this);
	if (m_window == nullptr)
		return static_cast<int>(GetLastError());
	m_privilegeStatusKnown = QueryProcessElevation(&m_isElevated) == ERROR_SUCCESS;

	m_dpi = DisplayDpiForWindow(m_window);
	if (m_uiFont != nullptr)
		DeleteObject(m_uiFont);
	if (m_monoFont != nullptr)
		DeleteObject(m_monoFont);
	m_uiFont = CreateUiFont(m_dpi);
	m_monoFont = CreateMonoFont(m_dpi);
	if (!createControls() || (!m_fileOnly && !createApplicationMenu()))
	{
		const DWORD error = GetLastError();
		close();
		return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : static_cast<int>(error);
	}
	if (m_controller != nullptr)
	{
		const HRESULT result = m_controller->initialize(m_sessionHost);
		if (FAILED(result))
		{
			close();
			return static_cast<int>(result);
		}
	}
	if (m_fileOnly && !createRemoteFilesPanel())
	{
		close();
		return ERROR_GEN_FAILURE;
	}
	if (!m_deviceAccessToken.empty())
	{
		for (HWND control : {m_addressLabel, m_addressEdit, m_portLabel, m_portEdit, m_keyLabel, m_keyEdit})
			ShowWindow(control, SW_HIDE);
		RECT clientArea = {};
		if (GetClientRect(m_window, &clientArea))
			layoutControls(clientArea.right, clientArea.bottom);
	}
	const std::wstring privilegeLabel = !m_privilegeStatusKnown ? L"权限未知"
		: m_isElevated ? L"管理员" : L"标准权限";
	if (!m_fileOnly)
		SetWindowTextW(m_window, (std::wstring(title) + L" [" + privilegeLabel + L"]").c_str());
	appendLog(L"当前进程权限级别：" + privilegeLabel + L"。");

	ShowWindow(m_window, showCommand);
	UpdateWindow(m_window);
	if (!m_deviceAccessToken.empty())
		connectToRelay();
	else if (m_autoConnect && m_role == RDSRelayRole::ServerRelayRole)
	{
		appendLog(L"Visible startup mode requested; registering a fresh one-time token.");
		connectToRelay();
	}
	return ERROR_SUCCESS;
}

int RDSRelayAppWindow::run()
{
	MSG message = {};
	while (true)
	{
		const BOOL result = GetMessageW(&message, nullptr, 0, 0);
		if (result == 0)
			return static_cast<int>(message.wParam);
		if (result == -1)
			return static_cast<int>(GetLastError());

		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
}

void RDSRelayAppWindow::onRelayEvent(const RDSRelayEvent &event)
{
	std::unique_ptr<RDSRelayEvent> eventCopy =
		std::make_unique<RDSRelayEvent>(event);
	if (PostMessageW(
		m_window,
		RELAY_EVENT_MESSAGE,
		0,
		reinterpret_cast<LPARAM>(eventCopy.get())) != FALSE)
		eventCopy.release();
}

void RDSRelayAppWindow::onRelayDataOffer(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer)
{
	std::unique_ptr<RDSRelayDataOfferEvent> offerEvent =
		std::make_unique<RDSRelayDataOfferEvent>();
	offerEvent->sessionId = sessionId;
	offerEvent->offer = offer;
	if (PostMessageW(
		m_window,
		RELAY_DATA_OFFER_MESSAGE,
		0,
		reinterpret_cast<LPARAM>(offerEvent.get())) != FALSE)
		offerEvent.release();
}

void RDSRelayAppWindow::onRelayInvitation(
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	std::unique_ptr<RDSRelayInvitationEvent> invitationCopy =
		std::make_unique<RDSRelayInvitationEvent>();
	invitationCopy->sessionId = sessionId;
	invitationCopy->invitation = invitation;
	if (PostMessageW(
		m_window,
		RELAY_INVITATION_MESSAGE,
		0,
		reinterpret_cast<LPARAM>(invitationCopy.get())) != FALSE)
		invitationCopy.release();
}

void RDSRelayAppWindow::onRelayControlMessage(
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId)
{
	std::unique_ptr<RDSRelayControlEvent> controlEvent =
		std::make_unique<RDSRelayControlEvent>();
	controlEvent->messageType = messageType;
	controlEvent->sessionId = sessionId;
	if (PostMessageW(
		m_window,
		RELAY_CONTROL_MESSAGE,
		0,
		reinterpret_cast<LPARAM>(controlEvent.get())) != FALSE)
		controlEvent.release();
}

void RDSRelayAppWindow::onRelayTaskMessage(
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	std::unique_ptr<RDSRelayTaskEvent> taskEvent = std::make_unique<RDSRelayTaskEvent>();
	taskEvent->messageType = messageType;
	taskEvent->requestId = requestId;
	taskEvent->sessionId = sessionId;
	taskEvent->payload = payload;
	if (PostMessageW(
		m_window,
		RELAY_TASK_MESSAGE,
		0,
		reinterpret_cast<LPARAM>(taskEvent.get())) != FALSE)
		taskEvent.release();
}

LRESULT CALLBACK RDSRelayAppWindow::windowProcedure(
	HWND window,
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter)
{
	RDSRelayAppWindow *application = reinterpret_cast<RDSRelayAppWindow *>(
		GetWindowLongPtrW(window, GWLP_USERDATA));
	if (message == WM_NCCREATE)
	{
		CREATESTRUCTW *createData = reinterpret_cast<CREATESTRUCTW *>(longParameter);
		application = static_cast<RDSRelayAppWindow *>(createData->lpCreateParams);
		application->m_window = window;
		SetWindowLongPtrW(
			window,
			GWLP_USERDATA,
			reinterpret_cast<LONG_PTR>(application));
	}
	if (application != nullptr)
		return application->handleMessage(message, wordParameter, longParameter);
	return DefWindowProcW(window, message, wordParameter, longParameter);
}

LRESULT RDSRelayAppWindow::handleMessage(
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter)
{
	switch (message)
	{
	case WM_COMMAND:
	{
		if (m_elevationPending || m_stoppingSession)
			return 0;
		const int command = LOWORD(wordParameter);
		if (command == CONNECT_CONTROL_ID || command == CONNECT_MENU_ID)
			toggleConnection();
		else if (command == CONTROL_PERMISSION_ID)
		{
			toggleControlPermission();
			restoreViewerFocus();
		}
		else if (command == SUBMIT_COMMAND_ID)
			submitCommand();
		else if (command == FULLSCREEN_CONTROL_ID)
		{
			toggleFullscreen();
			restoreViewerFocus();
		}
		else if (command == CONNECTION_DETAILS_CONTROL_ID)
		{
			showConnectionDetails();
			restoreViewerFocus();
		}
		else if (command == WHITEBOARD_CONTROL_ID || command == CLEAR_WHITEBOARD_CONTROL_ID)
		{
			performApplicationAction(command == WHITEBOARD_CONTROL_ID
				? RDSApplicationAction::ToggleWhiteboardApplicationAction : RDSApplicationAction::ClearWhiteboardApplicationAction);
			updateWhiteboardControls();
			restoreViewerFocus();
		}
		else if (command == QUALITY_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::CycleColorDepthApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == WALLPAPER_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::ToggleRemoteWallpaperApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == CURSOR_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::ToggleDotCursorApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == SCALE_MODE_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::CycleScaleModeApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == REMOTE_AUDIO_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::ToggleRemoteAudioApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == LOG_VIEW_SWITCH_ID)
			setLogViewMode(!m_showingTerminalView);
		else if (command == COMMAND_HISTORY_PREV_CMD)
			navigateCommandHistory(-1);
		else if (command == COMMAND_HISTORY_NEXT_CMD)
			navigateCommandHistory(1);
		else if (command == COMMAND_CLEAR_LOG_CMD)
		{
			if (m_showingTerminalView)
			{
				m_terminalBuffer.clear();
				if (m_logEdit != nullptr)
					SetWindowTextW(m_logEdit, L"");
				if (!m_terminalRemoteCwd.empty())
					appendTerminalRaw(m_terminalRemoteCwd + L">");
			}
			else
			{
				m_sessionLogBuffer.clear();
				if (m_logEdit != nullptr)
					SetWindowTextW(m_logEdit, L"");
			}
		}
		else if (command == QUICK_RECORD_CONTROL_ID)
		{
			toggleRecording();
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == QUICK_FILE_CONTROL_ID)
		{
			if (m_role == RDSRelayRole::ClientRelayRole && !m_fileOnly
				&& m_controller != nullptr && m_controller->supportsManagedFiles())
				openInSessionFilesWindow();
			else
				offerFile();
		}
		else if (command == QUICK_DISPLAY_CONTROL_ID)
		{
			performApplicationAction(RDSApplicationAction::CycleSharedDisplayApplicationAction);
			updateViewerOptionControls();
			restoreViewerFocus();
		}
		else if (command == QUICK_TERMINAL_CONTROL_ID)
		{
			if (m_fullscreen)
				setFullscreen(false);
			if (isManagedViewer())
				toggleDrawer(true);
			performApplicationAction(RDSApplicationAction::ToggleTerminalApplicationAction);
			updateCommandControls();
		}
		else if (command == QUICK_DIAGNOSTICS_CONTROL_ID)
		{
			if (m_fullscreen)
				setFullscreen(false);
			if (isManagedViewer())
				toggleDrawer(true);
			performApplicationAction(RDSApplicationAction::RequestDiagnosticsApplicationAction);
		}
		else if (command == COPY_AI_PROMPT_CONTROL_ID || command == COPY_AI_PROMPT_MENU_ID)
		{
			copyAiTroubleshootingPrompt();
		}
		else if (command == QUICK_BATCH_CONTROL_ID)
		{
			showBatchScriptMenu();
		}
		else if (command == SEND_BATCH_FILE_MENU_ID)
		{
			sendLocalBatchFile();
		}
		else if (command == WINDOWED_BASKET_TOGGLE_ID)
		{
			toggleWindowedBasket();
			restoreViewerFocus();
		}
		else if (command == SHOW_LAUNCHER_CONTROL_ID)
		{
			showOwnerLauncher();
		}
		else if (command == TOGGLE_DRAWER_CONTROL_ID)
		{
			toggleDrawer(false);
			if (!m_drawerExpanded)
				restoreViewerFocus();
		}
		else if (command == SEND_FILE_MENU_ID)
		{
			if (m_role == RDSRelayRole::ClientRelayRole && !m_fileOnly
				&& m_controller != nullptr && m_controller->supportsManagedFiles())
				openInSessionFilesWindow();
			else
				offerFile();
		}
		else if (command == REQUEST_DIAGNOSTICS_MENU_ID)
		{
			toggleDrawer(true);
			performApplicationAction(
				RDSApplicationAction::RequestDiagnosticsApplicationAction);
		}
		else if (command == CYCLE_DISPLAY_MENU_ID)
		{
			performApplicationAction(
				RDSApplicationAction::CycleSharedDisplayApplicationAction);
			restoreViewerFocus();
		}
		else if (command == TOGGLE_RECORDING_MENU_ID)
			toggleRecording();
		else if (command == SAVE_PAIRING_MENU_ID)
			savePersistentConnection();
		else if (command == GENERATE_PAIRING_TOKEN_MENU_ID)
			generatePairingToken();
		else if (command == COPY_PAIRING_TOKEN_MENU_ID)
			copyPairingToken();
		else if (command == VIEW_TRUSTED_DEVICES_MENU_ID)
			viewTrustedDevices();
		else if (command == REVOKE_TRUSTED_DEVICES_MENU_ID)
			revokeTrustedDevices();
		else if (command == FORGET_PAIRING_MENU_ID)
			forgetPersistentConnection();
		else if (command == ENABLE_STARTUP_MENU_ID)
			setStartupEnabled(true);
		else if (command == DISABLE_STARTUP_MENU_ID)
			setStartupEnabled(false);
		else if (command == TOGGLE_TERMINAL_MENU_ID)
		{
			toggleDrawer(true);
			performApplicationAction(
				RDSApplicationAction::ToggleTerminalApplicationAction);
		}
		else if (command == OFFER_BACKUP_MENU_ID)
			offerBackup();
		else if (command == CANCEL_FILE_TASKS_MENU_ID)
			performApplicationAction(RDSApplicationAction::CancelFileTasksApplicationAction);
		else if (command == RESTART_ELEVATED_MENU_ID)
			restartWithElevation();
		else if (command == REGISTRATION_RECOVERY_MENU_ID)
			toggleRegistrationRecovery();
		else if (command >= RDP_BACKEND_AUTO_MENU_ID && command <= RDP_BACKEND_LOOPBACK_MENU_ID)
			chooseRdpBackend(command);
		else if (command == CANCEL_EXECUTION_MENU_ID)
			performApplicationAction(RDSApplicationAction::CancelExecutionApplicationAction);
		else if (command == SUBMIT_RDP_BATCH_MENU_ID)
		{
			toggleDrawer(true);
			performApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction, WindowText(m_commandEdit));
		}
		else if (command == BROWSE_REMOTE_FILES_MENU_ID)
		{
			toggleDrawer(true);
			performApplicationAction(
				RDSApplicationAction::BrowseRemoteFilesApplicationAction);
		}
		else if (command == DOWNLOAD_REMOTE_FILE_MENU_ID)
		{
			toggleDrawer(true);
			performApplicationAction(
				RDSApplicationAction::DownloadRemoteFileApplicationAction,
				WindowText(m_commandEdit));
		}
		else if (command == DISCONNECT_MENU_ID)
			disconnectFromRelay();
		else if (command == EXIT_MENU_ID)
			PostMessageW(m_window, WM_CLOSE, 0, 0);
		else if (command == ABOUT_MENU_ID)
		{
			MessageBoxW(
				m_window,
				L"远程桌面系统（纯 Win32 原生界面 + IRDPSRAPI* + Go 加密中转）。",
				L"关于远程桌面",
				MB_OK | MB_ICONINFORMATION);
		}
		return 0;
	}
	case WM_SIZE:
		if (wordParameter == SIZE_MINIMIZED)
		{
			if (m_fsToolbarWindow != nullptr && IsWindow(m_fsToolbarWindow))
				ShowWindow(m_fsToolbarWindow, SW_HIDE);
			if (m_controller != nullptr)
				m_controller->setViewerWindowActive(false);
			return 0;
		}
		layoutControls(LOWORD(longParameter), HIWORD(longParameter));
		if (m_viewerStreaming && m_sessionHost != nullptr)
		{
			RedrawWindow(m_sessionHost, nullptr, nullptr,
				RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
		}
		if (wordParameter != SIZE_MINIMIZED && m_enterFullscreenOnRestore)
		{
			m_enterFullscreenOnRestore = false;
			setFullscreen(true);
		}
		return 0;
	case WM_ACTIVATE:
	{
		const bool active = LOWORD(wordParameter) != WA_INACTIVE && HIWORD(wordParameter) == 0;
		const HWND otherWindow = reinterpret_cast<HWND>(longParameter);
		const bool switchingToMetrics = !active && otherWindow != nullptr
			&& m_connectionDetails && otherWindow == m_connectionDetails->handle();
		const bool switchingToBasket = !active && otherWindow != nullptr
			&& m_fsToolbarWindow != nullptr && otherWindow == m_fsToolbarWindow;
		const bool switchingToFiles = !active && otherWindow != nullptr
			&& m_filesPopupWindow != nullptr && otherWindow == m_filesPopupWindow;
		updateFullscreenShortcut(active);
		if (m_controller != nullptr)
			m_controller->setViewerWindowActive(active || switchingToMetrics || switchingToBasket);
		const LRESULT result = DefWindowProcW(m_window, message, wordParameter, longParameter);
		if (m_fullscreen && m_fsToolbarWindow != nullptr && IsWindow(m_fsToolbarWindow))
		{
			if (active || switchingToBasket || switchingToFiles || switchingToMetrics)
				updateFullscreenBasketWindow();
			else
				ShowWindow(m_fsToolbarWindow, SW_HIDE);
		}
		if (active && m_viewerStreaming)
		{
			if (m_sessionHost != nullptr)
			{
				RedrawWindow(m_sessionHost, nullptr, nullptr,
					RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
			}
			if (!m_drawerExpanded)
				restoreViewerFocus();
		}
		return result;
	}
	case WM_DRAWITEM:
	{
		const auto *item = reinterpret_cast<const DRAWITEMSTRUCT *>(longParameter);
		if (isManagedSessionUi() && item != nullptr && item->CtlType == ODT_BUTTON)
		{
			drawViewerToolbarButton(*item);
			return TRUE;
		}
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	}
	case WM_PAINT:
	{
		if (isManagedSessionUi() && !m_fullscreen)
		{
			PAINTSTRUCT paint{};
			const HDC dc = BeginPaint(m_window, &paint);
			RECT client{};
			GetClientRect(m_window, &client);
			const int saved = SaveDC(dc);
			SelectObject(dc, GetStockObject(DC_BRUSH));
			SelectObject(dc, GetStockObject(DC_PEN));
			SetDCBrushColor(dc, VIEWER_CANVAS_BG);
			FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
			if (m_viewerToolbarHeight > 0)
			{
				RECT bar{0, 0, client.right, m_viewerToolbarHeight};
				SetDCBrushColor(dc, VIEWER_TOOLBAR_BG);
				FillRect(dc, &bar, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
				SetDCPenColor(dc, VIEWER_TOOLBAR_BORDER);
				MoveToEx(dc, 0, m_viewerToolbarHeight - 1, nullptr);
				LineTo(dc, client.right, m_viewerToolbarHeight - 1);
			}
			if (saved != 0)
				RestoreDC(dc, saved);
			EndPaint(m_window, &paint);
			return 0;
		}
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	}
	case WM_ERASEBKGND:
		if (m_viewerStreaming && m_sessionHost != nullptr && IsWindowVisible(m_sessionHost))
		{
			// Prevent white-flashing the RDP canvas during toolbar/banner/resize updates.
			const HDC dc = reinterpret_cast<HDC>(wordParameter);
			RECT hostRect{};
			if (GetWindowRect(m_sessionHost, &hostRect))
			{
				MapWindowPoints(nullptr, m_window, reinterpret_cast<POINT *>(&hostRect), 2);
				ExcludeClipRect(dc, hostRect.left, hostRect.top, hostRect.right, hostRect.bottom);
			}
		}
		if (isManagedSessionUi() && !m_fullscreen)
			return 1;
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	case WM_HOTKEY:
		if (wordParameter == FULLSCREEN_SHORTCUT_ID)
			toggleFullscreen();
		return 0;
	case WM_CTLCOLORSTATIC:
	{
		const HWND control = reinterpret_cast<HWND>(longParameter);
		if (m_noticeBanner != nullptr && control == m_noticeBanner)
		{
			HDC deviceContext = reinterpret_cast<HDC>(wordParameter);
			COLORREF textColor = RGB(146, 64, 14);
			COLORREF bgColor = RGB(254, 243, 199);
			HBRUSH *targetBrush = &m_noticeAmberBrush;
			switch (m_noticeBannerTone)
			{
			case RDSBannerTone::BlueBannerTone:
				textColor = RGB(30, 64, 175);
				bgColor = RGB(219, 234, 254);
				targetBrush = &m_noticeBlueBrush;
				break;
			case RDSBannerTone::GreenBannerTone:
				textColor = RGB(22, 101, 52);
				bgColor = RGB(220, 252, 231);
				targetBrush = &m_noticeGreenBrush;
				break;
			case RDSBannerTone::RedBannerTone:
				textColor = RGB(153, 27, 27);
				bgColor = RGB(254, 226, 226);
				targetBrush = &m_noticeRedBrush;
				break;
			case RDSBannerTone::AmberBannerTone:
			default:
				break;
			}
			SetTextColor(deviceContext, textColor);
			SetBkColor(deviceContext, bgColor);
			if (*targetBrush == nullptr)
				*targetBrush = CreateSolidBrush(bgColor);
			return reinterpret_cast<LRESULT>(*targetBrush != nullptr
				? *targetBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
		}
		if (m_viewerStreaming && control == m_sessionHost)
		{
			HDC deviceContext = reinterpret_cast<HDC>(wordParameter);
			SetBkColor(deviceContext, RGB(0, 0, 0));
			return reinterpret_cast<LRESULT>(GetStockObject(BLACK_BRUSH));
		}
		if (control == m_logEdit && m_showingTerminalView)
		{
			HDC deviceContext = reinterpret_cast<HDC>(wordParameter);
			constexpr COLORREF TERMINAL_BG = RGB(15, 23, 42);
			constexpr COLORREF TERMINAL_FG = RGB(226, 232, 240);
			SetTextColor(deviceContext, TERMINAL_FG);
			SetBkColor(deviceContext, TERMINAL_BG);
			if (m_terminalBgBrush == nullptr)
				m_terminalBgBrush = CreateSolidBrush(TERMINAL_BG);
			return reinterpret_cast<LRESULT>(m_terminalBgBrush != nullptr
				? m_terminalBgBrush : static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		}
		if (isManagedSessionUi() && (control == m_statusLabel || control == m_commandLabel))
		{
			HDC deviceContext = reinterpret_cast<HDC>(wordParameter);
			SetTextColor(deviceContext, RGB(51, 65, 85));
			SetBkColor(deviceContext, VIEWER_CANVAS_BG);
			if (m_viewerCanvasBrush == nullptr)
				m_viewerCanvasBrush = CreateSolidBrush(VIEWER_CANVAS_BG);
			return reinterpret_cast<LRESULT>(m_viewerCanvasBrush != nullptr
				? m_viewerCanvasBrush : GetSysColorBrush(COLOR_BTNFACE));
		}
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	}
	case WM_DPICHANGED:
	{
		const int updatedDpi = HIWORD(wordParameter);
		if (updatedDpi > 0 && updatedDpi != m_dpi)
		{
			m_dpi = updatedDpi;
			if (const HFONT font = CreateUiFont(m_dpi))
			{
				for (HWND child = GetWindow(m_window, GW_CHILD); child != nullptr; child = GetWindow(child, GW_HWNDNEXT))
					ApplyFont(child, font);
				if (m_uiFont != nullptr)
					DeleteObject(m_uiFont);
				m_uiFont = font;
			}
			if (const HFONT mono = CreateMonoFont(m_dpi))
			{
				if (m_logEdit != nullptr)
					ApplyFont(m_logEdit, mono);
				if (m_monoFont != nullptr)
					DeleteObject(m_monoFont);
				m_monoFont = mono;
			}
			if (m_fileOnly && m_remoteFiles)
				m_remoteFiles->setDpi(m_dpi);
			for (HWND edit : {m_addressEdit, m_portEdit, m_keyEdit, m_commandEdit})
				RefreshModernEditMetrics(edit);
		}
		const RECT *suggested = reinterpret_cast<const RECT *>(longParameter);
		if (suggested != nullptr && !m_fullscreen)
		{
			SetWindowPos(
				m_window,
				nullptr,
				suggested->left,
				suggested->top,
				suggested->right - suggested->left,
				suggested->bottom - suggested->top,
				SWP_NOZORDER | SWP_NOACTIVATE);
		}
		RECT client{};
		GetClientRect(m_window, &client);
		layoutControls(client.right - client.left, client.bottom - client.top);
		if (m_fullscreen)
			updateFullscreenBasketWindow();
		return 0;
	}
	case WM_DISPLAYCHANGE:
		if (m_fullscreen)
		{
			resizeFullscreenToMonitor();
			updateFullscreenBasketWindow();
		}
		if (m_controller != nullptr
			&& m_controller->supportsApplicationAction(
				RDSApplicationAction::RefreshSharedDisplayApplicationAction))
		{
			performApplicationAction(
				RDSApplicationAction::RefreshSharedDisplayApplicationAction);
		}
		return 0;
	case WM_TIMER:
		if (wordParameter == CONTROL_LEASE_TIMER_ID)
			handleControlLeaseTimer();
		else if (wordParameter == REGISTRATION_RETRY_TIMER_ID)
			retryRegistration();
		else if (wordParameter == DEVICE_ACCESS_RENEWAL_TIMER_ID)
			renewDeviceAccess();
		return 0;
	case RELAY_EVENT_MESSAGE:
	{
		std::unique_ptr<RDSRelayEvent> event(
			reinterpret_cast<RDSRelayEvent *>(longParameter));
		if (event && m_connectionActive)
		{
			++m_dispatchDepth;
			handleRelayEvent(*event);
			--m_dispatchDepth;
		}
		return 0;
	}
	case RELAY_DATA_OFFER_MESSAGE:
	{
		std::unique_ptr<RDSRelayDataOfferEvent> offerEvent(
			reinterpret_cast<RDSRelayDataOfferEvent *>(longParameter));
		if (offerEvent && m_connectionActive)
		{
			++m_dispatchDepth;
			handleDataOffer(offerEvent->sessionId, offerEvent->offer);
			--m_dispatchDepth;
		}
		return 0;
	}
	case RELAY_INVITATION_MESSAGE:
	{
		std::unique_ptr<RDSRelayInvitationEvent> invitation(
			reinterpret_cast<RDSRelayInvitationEvent *>(longParameter));
		if (invitation && m_connectionActive)
		{
			++m_dispatchDepth;
			handleInvitation(invitation->sessionId, &invitation->invitation);
			--m_dispatchDepth;
		}
		else if (invitation && !invitation->invitation.empty())
			SecureZeroMemory(invitation->invitation.data(), invitation->invitation.size());
		return 0;
	}
	case RELAY_CONTROL_MESSAGE:
	{
		std::unique_ptr<RDSRelayControlEvent> controlEvent(
			reinterpret_cast<RDSRelayControlEvent *>(longParameter));
		if (controlEvent && m_connectionActive)
		{
			++m_dispatchDepth;
			handleControlMessage(
				controlEvent->messageType,
				controlEvent->sessionId);
			--m_dispatchDepth;
		}
		return 0;
	}
	case RELAY_TASK_MESSAGE:
	{
		std::unique_ptr<RDSRelayTaskEvent> taskEvent(
			reinterpret_cast<RDSRelayTaskEvent *>(longParameter));
		if (taskEvent && m_connectionActive)
		{
			++m_dispatchDepth;
			handleTaskMessage(
				taskEvent->messageType,
				taskEvent->requestId,
				taskEvent->sessionId,
				taskEvent->payload);
			--m_dispatchDepth;
		}
		return 0;
	}
	case WHITEBOARD_STATE_CHANGED_MESSAGE:
		updateWhiteboardControls();
		return 0;
	case VIEWER_OPTIONS_CHANGED_MESSAGE:
		updateViewerOptionControls();
		return 0;
	case REMOTE_AUDIO_DRAIN_MESSAGE:
		if (m_controller != nullptr)
			m_controller->drainPendingAudio();
		return 0;
	case WM_DROPFILES:
		if (!m_fileOnly || !m_remoteFiles)
			return DefWindowProcW(m_window, message, wordParameter, longParameter);
		m_remoteFiles->handleShellDrop(m_window, reinterpret_cast<HDROP>(wordParameter));
		return 0;
	case WM_CLOSE:
		if (isDispatching())
		{
			MessageBeep(MB_ICONWARNING);
			return 0;
		}
		if (m_ownerWindow != nullptr && m_role == RDSRelayRole::ServerRelayRole
			&& !m_deviceAccessToken.empty())
		{
			ShowWindow(m_window, SW_HIDE);
			return 0;
		}
		if (isManagedSessionUi() && m_connectionActive)
		{
			const bool wasFullscreen = m_fullscreen;
			if (wasFullscreen && m_fsToolbarWindow != nullptr && IsWindow(m_fsToolbarWindow))
				ShowWindow(m_fsToolbarWindow, SW_HIDE);
			const wchar_t *promptText = isTerminalOnlyWindow()
				? L"当前纯 TLS 终端／AI 排障会话仍在连接中，关闭窗口将会断开连接。\n"
				  L"如需保持连接，建议点击“否”或最小化窗口；确认要断开并关闭吗？"
				: L"当前远程桌面仍在连接中，关闭窗口将会断开远程控制。\n"
				  L"如需保持连接，建议点击“否”或最小化窗口；确认要断开并关闭吗？";
			const int answer = MessageBoxW(
				m_window,
				promptText,
				L"确认断开远程会话",
				MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
			if (answer != IDYES)
			{
				if (wasFullscreen)
					updateFullscreenBasketWindow();
				restoreViewerFocus();
				return 0;
			}
		}
		DestroyWindow(m_window);
		return 0;
	case WM_DESTROY:
		destroyFullscreenBasketWindow();
		closeInSessionFilesWindow();
		if (m_connectionDetails)
			m_connectionDetails->close();
		updateFullscreenShortcut(false);
		if (m_fullscreen)
		{
			MarkFullscreenWindow(m_window, false);
			m_fullscreen = false;
			DestroyMenu(m_windowedMenu);
			m_windowedMenu = nullptr;
		}
		KillTimer(m_window, CONTROL_LEASE_TIMER_ID);
		KillTimer(m_window, REGISTRATION_RETRY_TIMER_ID);
		KillTimer(m_window, DEVICE_ACCESS_RENEWAL_TIMER_ID);
		m_registrationRetry = 0;
		stopRelaySession();
		if (m_ownerWindow == nullptr)
			PostQuitMessage(0);
		return 0;
	case WM_NCDESTROY:
	{
		const LRESULT result = DefWindowProcW(m_window, message, wordParameter, longParameter);
		SetWindowLongPtrW(m_window, GWLP_USERDATA, 0);
		m_window = nullptr;
		return result;
	}
	default:
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	}
}

bool RDSRelayAppWindow::createControls()
{
	m_addressLabel = CreateWindowExW(
		0, L"STATIC", L"中继地址", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_addressEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"127.0.0.1",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_portLabel = CreateWindowExW(
		0, L"STATIC", L"端口", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_portEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"39090",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_keyLabel = CreateWindowExW(
		0, L"STATIC", L"一次性令牌", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_keyEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	const bool managedUi = isManagedSessionUi();
	const bool terminalOnly = isTerminalOnlyWindow();
	const DWORD toolbarBtnStyle = WS_CHILD | WS_TABSTOP | (managedUi ? BS_OWNERDRAW : BS_PUSHBUTTON);
	m_connectButton = CreateWindowExW(
		0, L"BUTTON",
		m_role == RDSRelayRole::ServerRelayRole ? L"注册上线" : L"连接",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | (managedUi ? BS_OWNERDRAW : BS_DEFPUSHBUTTON),
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONNECT_CONTROL_ID)),
		m_instance,
		nullptr);
	m_controlButton = CreateWindowExW(
		0,
		L"BUTTON",
		nullptr,
		toolbarBtnStyle,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONTROL_PERMISSION_ID)),
		m_instance,
		nullptr);
	setControlButtonLabel(m_role == RDSRelayRole::ServerRelayRole ? L"Approve request" : L"Request control");
	m_commandLabel = CreateWindowExW(
		0, L"STATIC", L"单条指令", WS_CHILD | SS_CENTERIMAGE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_commandEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"ver",
		WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(COMMAND_EDIT_ID)),
		m_instance,
		nullptr);
	m_commandButton = CreateWindowExW(
		0, L"BUTTON", L"执行",
		toolbarBtnStyle,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(SUBMIT_COMMAND_ID)),
		m_instance,
		nullptr);
	m_statusLabel = CreateWindowExW(
		0, L"STATIC", L"正在准备会话…", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX | SS_ENDELLIPSIS,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_sessionHost = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"STATIC", L"正在建立加密远程桌面通道，请稍候…",
		WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | SS_CENTER,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_logEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"",
		WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE
			| ES_AUTOVSCROLL | ES_READONLY,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	if (managedUi)
	{
		m_noticeBanner = CreateWindowExW(
			WS_EX_STATICEDGE, L"STATIC", L"",
			WS_CHILD | SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS,
			0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
		m_fullscreenButton = CreateWindowExW(
			0, L"BUTTON", SessionUiText(m_instance, IDS_SESSION_ENTER_FULLSCREEN, L"全屏").c_str(),
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(FULLSCREEN_CONTROL_ID)), m_instance, nullptr);
		m_quickFileButton = CreateWindowExW(
			0, L"BUTTON", L"传文件",
			toolbarBtnStyle | WS_VISIBLE,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_FILE_CONTROL_ID)), m_instance, nullptr);
		m_quickDisplayButton = CreateWindowExW(
			0, L"BUTTON", L"切屏",
			toolbarBtnStyle | (terminalOnly ? 0 : WS_VISIBLE),
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_DISPLAY_CONTROL_ID)), m_instance, nullptr);
		m_quickTerminalButton = CreateWindowExW(
			0, L"BUTTON", L"开终端",
			toolbarBtnStyle | WS_VISIBLE,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_TERMINAL_CONTROL_ID)), m_instance, nullptr);
		m_quickDiagnosticsButton = CreateWindowExW(
			0, L"BUTTON", L"AI诊断",
			toolbarBtnStyle | WS_VISIBLE,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_DIAGNOSTICS_CONTROL_ID)), m_instance, nullptr);
		m_copyAiPromptButton = CreateWindowExW(
			0, L"BUTTON", L"复制AI提示词",
			toolbarBtnStyle | (terminalOnly ? WS_VISIBLE : 0),
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(COPY_AI_PROMPT_CONTROL_ID)), m_instance, nullptr);
		m_quickBatchButton = CreateWindowExW(
			0, L"BUTTON", L"发.bat",
			toolbarBtnStyle | (terminalOnly ? WS_VISIBLE : 0),
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_BATCH_CONTROL_ID)), m_instance, nullptr);
		m_logViewSwitchButton = CreateWindowExW(
			0, L"BUTTON", L"看终端",
			toolbarBtnStyle | (terminalOnly ? WS_VISIBLE : 0),
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(LOG_VIEW_SWITCH_ID)), m_instance, nullptr);
		m_quickRecordButton = CreateWindowExW(
			0, L"BUTTON", L"录屏",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUICK_RECORD_CONTROL_ID)), m_instance, nullptr);
		m_qualityButton = CreateWindowExW(
			0, L"BUTTON", L"模式:清晰",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(QUALITY_CONTROL_ID)), m_instance, nullptr);
		m_wallpaperButton = CreateWindowExW(
			0, L"BUTTON", L"去壁纸",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(WALLPAPER_CONTROL_ID)), m_instance, nullptr);
		m_audioButton = CreateWindowExW(
			0, L"BUTTON", L"声音:关",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(REMOTE_AUDIO_CONTROL_ID)), m_instance, nullptr);
		m_cursorButton = CreateWindowExW(
			0, L"BUTTON", L"光标:标准",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(CURSOR_CONTROL_ID)), m_instance, nullptr);
		m_scaleModeButton = CreateWindowExW(
			0, L"BUTTON", L"画面:自适应",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(SCALE_MODE_CONTROL_ID)), m_instance, nullptr);
		m_drawerButton = CreateWindowExW(
			0, L"BUTTON", L"指令／日志",
			toolbarBtnStyle,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(TOGGLE_DRAWER_CONTROL_ID)), m_instance, nullptr);
		m_windowedBasketButton = CreateWindowExW(
			0, L"BUTTON", L"工具篮 ▾",
			toolbarBtnStyle | (terminalOnly ? 0 : WS_VISIBLE),
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(WINDOWED_BASKET_TOGGLE_ID)), m_instance, nullptr);
		m_showLauncherButton = CreateWindowExW(
			0, L"BUTTON", L"本机码",
			toolbarBtnStyle | WS_VISIBLE,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(SHOW_LAUNCHER_CONTROL_ID)), m_instance, nullptr);
		m_whiteboardButton = CreateWindowExW(0, L"BUTTON",
			SessionUiText(m_instance, IDS_SESSION_WHITEBOARD, L"白板").c_str(), toolbarBtnStyle,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(WHITEBOARD_CONTROL_ID)), m_instance, nullptr);
		m_clearWhiteboardButton = CreateWindowExW(0, L"BUTTON",
			SessionUiText(m_instance, IDS_SESSION_WHITEBOARD_CLEAR, L"清空白板").c_str(),
			toolbarBtnStyle,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(CLEAR_WHITEBOARD_CONTROL_ID)), m_instance, nullptr);
		for (HWND btn : {m_noticeBanner, m_fullscreenButton, m_quickFileButton, m_quickDisplayButton,
			m_quickTerminalButton, m_quickDiagnosticsButton, m_copyAiPromptButton, m_quickBatchButton, m_logViewSwitchButton,
			m_quickRecordButton, m_qualityButton, m_wallpaperButton, m_audioButton, m_cursorButton, m_scaleModeButton,
			m_drawerButton, m_windowedBasketButton, m_showLauncherButton, m_whiteboardButton, m_clearWhiteboardButton})
		{
			if (btn == nullptr)
				return false;
			ApplyFont(btn, m_uiFont);
		}
	}
	if (m_ownerWindow != nullptr && !m_fileOnly)
	{
		std::array<wchar_t, 128> label{};
		LoadStringW(m_instance, IDS_METRICS_OPEN, label.data(), static_cast<int>(label.size()));
		m_detailsButton = CreateWindowExW(0, L"BUTTON", label.data(),
			toolbarBtnStyle | WS_VISIBLE,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONNECTION_DETAILS_CONTROL_ID)),
			m_instance, nullptr);
		if (m_detailsButton == nullptr)
			return false;
		ApplyFont(m_detailsButton, m_uiFont);
	}

	const std::array<HWND, 14> controls = {
		m_addressLabel,
		m_addressEdit,
		m_portLabel,
		m_portEdit,
		m_keyLabel,
		m_keyEdit,
		m_connectButton,
		m_controlButton,
		m_commandLabel,
		m_commandEdit,
		m_commandButton,
		m_statusLabel,
		m_sessionHost,
		m_logEdit
	};
	if (std::any_of(controls.begin(), controls.end(), [](HWND control) {
		return control == nullptr;
	}))
		return false;

	for (HWND control : controls)
		ApplyFont(control, m_uiFont);
	if (m_monoFont != nullptr && m_logEdit != nullptr)
		ApplyFont(m_logEdit, m_monoFont);
	if (m_controller != nullptr && m_controller->supportsControlToggle() && !terminalOnly && !isManagedViewer())
		ShowWindow(m_controlButton, SW_SHOW);
	if (terminalOnly)
	{
		applyTerminalOnlyLayoutMode();
	}
	else if (isManagedViewer())
	{
		m_drawerExpanded = false;
		m_windowedBasketExpanded = false;
		updateDrawerVisibility();
		updateWindowedBasketVisibility();
	}
	else if (m_controller != nullptr && m_controller->supportsCommandSubmission())
	{
		ShowWindow(m_commandLabel, SW_SHOW);
		ShowWindow(m_commandEdit, SW_SHOW);
		ShowWindow(m_commandButton, SW_SHOW);
	}
	SendMessageW(m_addressEdit, EM_SETLIMITTEXT, 255, 0);
	SendMessageW(m_portEdit, EM_SETLIMITTEXT, 5, 0);
	SendMessageW(m_keyEdit, EM_SETLIMITTEXT, 64, 0);
	SendMessageW(m_commandEdit, EM_SETLIMITTEXT, 4096, 0);
	SendMessageW(m_logEdit, EM_SETLIMITTEXT, static_cast<WPARAM>(MAXIMUM_LOG_EDIT_CHARS), 0);
	SendMessageW(m_commandEdit, EM_SETCUEBANNER, TRUE,
		reinterpret_cast<LPARAM>(L"输入单条命令按回车执行，或点「开终端」开启交互命令行"));
	SetWindowSubclass(m_commandEdit, &CommandEditSubclassProc, COMMAND_EDIT_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(m_window));
	SetWindowSubclass(m_logEdit, &LogEditSubclassProc, LOG_EDIT_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(m_commandEdit));
	{
		RDSModernEditColors editColors{};
		editColors.outerBackground = managedUi ? VIEWER_CANVAS_BG : GetSysColor(COLOR_BTNFACE);
		editColors.cornerRadiusDip = 5;
		editColors.horizontalPaddingDip = 8;
		for (HWND edit : {m_addressEdit, m_portEdit, m_keyEdit, m_commandEdit})
			InstallModernEditStyle(edit, editColors);
	}
	if (managedUi)
	{
		for (HWND btn : {m_connectButton, m_controlButton, m_commandButton, m_fullscreenButton,
			m_quickFileButton, m_quickDisplayButton, m_quickTerminalButton, m_quickDiagnosticsButton,
			m_copyAiPromptButton, m_quickBatchButton, m_logViewSwitchButton, m_quickRecordButton,
			m_qualityButton, m_wallpaperButton, m_audioButton, m_cursorButton, m_scaleModeButton, m_drawerButton,
			m_windowedBasketButton, m_showLauncherButton,
			m_whiteboardButton, m_clearWhiteboardButton, m_detailsButton})
		{
			InstallButtonHoverTracking(btn);
		}
	}
	RDSPersistentConnection savedConnection;
	if (SUCCEEDED(LoadPersistentConnection(
		m_role == RDSRelayRole::ServerRelayRole,
		&savedConnection)))
	{
		SetWindowTextW(m_addressEdit, savedConnection.address.c_str());
		SetWindowTextW(m_portEdit, std::to_wstring(savedConnection.port).c_str());
		appendLog(L"Relay endpoint loaded; one-time tokens are never restored from storage.");
		SecureZeroMemory(
			savedConnection.pairingKey.data(),
			savedConnection.pairingKey.size() * sizeof(wchar_t));
		savedConnection.pairingKey.clear();
	}
	if (m_role == RDSRelayRole::ServerRelayRole)
		generatePairingToken();

	RECT clientArea = {};
	GetClientRect(m_window, &clientArea);
	layoutControls(clientArea.right, clientArea.bottom);
	SetFocus(m_keyEdit);
	appendLog(L"Application initialized. Pairing uses a short-lived token over authenticated TLS.");
	return SetTimer(
		m_window,
		CONTROL_LEASE_TIMER_ID,
		CONTROL_LEASE_TIMER_INTERVAL_MILLISECONDS,
		nullptr) != 0;
}

bool RDSRelayAppWindow::createApplicationMenu()
{
	HMENU applicationMenu = CreateMenu();
	HMENU fileMenu = CreatePopupMenu();
	HMENU sessionMenu = CreatePopupMenu();
	HMENU toolsMenu = CreatePopupMenu();
	HMENU pairingMenu = CreatePopupMenu();
	HMENU helpMenu = CreatePopupMenu();
	if (applicationMenu == nullptr || fileMenu == nullptr
		|| sessionMenu == nullptr || toolsMenu == nullptr || pairingMenu == nullptr
		|| helpMenu == nullptr)
		return false;

	AppendMenuW(fileMenu, MF_STRING, EXIT_MENU_ID, L"关闭窗口(&X)");
	InsertMenuW(fileMenu, 0, MF_BYPOSITION | MF_STRING, SEND_FILE_MENU_ID, L"发送文件(&S)...");
	InsertMenuW(fileMenu, 1, MF_BYPOSITION | MF_STRING, CANCEL_FILE_TASKS_MENU_ID, L"取消文件／备份传输(&C)");
	InsertMenuW(
		fileMenu,
		1,
		MF_BYPOSITION
			| (m_controller != nullptr && m_controller->supportsApplicationAction(
				RDSApplicationAction::OfferBackupApplicationAction) ? MF_STRING : MF_GRAYED),
		OFFER_BACKUP_MENU_ID,
		L"创建并上传备份(&B)...");
	AppendMenuW(sessionMenu, MF_STRING, CONNECT_MENU_ID, L"连接／重新注册(&C)");
	AppendMenuW(sessionMenu, MF_STRING, DISCONNECT_MENU_ID, L"断开连接(&D)");
	if (m_role == RDSRelayRole::ServerRelayRole)
		AppendMenuW(sessionMenu, MF_STRING, REGISTRATION_RECOVERY_MENU_ID, L"中继断线后自动重试注册");
	AppendMenuW(sessionMenu, MF_SEPARATOR, 0, nullptr);
	UINT selectedBackend = RDP_BACKEND_AUTO_MENU_ID;
	for (const auto &item : RDP_BACKEND_MENU_ITEMS)
	{
		AppendMenuW(sessionMenu, MF_STRING, item.id, item.label);
		if (m_backendPolicy == item.policy)
			selectedBackend = item.id;
	}
	CheckMenuRadioItem(sessionMenu, RDP_BACKEND_AUTO_MENU_ID, RDP_BACKEND_LOOPBACK_MENU_ID,
		selectedBackend, MF_BYCOMMAND);
	AppendMenuW(
		toolsMenu,
		m_role == RDSRelayRole::ServerRelayRole && m_ownerWindow == nullptr
			&& m_privilegeStatusKnown && !m_isElevated
			? MF_STRING : MF_STRING | MF_GRAYED,
		RESTART_ELEVATED_MENU_ID,
		L"以管理员身份重启被控端(&A)...");
	AppendMenuW(toolsMenu, MF_SEPARATOR, 0, nullptr);
	if (m_controller != nullptr && m_controller->supportsApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction))
	{
		const auto label = SessionUiText(m_instance, IDS_SESSION_SUBMIT_RDP_BATCH, L"执行命令栏中的 RDP 批处理");
		AppendMenuW(toolsMenu, MF_STRING, SUBMIT_RDP_BATCH_MENU_ID, label.c_str());
	}
	if (m_role == RDSRelayRole::ClientRelayRole)
	{
		AppendMenuW(toolsMenu, MF_STRING, SEND_BATCH_FILE_MENU_ID, L"选择本地 .bat / .cmd 批处理执行(&B)...");
		AppendMenuW(toolsMenu, MF_STRING, COPY_AI_PROMPT_MENU_ID, L"复制 AI 诊断与排障提示词(&P)");
	}
	if (m_controller != nullptr
		&& m_controller->supportsApplicationAction(RDSApplicationAction::CancelExecutionApplicationAction))
	{
		AppendMenuW(toolsMenu, MF_STRING, CANCEL_EXECUTION_MENU_ID, L"停止当前远程命令／终端");
	}
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::RequestDiagnosticsApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		REQUEST_DIAGNOSTICS_MENU_ID,
		L"采集诊断信息（远程 AI 辅助）(&D)...");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::CycleSharedDisplayApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		CYCLE_DISPLAY_MENU_ID,
		L"切换共享显示器（双屏）(&M)");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::ToggleRecordingApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		TOGGLE_RECORDING_MENU_ID,
		L"开始／停止录屏(&R)...");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::ToggleTerminalApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		TOGGLE_TERMINAL_MENU_ID,
		L"打开／关闭远程交互终端(&T)");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::BrowseRemoteFilesApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		BROWSE_REMOTE_FILES_MENU_ID,
		L"浏览对方授权目录(&F)");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::DownloadRemoteFileApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		DOWNLOAD_REMOTE_FILE_MENU_ID,
		L"下载命令框中的远程路径");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		GENERATE_PAIRING_TOKEN_MENU_ID,
		L"生成／轮换一次性令牌(&G)");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		COPY_PAIRING_TOKEN_MENU_ID,
		L"复制一次性令牌(&C)");
	AppendMenuW(pairingMenu, MF_STRING, SAVE_PAIRING_MENU_ID, L"安全保存中继地址(&S)...");
	AppendMenuW(pairingMenu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(pairingMenu, MF_STRING, VIEW_TRUSTED_DEVICES_MENU_ID, L"查看已信任设备(&V)...");
	AppendMenuW(pairingMenu, MF_STRING, REVOKE_TRUSTED_DEVICES_MENU_ID, L"撤销全部信任设备(&R)...");
	AppendMenuW(pairingMenu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(pairingMenu, MF_STRING, FORGET_PAIRING_MENU_ID, L"清除已保存配对(&F)");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		ENABLE_STARTUP_MENU_ID,
		L"开启登录可见自启动(&E)");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		DISABLE_STARTUP_MENU_ID,
		L"关闭自启动");
	AppendMenuW(helpMenu, MF_STRING, ABOUT_MENU_ID, L"关于(&A)");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(fileMenu),
		L"文件(&F)");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(sessionMenu),
		L"会话(&S)");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(toolsMenu),
		L"工具(&T)");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(pairingMenu),
		L"配对(&P)");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(helpMenu),
		L"帮助(&H)");
	if (SetMenu(m_window, applicationMenu) == FALSE)
	{
		DestroyMenu(applicationMenu);
		return false;
	}
	m_sessionMenu = sessionMenu;
	setConnectionControlsEnabled(true);
	return true;
}

bool RDSRelayAppWindow::createRemoteFilesPanel()
{
	for (HWND control : {m_connectButton, m_statusLabel, m_controlButton, m_commandLabel, m_commandEdit,
		m_commandButton, m_logEdit})
	{
		ShowWindow(control, SW_HIDE);
	}
	SetWindowTextW(m_sessionHost, L"");
	RDSRemoteFileActions actions{};
	actions.browse = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::BrowseRemoteFilesApplicationAction, path, status);
	};
	actions.download = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::DownloadRemoteFileApplicationAction, path, status);
	};
	actions.send = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->offerFile(path, status);
	};
	actions.cancel = [this](std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::CancelFileTasksApplicationAction, L"", status);
	};
	actions.beginJob = [this](const RDSFileJob &job, std::uint64_t *requestId, std::wstring *status)
	{
		return m_controller->beginFileJob(job, requestId, status);
	};
	actions.progress = [this]() { return m_controller->fileProgress(); };
	actions.details = [this]() { showConnectionDetails(); };
	actions.disconnect = [this]()
	{
		PostMessageW(m_window, WM_CLOSE, 0, 0);
	};
	m_remoteFiles = std::make_unique<RDSRemoteFilesPanel>();
	if (!m_remoteFiles->init(m_sessionHost, m_fileQueueKey, m_filePeerCode, std::move(actions)))
		return false;
	m_remoteFiles->setRequireHostAuth(m_fileRequireHostAuth);
	return true;
}

LRESULT CALLBACK RDSRelayAppWindow::filesPopupProcedure(
	HWND window,
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(longParameter);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
		using EnableNcDpiFn = BOOL (WINAPI *)(HWND);
		if (const HMODULE user32 = GetModuleHandleW(L"user32.dll"))
		{
			if (const auto enableNcDpi = reinterpret_cast<EnableNcDpiFn>(
				GetProcAddress(user32, "EnableNonClientDpiScaling")))
			{
				(void)enableNcDpi(window);
			}
		}
		return DefWindowProcW(window, message, wordParameter, longParameter);
	}
	auto *self = reinterpret_cast<RDSRelayAppWindow *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (self == nullptr)
		return DefWindowProcW(window, message, wordParameter, longParameter);
	switch (message)
	{
	case WM_GETMINMAXINFO:
	{
		auto *mmi = reinterpret_cast<MINMAXINFO *>(longParameter);
		if (mmi != nullptr)
		{
			mmi->ptMinTrackSize.x = self->scaled(520);
			mmi->ptMinTrackSize.y = self->scaled(360);
		}
		return 0;
	}
	case WM_SIZE:
		if (self->m_remoteFiles)
			self->m_remoteFiles->resize();
		return 0;
	case WM_DPICHANGED:
	{
		const int newDpi = HIWORD(wordParameter);
		if (newDpi > 0 && self->m_remoteFiles)
			self->m_remoteFiles->setDpi(newDpi);
		const RECT *suggested = reinterpret_cast<const RECT *>(longParameter);
		if (suggested != nullptr)
		{
			SetWindowPos(window, nullptr, suggested->left, suggested->top,
				suggested->right - suggested->left, suggested->bottom - suggested->top,
				SWP_NOZORDER | SWP_NOACTIVATE);
		}
		return 0;
	}
	case WM_DROPFILES:
		if (self->m_remoteFiles)
		{
			self->m_remoteFiles->handleShellDrop(window, reinterpret_cast<HDROP>(wordParameter));
			return 0;
		}
		break;
	case WM_KEYDOWN:
		if (wordParameter == VK_ESCAPE)
		{
			PostMessageW(window, WM_CLOSE, 0, 0);
			return 0;
		}
		break;
	case WM_CLOSE:
	{
		bool transferActive = false;
		if (self->m_controller != nullptr)
		{
			const auto progress = self->m_controller->fileProgress();
			transferActive = progress.state == RDSFileProgressState::WaitingFileProgressState
				|| progress.state == RDSFileProgressState::TransferringFileProgressState;
		}
		if (transferActive && self->m_remoteFiles)
			ShowWindow(window, SW_HIDE);
		else
			self->closeInSessionFilesWindow();
		self->restoreViewerFocus();
		return 0;
	}
	case WM_NCDESTROY:
		SetWindowLongPtrW(window, GWLP_USERDATA, 0);
		if (self->m_filesPopupWindow == window)
		{
			self->m_remoteFiles.reset();
			self->m_filesPopupWindow = nullptr;
		}
		break;
	default:
		break;
	}
	return DefWindowProcW(window, message, wordParameter, longParameter);
}

void RDSRelayAppWindow::openInSessionFilesWindow()
{
	if (m_controller == nullptr || m_window == nullptr || m_fileOnly)
		return;
	if (m_filesPopupWindow != nullptr && IsWindow(m_filesPopupWindow))
	{
		if (!m_remoteFiles)
		{
			DestroyWindow(m_filesPopupWindow);
			m_filesPopupWindow = nullptr;
		}
		else
		{
			if (IsIconic(m_filesPopupWindow))
				ShowWindow(m_filesPopupWindow, SW_RESTORE);
			else
				ShowWindow(m_filesPopupWindow, SW_SHOWNORMAL);
			SetWindowPos(
				m_filesPopupWindow,
				m_fullscreen ? HWND_TOPMOST : HWND_NOTOPMOST,
				0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
			m_remoteFiles->resize();
			SetForegroundWindow(m_filesPopupWindow);
			RedrawWindow(
				m_filesPopupWindow, nullptr, nullptr,
				RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME | RDW_UPDATENOW);
			if (m_controller->supportsManagedFiles())
				m_remoteFiles->setReady(true, true);
			return;
		}
	}
	constexpr wchar_t POPUP_CLASS[] = L"RDSInSessionFilesPopup";
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = &RDSRelayAppWindow::filesPopupProcedure;
	wc.hInstance = m_instance;
	wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	wc.lpszClassName = POPUP_CLASS;
	wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
	RegisterClassExW(&wc);

	const int popupWidth = scaled(880);
	const int popupHeight = scaled(600);
	int x = CW_USEDEFAULT;
	int y = CW_USEDEFAULT;
	RECT ownerRect{};
	if (GetWindowRect(m_window, &ownerRect))
	{
		x = ownerRect.left + ((ownerRect.right - ownerRect.left) - popupWidth) / 2;
		y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - popupHeight) / 2;
	}
	m_filesPopupWindow = CreateWindowExW(
		m_fullscreen ? WS_EX_TOPMOST : 0,
		POPUP_CLASS,
		isTerminalOnlyWindow()
			? L"远程文件传输（纯 TLS 应急通道 · 全磁盘免确认直传）"
			: L"远程文件传输（桌面会话 · 全磁盘免确认直传）",
		WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		x, y, popupWidth, popupHeight,
		m_window, nullptr, m_instance, this);
	if (m_filesPopupWindow == nullptr)
		return;
	m_controller->setFileRequireHostAuth(false);
	RDSRemoteFileActions actions{};
	actions.browse = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::BrowseRemoteFilesApplicationAction, path, status);
	};
	actions.download = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::DownloadRemoteFileApplicationAction, path, status);
	};
	actions.send = [this](const std::wstring &path, std::wstring *status)
	{
		return m_controller->offerFile(path, status);
	};
	actions.cancel = [this](std::wstring *status)
	{
		return m_controller->performApplicationAction(RDSApplicationAction::CancelFileTasksApplicationAction, L"", status);
	};
	actions.beginJob = [this](const RDSFileJob &job, std::uint64_t *requestId, std::wstring *status)
	{
		return m_controller->beginFileJob(job, requestId, status);
	};
	actions.progress = [this]() { return m_controller->fileProgress(); };
	actions.details = [this]() { showConnectionDetails(); };
	actions.disconnect = [this]()
	{
		if (m_filesPopupWindow != nullptr && IsWindow(m_filesPopupWindow))
			PostMessageW(m_filesPopupWindow, WM_CLOSE, 0, 0);
		else
			restoreViewerFocus();
	};
	m_remoteFiles = std::make_unique<RDSRemoteFilesPanel>();
	if (!m_remoteFiles->init(m_filesPopupWindow, m_fileQueueKey, m_filePeerCode, std::move(actions)))
	{
		m_remoteFiles.reset();
		DestroyWindow(m_filesPopupWindow);
		m_filesPopupWindow = nullptr;
		return;
	}
	m_remoteFiles->setRequireHostAuth(false);
	m_remoteFiles->setCloseWindowOnly(true);
	ShowWindow(m_filesPopupWindow, SW_SHOWNORMAL);
	m_remoteFiles->resize();
	RedrawWindow(
		m_filesPopupWindow, nullptr, nullptr,
		RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME | RDW_UPDATENOW);
	m_remoteFiles->setReady(true, m_controller->supportsManagedFiles());
	syncRecordingCaptureExclusions();
}

void RDSRelayAppWindow::closeInSessionFilesWindow()
{
	if (m_filesPopupWindow != nullptr)
	{
		m_remoteFiles.reset();
		if (IsWindow(m_filesPopupWindow))
			DestroyWindow(m_filesPopupWindow);
		m_filesPopupWindow = nullptr;
	}
}

void RDSRelayAppWindow::showConnectionDetails()
{
	if (m_controller == nullptr || m_window == nullptr)
		return;
	if (!m_connectionDetails)
		m_connectionDetails = std::make_unique<RDSConnectionDetails>();
	std::function<HWND()> surface;
	if (isManagedViewer())
		surface = [this]() { return m_controller->viewerSurface(); };
	m_connectionDetails->show(m_window, m_instance, [this]()
	{
		const auto data = m_controller->kcpCounters();
		return data.transport == RDSConnectionTransport::KcpConnectionTransport ? data : m_connection.tcpCounters();
	}, std::move(surface));
	if (HWND detailsHwnd = m_connectionDetails->handle(); detailsHwnd != nullptr && IsWindow(detailsHwnd))
	{
		SetWindowPos(detailsHwnd, m_fullscreen ? HWND_TOPMOST : HWND_TOP,
			0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	syncRecordingCaptureExclusions();
}

void RDSRelayAppWindow::layoutControls(int width, int height)
{
	if (m_fileOnly && m_remoteFiles)
	{
		MoveWindow(m_sessionHost, 0, 0, width, height, TRUE);
		m_remoteFiles->resize();
		return;
	}
	if (m_addressLabel == nullptr)
		return;
	if (m_fullscreen)
	{
		layoutFullscreen(width, height);
		return;
	}

	if (isTerminalOnlyWindow())
	{
		const int pad = scaled(10);
		const int gap = scaled(6);
		const int barHeight = scaled(28);
		const int statusHeight = scaled(22);
		int contentTop = layoutViewerToolbar(width);
		m_viewerToolbarHeight = contentTop;
		if (m_noticeBanner != nullptr && m_noticeBannerVisible)
		{
			const int bannerHeight = scaled(26);
			MoveWindow(m_noticeBanner, pad, contentTop + scaled(4), (std::max)(0, width - 2 * pad), bannerHeight, TRUE);
			contentTop += bannerHeight + scaled(8);
		}
		else
		{
			contentTop += scaled(6);
		}
		const int statusTop = (std::max)(contentTop, height - scaled(4) - statusHeight);
		const int cmdTop = (std::max)(contentTop, statusTop - scaled(6) - barHeight);
		const int logHeight = (std::max)(0, cmdTop - scaled(8) - contentTop);
		MoveWindow(m_logEdit, pad, contentTop, (std::max)(0, width - 2 * pad), logHeight, TRUE);
		const int cmdLabelW = scaled(102);
		const int cmdBtnW = scaled(88);
		const int viewSwitchW = scaled(58);
		MoveWindow(m_commandLabel, pad, cmdTop, cmdLabelW, barHeight, TRUE);
		MoveWindow(m_commandEdit, pad + cmdLabelW + gap, cmdTop,
			(std::max)(scaled(80), width - 2 * pad - cmdLabelW - cmdBtnW - viewSwitchW - 3 * gap), barHeight, TRUE);
		MoveWindow(m_commandButton, (std::max)(pad, width - pad - cmdBtnW - viewSwitchW - gap), cmdTop, cmdBtnW, barHeight, TRUE);
		if (m_logViewSwitchButton != nullptr)
			MoveWindow(m_logViewSwitchButton, (std::max)(pad, width - pad - viewSwitchW), cmdTop, viewSwitchW, barHeight, TRUE);
		MoveWindow(m_statusLabel, pad, statusTop, (std::max)(0, width - 2 * pad), statusHeight, TRUE);
		InvalidateRect(m_window, nullptr, FALSE);
		return;
	}

	if (isManagedViewer())
	{
		const int pad = scaled(8);
		const int gap = scaled(6);
		const int barHeight = scaled(28);
		const int statusHeight = scaled(22);
		int canvasTop = layoutViewerToolbar(width);
		m_viewerToolbarHeight = canvasTop;
		if (m_noticeBanner != nullptr && m_noticeBannerVisible)
		{
			const int bannerHeight = scaled(26);
			MoveWindow(m_noticeBanner, pad, canvasTop + scaled(3), (std::max)(0, width - 2 * pad), bannerHeight, TRUE);
			canvasTop += bannerHeight + scaled(6);
		}
		const int statusTop = (std::max)(canvasTop, height - scaled(4) - statusHeight);
		int canvasBottom = statusTop - scaled(4);
		if (m_drawerExpanded)
		{
			const bool activeTerm = m_controller != nullptr && m_controller->isTerminalReady();
			const int maxDrawer = activeTerm ? scaled(260) : scaled(210);
			const int drawerHeight = (std::min)(maxDrawer, (std::max)(scaled(140), activeTerm ? (height / 3) : (height / 4)));
			const int drawerTop = (std::max)(canvasTop + scaled(80), canvasBottom - drawerHeight);
			canvasBottom = drawerTop - scaled(6);
			const int cmdTop = drawerTop;
			const int cmdLabelW = scaled(96);
			const int cmdBtnW = scaled(76);
			const int viewSwitchW = scaled(54);
			const int batchBtnW = scaled(58);
			const int copyBtnW = scaled(94);
			const int rightToolsW = cmdBtnW + gap + viewSwitchW + gap + batchBtnW + gap + copyBtnW;
			const int editX = pad + cmdLabelW + gap;
			const int editW = (std::max)(scaled(80), width - pad - editX - gap - rightToolsW);
			MoveWindow(m_commandLabel, pad, cmdTop, cmdLabelW, barHeight, TRUE);
			MoveWindow(m_commandEdit, editX, cmdTop, editW, barHeight, TRUE);
			int rx = editX + editW + gap;
			MoveWindow(m_commandButton, rx, cmdTop, cmdBtnW, barHeight, TRUE);
			rx += cmdBtnW + gap;
			if (m_logViewSwitchButton != nullptr)
				MoveWindow(m_logViewSwitchButton, rx, cmdTop, viewSwitchW, barHeight, TRUE);
			rx += viewSwitchW + gap;
			if (m_quickBatchButton != nullptr)
				MoveWindow(m_quickBatchButton, rx, cmdTop, batchBtnW, barHeight, TRUE);
			rx += batchBtnW + gap;
			if (m_copyAiPromptButton != nullptr)
				MoveWindow(m_copyAiPromptButton, rx, cmdTop, copyBtnW, barHeight, TRUE);
			const int logTop = cmdTop + barHeight + scaled(5);
			MoveWindow(m_logEdit, pad, logTop, (std::max)(0, width - 2 * pad),
				(std::max)(0, statusTop - scaled(4) - logTop), TRUE);
		}
		const int sessionHeight = (std::max)(0, canvasBottom - canvasTop);
		MoveWindow(m_sessionHost, 0, canvasTop, width, sessionHeight, TRUE);
		if (m_controller != nullptr)
			m_controller->resize(width, sessionHeight);
		MoveWindow(m_statusLabel, pad, statusTop, (std::max)(0, width - 2 * pad), statusHeight, TRUE);
		InvalidateRect(m_window, nullptr, FALSE);
		return;
	}

	const int margin = scaled(12);
	const int labelHeight = scaled(20);
	const int editHeight = scaled(25);
	const int buttonWidth = scaled(105);
	const int addressWidth = std::max(scaled(140), width / 4);
	const int portWidth = scaled(85);
	const int keyWidth = std::max(scaled(160), width / 4);
	int x = margin;
	const int labelY = margin;
	const int editY = labelY + labelHeight;

	MoveWindow(m_addressLabel, x, labelY, addressWidth, labelHeight, TRUE);
	MoveWindow(m_addressEdit, x, editY, addressWidth, editHeight, TRUE);
	x += addressWidth + margin;
	MoveWindow(m_portLabel, x, labelY, portWidth, labelHeight, TRUE);
	MoveWindow(m_portEdit, x, editY, portWidth, editHeight, TRUE);
	x += portWidth + margin;
	MoveWindow(m_keyLabel, x, labelY, keyWidth, labelHeight, TRUE);
	MoveWindow(m_keyEdit, x, editY, keyWidth, editHeight, TRUE);
	x += keyWidth + margin;
	const bool managedAccess = !m_deviceAccessToken.empty();
	MoveWindow(m_connectButton, managedAccess ? margin : x, managedAccess ? margin : editY,
		buttonWidth, editHeight, TRUE);
	if (m_fullscreenButton != nullptr)
		MoveWindow(m_fullscreenButton, margin + buttonWidth + margin, margin, scaled(100), editHeight, TRUE);
	if (m_detailsButton != nullptr)
		MoveWindow(m_detailsButton, (std::max)(margin, width - margin - scaled(106)), margin, scaled(106), editHeight, TRUE);
	if (m_whiteboardButton != nullptr)
	{
		MoveWindow(m_whiteboardButton, (std::max)(margin, width - margin - scaled(276)), margin, scaled(76), editHeight, TRUE);
		MoveWindow(m_clearWhiteboardButton, (std::max)(margin, width - margin - scaled(194)), margin, scaled(82), editHeight, TRUE);
	}

	const int statusY = (managedAccess ? margin : editY) + editHeight + margin;
	const bool showControlButton = m_controller != nullptr
		&& m_controller->supportsControlToggle();
	const int controlWidth = showControlButton ? scaled(120) : 0;
	MoveWindow(
		m_statusLabel,
		margin,
		statusY,
		std::max(0, width - 2 * margin - controlWidth - (showControlButton ? margin : 0)),
		labelHeight,
		TRUE);
	if (showControlButton)
	{
		MoveWindow(
			m_controlButton,
			std::max(margin, width - margin - controlWidth),
			statusY - scaled(3),
			controlWidth,
			editHeight,
			TRUE);
	}

	const bool showCommand = m_controller != nullptr
		&& m_controller->supportsCommandSubmission();
	int sessionY = statusY + editHeight + margin;
	if (showCommand)
	{
		const int commandLabelWidth = scaled(125);
		const int commandButtonWidth = scaled(125);
		MoveWindow(
			m_commandLabel,
			margin,
			sessionY + scaled(3),
			commandLabelWidth,
			labelHeight,
			TRUE);
		MoveWindow(
			m_commandEdit,
			margin + commandLabelWidth,
			sessionY,
			(std::max)(0, width - 3 * margin - commandLabelWidth - commandButtonWidth),
			editHeight,
			TRUE);
		MoveWindow(
			m_commandButton,
			(std::max)(margin, width - margin - commandButtonWidth),
			sessionY,
			commandButtonWidth,
			editHeight,
			TRUE);
		sessionY += editHeight + margin;
	}
	const int logHeight = (std::min)(scaled(150), (std::max)(scaled(90), height / 4));
	const int logY = (std::max)(sessionY, height - margin - logHeight);
	const int sessionHeight = (std::max)(0, logY - sessionY - margin);
	MoveWindow(
		m_sessionHost,
		margin,
		sessionY,
		(std::max)(0, width - 2 * margin),
		sessionHeight,
		TRUE);
	if (m_controller != nullptr)
		m_controller->resize((std::max)(0, width - 2 * margin), sessionHeight);
	MoveWindow(
		m_logEdit,
		margin,
		logY,
		std::max(0, width - 2 * margin),
		std::max(0, height - logY - margin),
		TRUE);
}

int RDSRelayAppWindow::layoutViewerToolbar(int width)
{
	const int pad = scaled(8);
	const int gap = scaled(4);
	const int buttonHeight = scaled(28);
	const int usableWidth = (std::max)(1, width - 2 * pad);
	const int textPadX = scaled(14);
	int x = pad;
	int y = scaled(6);
	struct RDSButtonSlot
	{
		HWND control;
		int minWidth;
	};
	std::vector<RDSButtonSlot> buttons;
	if (isTerminalOnlyWindow())
	{
		buttons = {
			{m_quickTerminalButton, 68},
			{m_quickDiagnosticsButton, 62},
			{m_copyAiPromptButton, 92},
			{m_quickFileButton, 60},
			{m_quickBatchButton, 58},
			{m_detailsButton, 64},
			{m_showLauncherButton, 58},
			{m_connectButton, 68}
		};
	}
	else
	{
		buttons = {
			{m_fullscreenButton, m_fullscreen ? 84 : 54},
			{m_quickFileButton, 54}, {m_quickTerminalButton, 54}, {m_quickDiagnosticsButton, 56},
			{m_audioButton, 58},
			{m_windowedBasketButton, m_windowedBasketExpanded ? 84 : 68},
			{m_showLauncherButton, 54},
			{m_controlButton, 66}, {m_quickDisplayButton, 44},
			{m_qualityButton, 68}, {m_wallpaperButton, 56}, {m_cursorButton, 68}, {m_scaleModeButton, 68},
			{m_quickRecordButton, 46},
			{m_whiteboardButton, 46}, {m_clearWhiteboardButton, 46},
			{m_detailsButton, 60}, {m_drawerButton, 64},
			{m_connectButton, 64}
		};
	}
	const HDC measureDc = m_window != nullptr ? GetDC(m_window) : nullptr;
	const HGDIOBJ oldFont = (measureDc != nullptr && m_uiFont != nullptr)
		? SelectObject(measureDc, m_uiFont) : nullptr;
	struct RDSButtonPlacement
	{
		HWND control;
		RECT rect;
	};
	std::vector<RDSButtonPlacement> placements;
	placements.reserve(buttons.size());
	bool anyChanged = false;
	for (const auto &button : buttons)
	{
		if (button.control == nullptr || !(GetWindowLongPtrW(button.control, GWL_STYLE) & WS_VISIBLE))
			continue;
		int desiredWidth = scaled(button.minWidth);
		if (measureDc != nullptr)
		{
			wchar_t text[128] = {};
			const int len = GetWindowTextW(button.control, text, static_cast<int>(std::size(text)));
			SIZE textSize{};
			if (len > 0 && GetTextExtentPoint32W(measureDc, text, len, &textSize))
				desiredWidth = (std::max)(desiredWidth, static_cast<int>(textSize.cx) + textPadX);
		}
		const int buttonWidth = (std::min)(usableWidth, desiredWidth);
		if (x != pad && x + buttonWidth > pad + usableWidth)
		{
			x = pad;
			y += buttonHeight + gap;
		}
		const RECT target{x, y, x + buttonWidth, y + buttonHeight};
		RECT current{};
		if (GetWindowRect(button.control, &current))
		{
			MapWindowPoints(nullptr, m_window, reinterpret_cast<POINT *>(&current), 2);
			if (!EqualRect(&current, &target))
				anyChanged = true;
		}
		else
		{
			anyChanged = true;
		}
		placements.push_back({button.control, target});
		x += buttonWidth + gap;
	}
	if (oldFont != nullptr)
		SelectObject(measureDc, oldFont);
	if (measureDc != nullptr)
		ReleaseDC(m_window, measureDc);

	const int totalHeight = y + buttonHeight + scaled(7);
	if (anyChanged && !placements.empty())
	{
		HDWP defer = BeginDeferWindowPos(static_cast<int>(placements.size()));
		for (const auto &item : placements)
		{
			const int w = item.rect.right - item.rect.left;
			const int h = item.rect.bottom - item.rect.top;
			if (defer != nullptr)
			{
				defer = DeferWindowPos(
					defer, item.control, nullptr,
					item.rect.left, item.rect.top, w, h,
					SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
			}
			else
			{
				SetWindowPos(
					item.control, nullptr,
					item.rect.left, item.rect.top, w, h,
					SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
			}
		}
		if (defer != nullptr)
			EndDeferWindowPos(defer);
		if (m_window != nullptr)
		{
			const RECT band{0, 0, width, (std::max)(m_viewerToolbarHeight, totalHeight)};
			RedrawWindow(m_window, &band, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
		}
	}
	return totalHeight;
}

void RDSRelayAppWindow::syncViewerToolbarLayout()
{
	if (m_fullscreen || m_window == nullptr || !isManagedSessionUi() || m_addressLabel == nullptr)
		return;
	RECT area{};
	if (!GetClientRect(m_window, &area) || area.right <= 0)
		return;
	const int previousHeight = m_viewerToolbarHeight;
	const int nextHeight = layoutViewerToolbar(area.right);
	if (nextHeight != previousHeight)
	{
		layoutControls(area.right, area.bottom);
		const RECT band{0, 0, area.right, (std::max)(previousHeight, nextHeight)};
		RedrawWindow(m_window, &band, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
	}
}

void RDSRelayAppWindow::layoutFullscreen(int width, int height)
{
	m_viewerToolbarHeight = 0;
	int sessionHeight = height;
	if (m_noticeBanner != nullptr && m_noticeBannerVisible)
	{
		const int bannerHeight = scaled(26);
		sessionHeight = (std::max)(0, height - bannerHeight);
		MoveWindow(m_noticeBanner, 0, sessionHeight, width, bannerHeight, TRUE);
	}
	MoveWindow(m_sessionHost, 0, 0, width, sessionHeight, TRUE);
	if (m_controller != nullptr)
		m_controller->resize(width, sessionHeight);
	updateFullscreenBasketWindow();
}

void RDSRelayAppWindow::toggleDrawer(bool forceExpand)
{
	if (!isManagedViewer() || m_fullscreen)
		return;
	const bool next = forceExpand ? true : !m_drawerExpanded;
	if (next == m_drawerExpanded)
		return;
	m_drawerExpanded = next;
	updateDrawerVisibility();
	RECT clientArea{};
	if (GetClientRect(m_window, &clientArea))
		layoutControls(clientArea.right, clientArea.bottom);
}

void RDSRelayAppWindow::updateDrawerVisibility()
{
	if (!isManagedViewer())
		return;
	const bool show = m_drawerExpanded && !m_fullscreen;
	const bool showCommand = show && m_controller != nullptr && m_controller->supportsCommandSubmission();
	ShowWindow(m_commandLabel, showCommand ? SW_SHOW : SW_HIDE);
	ShowWindow(m_commandEdit, showCommand ? SW_SHOW : SW_HIDE);
	ShowWindow(m_commandButton, showCommand ? SW_SHOW : SW_HIDE);
	if (m_quickBatchButton != nullptr)
		ShowWindow(m_quickBatchButton, showCommand ? SW_SHOW : SW_HIDE);
	if (m_logViewSwitchButton != nullptr)
		ShowWindow(m_logViewSwitchButton, show ? SW_SHOW : SW_HIDE);
	if (m_copyAiPromptButton != nullptr)
		ShowWindow(m_copyAiPromptButton, show ? SW_SHOW : SW_HIDE);
	ShowWindow(m_logEdit, show ? SW_SHOW : SW_HIDE);
	if (m_drawerButton != nullptr)
	{
		const bool termActive = m_controller != nullptr && m_controller->isTerminalReady();
		SetWindowTextW(m_drawerButton,
			m_drawerExpanded ? (m_showingTerminalView ? L"收起终端" : L"收起日志")
				: (termActive ? L"展开终端" : L"指令／日志"));
	}
}

void RDSRelayAppWindow::toggleWindowedBasket()
{
	if (!isManagedViewer() || m_fullscreen)
		return;
	m_windowedBasketExpanded = !m_windowedBasketExpanded;
	updateWindowedBasketVisibility();
	updateWhiteboardControls();
	RECT clientArea{};
	if (GetClientRect(m_window, &clientArea))
		layoutControls(clientArea.right, clientArea.bottom);
}

void RDSRelayAppWindow::updateWindowedBasketVisibility()
{
	if (!isManagedViewer())
		return;
	const bool showSecondary = !m_fullscreen && m_windowedBasketExpanded;
	const bool showControl = showSecondary && m_controller != nullptr && m_controller->supportsControlToggle();
	if (m_controlButton != nullptr)
		ShowWindow(m_controlButton, showControl ? SW_SHOWNA : SW_HIDE);
	if (m_quickDisplayButton != nullptr)
	{
		const bool displayAvailable = m_controller != nullptr
			&& m_controller->supportsApplicationAction(RDSApplicationAction::CycleSharedDisplayApplicationAction);
		ShowWindow(m_quickDisplayButton, (showSecondary && displayAvailable) ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_quickDisplayButton, displayAvailable ? TRUE : FALSE);
	}
	if (m_detailsButton != nullptr)
		ShowWindow(m_detailsButton, showSecondary ? SW_SHOWNA : SW_HIDE);
	if (m_drawerButton != nullptr)
	{
		const bool termActive = m_controller != nullptr && m_controller->isTerminalReady();
		ShowWindow(m_drawerButton, (!m_fullscreen && (showSecondary || termActive)) ? SW_SHOWNA : SW_HIDE);
	}
	if (m_windowedBasketButton != nullptr)
	{
		ShowWindow(m_windowedBasketButton, !m_fullscreen ? SW_SHOWNA : SW_HIDE);
		SetWindowTextW(m_windowedBasketButton, m_windowedBasketExpanded ? L"收起工具篮 ▲" : L"工具篮 ▾");
		InvalidateRect(m_windowedBasketButton, nullptr, FALSE);
	}
	if (m_showLauncherButton != nullptr)
		ShowWindow(m_showLauncherButton, !m_fullscreen ? SW_SHOWNA : SW_HIDE);
	syncViewerToolbarLayout();
}

void RDSRelayAppWindow::showOwnerLauncher()
{
	if (m_ownerWindow == nullptr || !IsWindow(m_ownerWindow))
		return;
	if (!IsWindowVisible(m_ownerWindow))
		ShowWindow(m_ownerWindow, SW_SHOW);
	if (IsIconic(m_ownerWindow))
		ShowWindow(m_ownerWindow, SW_RESTORE);
	SetForegroundWindow(m_ownerWindow);
}

void RDSRelayAppWindow::restoreViewerFocus()
{
	if (!m_viewerStreaming || m_controller == nullptr)
		return;
	if (m_controller->focusViewerInput())
		return;
	const HWND surface = m_controller->viewerSurface();
	if (surface != nullptr && IsWindowVisible(surface))
		SetFocus(surface);
}

void RDSRelayAppWindow::updateWhiteboardControls()
{
	auto setTextIfChanged = [](HWND control, const wchar_t *text)
	{
		if (control == nullptr || text == nullptr)
			return;
		wchar_t current[128] = {};
		const int len = GetWindowTextW(control, current, static_cast<int>(std::size(current)));
		if (len < 0 || std::wcscmp(current, text) != 0)
			SetWindowTextW(control, text);
	};
	updateViewerOptionControls();
	if (m_whiteboardButton == nullptr || m_controller == nullptr)
		return;
	const bool available = m_viewerStreaming
		&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleWhiteboardApplicationAction);
	const bool drawing = available
		&& m_controller->supportsApplicationAction(RDSApplicationAction::ClearWhiteboardApplicationAction);
	const bool opening = available && m_controller->isWhiteboardOpening();
	const bool showWhiteboard = !m_fullscreen && m_viewerStreaming && (m_windowedBasketExpanded || drawing);
	ShowWindow(m_whiteboardButton, showWhiteboard ? SW_SHOWNA : SW_HIDE);
	const bool wasDrawing = (GetWindowLongPtrW(m_clearWhiteboardButton, GWL_STYLE) & WS_VISIBLE) != 0;
	const bool showClear = !m_fullscreen && drawing;
	ShowWindow(m_clearWhiteboardButton, showClear ? SW_SHOWNA : SW_HIDE);
	if (!wasDrawing && drawing)
		setStatus(L"白板已开启：按住鼠标左键直接批注，点击「结束白板」恢复远程键鼠控制。");
	EnableWindow(m_whiteboardButton, available && !opening);
	const auto label = opening ? SessionUiText(m_instance, IDS_SESSION_WHITEBOARD_OPENING, L"Opening...")
		: SessionUiText(m_instance, drawing ? IDS_SESSION_WHITEBOARD_CLOSE : IDS_SESSION_WHITEBOARD,
			drawing ? L"End whiteboard" : L"Whiteboard");
	setTextIfChanged(m_whiteboardButton, label.c_str());
	syncViewerToolbarLayout();
	if (m_fullscreen)
		updateFullscreenBasketWindow();
}

void RDSRelayAppWindow::updateViewerOptionControls()
{
	if (m_controller == nullptr)
		return;
	auto setTextIfChanged = [](HWND control, const wchar_t *text)
	{
		if (control == nullptr || text == nullptr)
			return;
		wchar_t current[128] = {};
		const int len = GetWindowTextW(control, current, static_cast<int>(std::size(current)));
		if (len < 0 || std::wcscmp(current, text) != 0)
			SetWindowTextW(control, text);
	};
	const bool basketOpen = !isManagedViewer() || m_windowedBasketExpanded;
	if (m_quickDisplayButton != nullptr)
	{
		const bool available = m_controller->supportsApplicationAction(
			RDSApplicationAction::CycleSharedDisplayApplicationAction);
		const bool wantVisible = isManagedViewer()
			? (!m_fullscreen && m_viewerStreaming && basketOpen && available)
			: (!m_fullscreen && !isTerminalOnlyWindow() && available);
		ShowWindow(m_quickDisplayButton, wantVisible ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_quickDisplayButton, available ? TRUE : FALSE);
	}
	if (m_qualityButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::CycleColorDepthApplicationAction);
		ShowWindow(m_qualityButton, (!m_fullscreen && m_viewerStreaming && basketOpen) ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_qualityButton, available);
		const long bpp = m_controller->viewerColorDepth();
		const wchar_t *label = bpp <= 16 ? L"模式:流畅" : (bpp <= 24 ? L"模式:均衡" : L"模式:清晰");
		setTextIfChanged(m_qualityButton, label);
	}
	if (m_wallpaperButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleRemoteWallpaperApplicationAction);
		ShowWindow(m_wallpaperButton, (!m_fullscreen && m_viewerStreaming && basketOpen) ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_wallpaperButton, available);
		setTextIfChanged(m_wallpaperButton, m_controller->isRemoteWallpaperHidden() ? L"恢复壁纸" : L"去壁纸");
	}
	if (m_audioButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleRemoteAudioApplicationAction);
		const bool audioOn = m_controller->isRemoteAudioEnabled();
		const bool wasVisible = (GetWindowLongPtrW(m_audioButton, GWL_STYLE) & WS_VISIBLE) != 0;
		const bool wantVisible = !m_fullscreen && m_viewerStreaming && !isTerminalOnlyWindow();
		ShowWindow(m_audioButton, wantVisible ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_audioButton, available);
		setTextIfChanged(m_audioButton, audioOn ? L"声音:开" : L"声音:关");
		InvalidateRect(m_audioButton, nullptr, FALSE);
		(void)wasVisible;
	}
	if (m_cursorButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleDotCursorApplicationAction);
		ShowWindow(m_cursorButton, (!m_fullscreen && m_viewerStreaming && basketOpen) ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_cursorButton, available);
		const RDSViewerCursorMode mode = m_controller->cursorMode();
		const wchar_t *label = mode == RDSViewerCursorMode::DotCursorMode
			? L"光标:圆点"
			: (mode == RDSViewerCursorMode::StandardCursorMode ? L"光标:标准" : L"光标:远端");
		setTextIfChanged(m_cursorButton, label);
	}
	if (m_scaleModeButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::CycleScaleModeApplicationAction);
		ShowWindow(m_scaleModeButton, (!m_fullscreen && m_viewerStreaming && basketOpen) ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_scaleModeButton, available);
		const RDSViewerScaleMode sm = m_controller->scaleMode();
		const wchar_t *scaleLabel = sm == RDSViewerScaleMode::SmartFillScaleMode
			? L"画面:自适应"
			: (sm == RDSViewerScaleMode::NativePixelScaleMode ? L"画面:1:1" : L"画面:铺满");
		setTextIfChanged(m_scaleModeButton, scaleLabel);
	}
	if (m_quickRecordButton != nullptr)
	{
		const bool available = m_viewerStreaming
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleRecordingApplicationAction);
		const bool recording = m_controller->hasPendingRecording();
		const bool wasVisible = (GetWindowLongPtrW(m_quickRecordButton, GWL_STYLE) & WS_VISIBLE) != 0;
		const bool wantVisible = !m_fullscreen && m_viewerStreaming && available && (basketOpen || recording);
		ShowWindow(m_quickRecordButton, wantVisible ? SW_SHOWNA : SW_HIDE);
		EnableWindow(m_quickRecordButton, available);
		setTextIfChanged(m_quickRecordButton, recording ? L"停止录屏" : L"录屏");
		InvalidateRect(m_quickRecordButton, nullptr, FALSE);
		(void)wasVisible;
	}
	updateCommandControls();
	syncViewerToolbarLayout();
	refreshNoticeBanner();
	if (m_role == RDSRelayRole::ClientRelayRole)
	{
		if (m_lastRawStatus == L"Control request denied; another controller may be active.")
		{
			setStatus(m_lastRawStatus);
		}
		else if (m_lastRawStatus == L"正在开启远程声音（24 kHz 立体声）…")
		{
			if (m_controller->isRemoteAudioEnabled() && m_controller->isRemoteAudioConfirmed())
				setStatus(L"远程声音已开启（24 kHz 立体声，静音时自动停止发送）。");
			else if (!m_controller->isRemoteAudioEnabled())
				setStatus(L"远程声音已关闭。");
		}
	}
	if (m_fullscreen)
		updateFullscreenBasketWindow();
	syncRecordingCaptureExclusions();
}

void RDSRelayAppWindow::syncRecordingCaptureExclusions()
{
	const bool recording = m_controller != nullptr && m_controller->hasPendingRecording();
	if (m_fsToolbarWindow != nullptr && IsWindow(m_fsToolbarWindow))
		ApplyCaptureExclusion(m_fsToolbarWindow, recording);
	if (m_connectionDetails && m_connectionDetails->handle() != nullptr)
		ApplyCaptureExclusion(m_connectionDetails->handle(), recording);
	if (m_filesPopupWindow != nullptr && IsWindow(m_filesPopupWindow))
		ApplyCaptureExclusion(m_filesPopupWindow, recording);
}

void RDSRelayAppWindow::refreshNoticeBanner()
{
	if (m_noticeBanner == nullptr || m_controller == nullptr)
		return;
	const RDSViewerBanner banner = (m_viewerStreaming || isTerminalOnlyWindow())
		? m_controller->viewerBanner() : RDSViewerBanner{};
	const bool wantVisible = banner.tone != RDSBannerTone::NoneBannerTone && !banner.text.empty();
	bool toneChanged = false;
	if (wantVisible)
	{
		if (m_noticeBannerTone != banner.tone)
		{
			m_noticeBannerTone = banner.tone;
			toneChanged = true;
		}
		const std::wstring padded = L"  " + banner.text;
		if (WindowText(m_noticeBanner) != padded)
			SetWindowTextW(m_noticeBanner, padded.c_str());
		if (toneChanged)
			InvalidateRect(m_noticeBanner, nullptr, TRUE);
	}
	else
	{
		m_noticeBannerTone = RDSBannerTone::NoneBannerTone;
	}
	if (wantVisible != m_noticeBannerVisible)
	{
		m_noticeBannerVisible = wantVisible;
		ShowWindow(m_noticeBanner, wantVisible ? SW_SHOWNA : SW_HIDE);
		RECT area{};
		if (GetClientRect(m_window, &area))
			layoutControls(area.right, area.bottom);
	}
}

void RDSRelayAppWindow::updateCommandControls()
{
	if (m_controller == nullptr || !m_controller->supportsCommandSubmission())
		return;
	auto setTextIfChanged = [](HWND control, const wchar_t *text)
	{
		if (control == nullptr || text == nullptr)
			return;
		wchar_t current[128] = {};
		const int len = GetWindowTextW(control, current, static_cast<int>(std::size(current)));
		if (len < 0 || std::wcscmp(current, text) != 0)
			SetWindowTextW(control, text);
	};
	const RDSTerminalState state = m_controller->terminalState();
	const bool terminalReady = state == RDSTerminalState::ReadyTerminalState;
	if (m_quickTerminalButton != nullptr)
	{
		const wchar_t *toolbarLabel = L"开终端";
		if (state == RDSTerminalState::RequestingTerminalState)
			toolbarLabel = L"取消申请";
		else if (state == RDSTerminalState::ReadyTerminalState)
			toolbarLabel = L"关终端";
		else if (state == RDSTerminalState::ClosingTerminalState)
			toolbarLabel = L"关闭中…";
		setTextIfChanged(m_quickTerminalButton, toolbarLabel);
		EnableWindow(m_quickTerminalButton, state != RDSTerminalState::ClosingTerminalState);
	}
	if (state == RDSTerminalState::RequestingTerminalState)
	{
		setTextIfChanged(m_commandLabel, L"待本机批准");
		setTextIfChanged(m_commandButton, L"取消申请");
		if (m_commandButton != nullptr)
			EnableWindow(m_commandButton, TRUE);
		if (m_commandEdit != nullptr)
		{
			EnableWindow(m_commandEdit, FALSE);
			SendMessageW(m_commandEdit, EM_SETCUEBANNER, TRUE,
				reinterpret_cast<LPARAM>(L"等待被控端本机点击「允许」后即可输入指令…"));
		}
	}
	else if (state == RDSTerminalState::ReadyTerminalState)
	{
		setTextIfChanged(m_commandLabel, L"终端就绪");
		setTextIfChanged(m_commandButton, L"发送(回车)");
		if (m_commandButton != nullptr)
			EnableWindow(m_commandButton, TRUE);
		if (m_commandEdit != nullptr)
		{
			EnableWindow(m_commandEdit, TRUE);
			SendMessageW(m_commandEdit, EM_SETCUEBANNER, TRUE,
				reinterpret_cast<LPARAM>(L"完整 CMD / PowerShell 终端（支持 | && start \"\" 程序.exe · ↑↓历史 · Ctrl+L清屏）"));
			if (!m_wasTerminalReady)
			{
				if (isManagedViewer() && !m_fullscreen)
					toggleDrawer(true);
				if (WindowText(m_commandEdit) == L"ver")
					SetWindowTextW(m_commandEdit, L"");
				SetFocus(m_commandEdit);
			}
		}
	}
	else if (state == RDSTerminalState::ClosingTerminalState)
	{
		setTextIfChanged(m_commandLabel, L"正在关闭");
		setTextIfChanged(m_commandButton, L"关闭中…");
		if (m_commandButton != nullptr)
			EnableWindow(m_commandButton, FALSE);
		if (m_commandEdit != nullptr)
		{
			EnableWindow(m_commandEdit, FALSE);
			SendMessageW(m_commandEdit, EM_SETCUEBANNER, TRUE,
				reinterpret_cast<LPARAM>(L"正在关闭远程交互终端，请稍候…"));
		}
	}
	else
	{
		setTextIfChanged(m_commandLabel, L"单条指令");
		setTextIfChanged(m_commandButton, L"执行");
		if (m_commandButton != nullptr)
			EnableWindow(m_commandButton, TRUE);
		if (m_commandEdit != nullptr)
		{
			EnableWindow(m_commandEdit, TRUE);
			SendMessageW(m_commandEdit, EM_SETCUEBANNER, TRUE,
				reinterpret_cast<LPARAM>(L"输入单条命令按回车执行，或点「开终端」开启交互命令行"));
		}
	}
	if (m_quickBatchButton != nullptr && m_logViewSwitchButton != nullptr)
	{
		setTextIfChanged(m_logViewSwitchButton, m_showingTerminalView ? L"看日志" : L"看终端");
	}
	if (m_drawerButton != nullptr && isManagedViewer())
	{
		setTextIfChanged(m_drawerButton,
			m_drawerExpanded ? (m_showingTerminalView ? L"收起终端" : L"收起日志")
				: (terminalReady ? L"展开终端" : L"指令／日志"));
	}
	const bool terminalModeChanged = (m_wasTerminalReady != terminalReady);
	m_wasTerminalReady = terminalReady;
	if (terminalModeChanged)
	{
		if (terminalReady)
		{
			setLogViewMode(true);
		}
		else if (m_logEdit != nullptr)
		{
			InvalidateRect(m_logEdit, nullptr, TRUE);
		}
		updateWindowedBasketVisibility();
		if (m_drawerExpanded && !m_fullscreen && isManagedViewer())
		{
			RECT area{};
			if (GetClientRect(m_window, &area))
				layoutControls(area.right, area.bottom);
		}
	}
	if (terminalReady)
		refreshTerminalStatusContext();
}

void RDSRelayAppWindow::setControlButtonLabel(const wchar_t *label)
{
	if (m_controlButton == nullptr)
		return;
	struct RDSControlLabel
	{
		const wchar_t *text;
		UINT resource;
	};
	constexpr RDSControlLabel LABELS[] = {
		{L"Approve request", IDS_SESSION_CONTROL_APPROVE},
		{L"Request control", IDS_SESSION_CONTROL_REQUEST},
		{L"Request pending", IDS_SESSION_CONTROL_PENDING},
		{L"Revoke control", IDS_SESSION_CONTROL_REVOKE},
		{L"Release control", IDS_SESSION_CONTROL_RELEASE}
	};
	for (const auto &entry : LABELS)
	{
		if (std::wcscmp(label, entry.text) == 0)
		{
			SetWindowTextW(m_controlButton, SessionUiText(m_instance, entry.resource, label).c_str());
			syncViewerToolbarLayout();
			if (m_fullscreen)
				updateFullscreenBasketWindow();
			return;
		}
	}
	SetWindowTextW(m_controlButton, label);
	if (m_fullscreen)
		updateFullscreenBasketWindow();
}

bool RDSRelayAppWindow::isManagedSessionUi() const
{
	return m_ownerWindow != nullptr && m_role == RDSRelayRole::ClientRelayRole
		&& !m_deviceAccessToken.empty() && !m_fileOnly;
}

bool RDSRelayAppWindow::isTerminalOnlyWindow() const
{
	return isManagedSessionUi()
		&& (m_terminalOnly || (m_controller != nullptr && m_controller->isTerminalOnlyMode()));
}

bool RDSRelayAppWindow::isManagedViewer() const
{
	return isManagedSessionUi() && !isTerminalOnlyWindow();
}

void RDSRelayAppWindow::applyTerminalOnlyLayoutMode()
{
	if (!isTerminalOnlyWindow())
		return;
	for (HWND control : {m_sessionHost, m_fullscreenButton, m_controlButton, m_quickDisplayButton,
		m_qualityButton, m_wallpaperButton, m_audioButton, m_cursorButton, m_scaleModeButton, m_quickRecordButton,
		m_whiteboardButton, m_clearWhiteboardButton, m_drawerButton, m_windowedBasketButton})
	{
		if (control != nullptr)
			ShowWindow(control, SW_HIDE);
	}
	for (HWND control : {m_quickTerminalButton, m_quickDiagnosticsButton, m_copyAiPromptButton,
		m_quickFileButton, m_quickBatchButton, m_logViewSwitchButton, m_detailsButton, m_showLauncherButton, m_connectButton,
		m_logEdit, m_commandLabel, m_commandEdit, m_commandButton, m_statusLabel})
	{
		if (control != nullptr)
			ShowWindow(control, SW_SHOW);
	}
	if (m_window != nullptr && m_controller != nullptr && m_controller->isRdpDegradedFallback())
	{
		const std::wstring privilegeLabel = !m_privilegeStatusKnown ? L"权限未知"
			: m_isElevated ? L"管理员" : L"标准权限";
		const std::wstring title = L"远程终端与 AI 排障（RDP 不可用 · 已自动降级纯 TLS 应急通道） [" + privilegeLabel + L"]";
		SetWindowTextW(m_window, title.c_str());
	}
}

void RDSRelayAppWindow::updateAiCopyButtonLabel()
{
	if (m_copyAiPromptButton == nullptr)
		return;
	const bool flashed = m_aiPromptCopiedUntil != 0 && GetTickCount64() < m_aiPromptCopiedUntil;
	const wchar_t *desired = flashed ? L"已复制提示词 ✓" : L"复制AI提示词";
	wchar_t current[64] = {};
	GetWindowTextW(m_copyAiPromptButton, current, static_cast<int>(std::size(current)));
	if (std::wcscmp(current, desired) != 0)
	{
		SetWindowTextW(m_copyAiPromptButton, desired);
		InvalidateRect(m_copyAiPromptButton, nullptr, FALSE);
	}
}

void RDSRelayAppWindow::copyAiTroubleshootingPrompt()
{
	if (m_window == nullptr)
		return;
	const HMENU menu = CreatePopupMenu();
	if (menu == nullptr)
		return;
	AppendMenuW(menu, MF_STRING, 1,
		L"仅复制脱敏系统快照（不含设备码 / 局域网 IP / 进程 PID / 终端记录）");
	AppendMenuW(menu, MF_STRING, 2,
		L"复制完整排障上下文（含设备码、链路均值/峰值、快照、会话日志与终端记录）");
	RECT anchor{};
	if (m_copyAiPromptButton != nullptr && GetWindowRect(m_copyAiPromptButton, &anchor))
	{
	}
	else
	{
		GetCursorPos(reinterpret_cast<POINT *>(&anchor));
		anchor.bottom = anchor.top;
	}
	const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY,
		anchor.left, anchor.bottom, 0, m_window, nullptr);
	DestroyMenu(menu);
	if (selected == 0)
		return;

	const bool includeFullContext = (selected == 2);
	auto sanitizeSnapshot = [](const std::wstring &raw) -> std::wstring
	{
		const std::wstring normalized = NormalizeLogLineEndings(raw);
		std::wostringstream out;
		std::size_t pos = 0;
		bool first = true;
		while (pos <= normalized.size())
		{
			const std::size_t nl = normalized.find(L"\r\n", pos);
			std::wstring line = nl == std::wstring::npos
				? normalized.substr(pos)
				: normalized.substr(pos, nl - pos);
			if (line.rfind(L"system.network_ipv4=", 0) == 0)
			{
				line = L"system.network_ipv4=[已脱敏]";
			}
			else if (line.find(L"PID=") != std::wstring::npos)
			{
				std::size_t pidPos = 0;
				while ((pidPos = line.find(L"PID=", pidPos)) != std::wstring::npos)
				{
					std::size_t endPos = pidPos + 4U;
					while (endPos < line.size() && line[endPos] >= L'0' && line[endPos] <= L'9')
						++endPos;
					if (endPos < line.size() && line[endPos] == L',')
						++endPos;
					line.erase(pidPos, endPos - pidPos);
				}
			}
			if (!first)
				out << L"\r\n";
			out << line;
			first = false;
			if (nl == std::wstring::npos)
				break;
			pos = nl + 2U;
		}
		return out.str();
	};
	auto stripDuplicateSnapshot = [](std::wstring logText, const std::wstring &report) -> std::wstring
	{
		if (logText.empty() || report.empty())
			return logText;
		std::wstring normalizedReport = NormalizeLogLineEndings(report);
		while (normalizedReport.size() >= 2U
			&& normalizedReport.compare(normalizedReport.size() - 2U, 2U, L"\r\n") == 0)
		{
			normalizedReport.resize(normalizedReport.size() - 2U);
		}
		if (normalizedReport.empty())
			return logText;
		const wchar_t *placeholder = L"（诊断快照已去重，详见上方第 1 节）";
		std::size_t hit = 0;
		while ((hit = logText.find(normalizedReport, hit)) != std::wstring::npos)
		{
			logText.replace(hit, normalizedReport.size(), placeholder);
			hit += std::wcslen(placeholder);
		}
		return logText;
	};
	auto tailExcerpt = [](std::wstring text, std::size_t maxChars, const wchar_t *notice) -> std::wstring
	{
		if (text.size() <= maxChars)
			return text;
		std::size_t cut = text.size() - maxChars;
		const std::size_t nextNl = text.find(L'\n', cut);
		if (nextNl != std::wstring::npos && nextNl + 1U < text.size())
			cut = nextNl + 1U;
		return std::wstring(notice) + L"\r\n" + text.substr(cut);
	};

	std::wostringstream prompt;
	prompt << (includeFullContext
		? L"# 远程桌面 AI 辅助排障与开发上下文（完整导出）\r\n\r\n"
		: L"# 远程桌面 AI 辅助排障快照（最小脱敏版）\r\n\r\n");
	if (includeFullContext)
	{
		prompt << L"- **导出范围**: `设备码 + 链路均值/峰值 + 完整诊断快照 + 会话日志（已去重） + 远端终端记录`\r\n";
		prompt << L"- **目标设备识别码**: `" << FormatPeerCodeDisplay(m_filePeerCode) << L"`\r\n";
	}
	else
	{
		prompt << L"- **导出范围**: `仅链路指标 + 脱敏系统快照（已省略设备码、局域网 IP、进程 PID、会话日志与终端记录）`\r\n";
	}
	if (m_controller != nullptr && m_controller->isRdpDegradedFallback())
		prompt << L"- **当前连接模式**: `RDP 组件不可用，已自动降级为纯 TLS 终端／AI 排障应急通道`\r\n";
	else if (isTerminalOnlyWindow())
		prompt << L"- **当前连接模式**: `纯 TLS 终端／AI 排障通道（无需 RDP 与 UDP）`\r\n";
	else
		prompt << L"- **当前连接模式**: `远程桌面控制（IRDPSRAPI* + KCP 中转）`\r\n";
	prompt << L"- **主控端权限**: `"
		<< (!m_privilegeStatusKnown ? L"未知" : (m_isElevated ? L"管理员" : L"标准权限")) << L"`\r\n";
	if (m_controller != nullptr)
	{
		RDSConnectionCounters counters = m_controller->kcpCounters();
		if (counters.transport != RDSConnectionTransport::KcpConnectionTransport)
			counters = m_connection.tcpCounters();
		const wchar_t *transportName = counters.transport == RDSConnectionTransport::KcpConnectionTransport
			? L"UDP/KCP 中转"
			: (counters.transport == RDSConnectionTransport::TlsConnectionTransport ? L"TLS/TCP 中转" : L"未连接");
		prompt << L"- **链路实时指标**: `传输=" << transportName;
		if (counters.rttMilliseconds >= 0)
			prompt << L" | RTT=" << counters.rttMilliseconds << L"ms";
		if (counters.channelRttMilliseconds >= 0)
			prompt << L" | 上次通道回显=" << counters.channelRttMilliseconds << L"ms";
		if (counters.channelProbeWaitMilliseconds >= 350)
			prompt << L" | 当前等待回显=" << counters.channelProbeWaitMilliseconds << L"ms";
		if (counters.channelProbeTimedOut)
			prompt << L" | 上次探针超时";
		if (counters.peakChannelRttMilliseconds >= 0)
			prompt << L" | 通道峰值=" << counters.peakChannelRttMilliseconds << L"ms";
		if (counters.lossDenominator > 0)
		{
			const double pct = 100.0 * static_cast<double>(counters.lossNumerator)
				/ static_cast<double>(counters.lossDenominator);
			prompt << L" | 重传率=" << std::fixed << std::setprecision(1) << pct << L"%";
		}
		if (counters.hasByteCounters)
		{
			prompt << L" | 累计上行=" << FormatBytesCompact(counters.uploadBytes)
				<< L" | 累计下行=" << FormatBytesCompact(counters.downloadBytes);
		}
		if (!counters.hostDisplaySummary.empty())
			prompt << L" | 画面模式=" << counters.hostDisplaySummary;
		prompt << L"`\r\n";
	}

	if (includeFullContext)
		prompt << L"\r\n## 1. 被控端结构化系统诊断快照（B0 采集）\r\n```text\r\n";
	else
		prompt << L"\r\n## 1. 被控端脱敏系统诊断快照（已隐藏 IP / PID）\r\n```text\r\n";
	if (!m_lastDiagnosticReport.empty())
	{
		prompt << (includeFullContext
			? NormalizeLogLineEndings(m_lastDiagnosticReport)
			: sanitizeSnapshot(m_lastDiagnosticReport)) << L"\r\n";
	}
	else
	{
		prompt << L"（尚未采集：请先点击顶部「AI诊断」按钮，待被控端本机批准后即可自动填入硬件／系统／服务／RDP 组件摘要）\r\n";
	}
	prompt << L"```\r\n";

	if (includeFullContext)
	{
		prompt << L"\r\n## 2. 最近会话事件日志（尾部摘录，已去重诊断快照）\r\n```text\r\n";
		std::wstring sessionLog = NormalizeLogLineEndings(m_sessionLogBuffer);
		sessionLog = stripDuplicateSnapshot(std::move(sessionLog), m_lastDiagnosticReport);
		constexpr std::size_t MAX_SESSION_LOG_EXCERPT = 2800U;
		sessionLog = tailExcerpt(std::move(sessionLog), MAX_SESSION_LOG_EXCERPT, L"…（已截断较早会话日志）…");
		prompt << (sessionLog.empty() ? L"（暂无会话日志）" : sessionLog) << L"\r\n```\r\n";

		prompt << L"\r\n## 3. 远端交互终端记录（尾部摘录，含输入命令与远端输出）\r\n```text\r\n";
		std::wstring termLog = NormalizeLogLineEndings(m_terminalBuffer);
		constexpr std::size_t MAX_TERM_EXCERPT = 2400U;
		termLog = tailExcerpt(std::move(termLog), MAX_TERM_EXCERPT, L"…（已截断较早终端输出）…");
		prompt << (termLog.empty() ? L"（暂无交互终端记录）" : termLog) << L"\r\n```\r\n";

		prompt << L"\r\n## 4. 请 AI 协助分析的问题或远程测试指令\r\n"
			<< L"（在此补充你的现象、报错，或让 AI 给出可在「开终端」／「发.bat」中直接执行的验证命令）\r\n";
	}
	else
	{
		prompt << L"\r\n## 2. 请 AI 协助分析的问题\r\n"
			<< L"（在此补充你的现象或报错；如需日志与终端记录，请在「复制AI提示词」菜单中选择完整导出）\r\n";
	}

	if (CopyUnicodeTextToClipboard(m_window, prompt.str()))
	{
		m_aiPromptCopiedUntil = GetTickCount64() + 2500ULL;
		updateAiCopyButtonLabel();
		if (!includeFullContext)
		{
			setStatus(m_lastDiagnosticReport.empty()
				? L"已复制最小脱敏链路摘要（不含设备码/IP/PID/日志/终端；可先点「AI诊断」采集系统快照）。"
				: L"已复制脱敏系统快照（不含设备码、局域网 IP、进程 PID、会话日志与终端记录）。");
		}
		else
		{
			setStatus(m_lastDiagnosticReport.empty()
				? L"已复制完整排障上下文（含设备码、链路峰值、会话日志与终端记录；建议先点「AI诊断」补齐快照）。"
				: L"已复制完整 AI 排障上下文（已自动去除日志中重复的诊断快照，含链路峰值与终端记录）。");
		}
	}
	else
	{
		setStatus(L"复制 AI 提示词到剪贴板失败，请重试。");
	}
}

void RDSRelayAppWindow::showBatchScriptMenu()
{
	if (m_controller == nullptr || m_window == nullptr)
		return;
	const HMENU menu = CreatePopupMenu();
	if (menu == nullptr)
	{
		sendLocalBatchFile();
		return;
	}
	const bool canRdpBatch = !isTerminalOnlyWindow()
		&& m_controller->supportsApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction);
	const bool hasCommandText = !WindowText(m_commandEdit).empty();
	if (canRdpBatch)
	{
		AppendMenuW(menu, MF_STRING | (hasCommandText ? MF_ENABLED : MF_GRAYED), 1,
			L"通过 RDP 虚拟通道执行命令栏内容（A4 侧信道）");
	}
	AppendMenuW(menu, MF_STRING, 2, L"选择本地 .bat / .cmd 批处理脚本并远程执行...");
	AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(menu, MF_STRING, 10, L"模板：查看远端桌面文件  dir \"%USERPROFILE%\\Desktop\"");
	AppendMenuW(menu, MF_STRING, 11, L"模板：启动远端程序  start \"\" \"%USERPROFILE%\\Desktop\\程序.exe\"");
	AppendMenuW(menu, MF_STRING, 12, L"模板：PowerShell 内存 Top10 进程（兼容 Win7）");
	AppendMenuW(menu, MF_STRING, 13, L"模板：监听端口与 PID  netstat -ano | findstr LISTENING");
	AppendMenuW(menu, MF_STRING, 14, L"模板：完整网络配置  ipconfig /all");
	AppendMenuW(menu, MF_STRING, 15, L"模板：系统摘要  systeminfo | findstr /B /C:\"OS\" /C:\"系统\"");
	AppendMenuW(menu, MF_STRING, 16, L"模板：当前远端用户与权限  whoami /all");
	RECT anchor{};
	if (m_quickBatchButton != nullptr && GetWindowRect(m_quickBatchButton, &anchor))
	{
	}
	else
	{
		GetCursorPos(reinterpret_cast<POINT *>(&anchor));
		anchor.bottom = anchor.top;
	}
	const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY,
		anchor.left, anchor.bottom, 0, m_window, nullptr);
	DestroyMenu(menu);
	auto fillPreset = [this](const wchar_t *commandText, bool autoRun)
	{
		if (m_commandEdit == nullptr)
			return;
		if (isManagedViewer() && !m_fullscreen)
			toggleDrawer(true);
		SetWindowTextW(m_commandEdit, commandText);
		const int len = GetWindowTextLengthW(m_commandEdit);
		SendMessageW(m_commandEdit, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
		SetFocus(m_commandEdit);
		if (autoRun && m_controller != nullptr && m_controller->isTerminalReady())
			submitCommand();
	};
	if (selected == 1)
	{
		if (isManagedViewer())
			toggleDrawer(true);
		performApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction, WindowText(m_commandEdit));
	}
	else if (selected == 2)
	{
		sendLocalBatchFile();
	}
	else if (selected == 10)
		fillPreset(L"dir \"%USERPROFILE%\\Desktop\"", true);
	else if (selected == 11)
		fillPreset(L"start \"\" \"%USERPROFILE%\\Desktop\\\"", false);
	else if (selected == 12)
		fillPreset(L"powershell -NoProfile -InputFormat None -Command \"Get-Process | Sort-Object WS -Descending | Select-Object -First 10 Name,Id,@{N='MB';E={[math]::Round($_.WS/1MB,1)}}\"", true);
	else if (selected == 13)
		fillPreset(L"netstat -ano | findstr LISTENING", true);
	else if (selected == 14)
		fillPreset(L"ipconfig /all", true);
	else if (selected == 15)
		fillPreset(L"systeminfo | findstr /B /C:\"OS\" /C:\"系统\"", true);
	else if (selected == 16)
		fillPreset(L"whoami /all", true);
}

void RDSRelayAppWindow::navigateCommandHistory(int delta)
{
	if (m_commandEdit == nullptr || m_commandHistory.empty())
		return;
	if (delta < 0)
	{
		if (m_commandHistoryIndex >= m_commandHistory.size())
		{
			m_commandHistoryDraft = WindowText(m_commandEdit);
			m_commandHistoryIndex = m_commandHistory.size() - 1U;
		}
		else if (m_commandHistoryIndex > 0U)
		{
			--m_commandHistoryIndex;
		}
		SetWindowTextW(m_commandEdit, m_commandHistory[m_commandHistoryIndex].c_str());
	}
	else if (delta > 0)
	{
		if (m_commandHistoryIndex >= m_commandHistory.size())
			return;
		++m_commandHistoryIndex;
		const std::wstring &text = (m_commandHistoryIndex < m_commandHistory.size())
			? m_commandHistory[m_commandHistoryIndex]
			: m_commandHistoryDraft;
		SetWindowTextW(m_commandEdit, text.c_str());
	}
	const int len = GetWindowTextLengthW(m_commandEdit);
	SendMessageW(m_commandEdit, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
}

void RDSRelayAppWindow::sendLocalBatchFile()
{
	if (m_controller == nullptr || m_window == nullptr)
		return;
	++m_dispatchDepth;
	std::vector<wchar_t> path(32768, L'\0');
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = m_window;
	dialog.lpstrTitle = L"选择要远程执行的批处理脚本（.bat / .cmd）";
	dialog.lpstrFile = path.data();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.lpstrFilter = L"批处理脚本 (*.bat;*.cmd)\0*.bat;*.cmd\0所有文件 (*.*)\0*.*\0\0";
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	const BOOL picked = GetOpenFileNameW(&dialog);
	--m_dispatchDepth;
	if (!picked)
		return;

	std::wstring scriptCommand;
	std::wstring readError;
	if (!ReadBatchScriptAsSingleLine(path.data(), &scriptCommand, &readError))
	{
		appendLog(readError);
		setStatus(readError);
		return;
	}
	if (isManagedViewer() && !m_fullscreen)
		toggleDrawer(true);
	appendLog(L"[批处理脚本] " + std::wstring(path.data()) + L"\r\n> " + scriptCommand);
	const bool canRdpBatch = !isTerminalOnlyWindow()
		&& !m_controller->isTerminalReady()
		&& scriptCommand.size() <= 440U
		&& m_controller->supportsApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction);
	if (canRdpBatch)
	{
		performApplicationAction(RDSApplicationAction::SubmitRdpBatchApplicationAction, scriptCommand);
		return;
	}
	std::wstring status;
	const HRESULT result = m_controller->submitCommand(scriptCommand, &status);
	updateViewerOptionControls();
	if (FAILED(result))
	{
		const std::wstring failure = !status.empty() ? status : HresultMessage(L"批处理提交", result);
		appendLog(failure);
		setStatus(failure);
		return;
	}
	if (!status.empty())
	{
		appendLog(status);
		setStatus(status);
	}
}

void RDSRelayAppWindow::toggleFullscreen()
{
	if (m_viewerStreaming)
		setFullscreen(!m_fullscreen);
}

void RDSRelayAppWindow::setFullscreen(bool fullscreen)
{
	if (fullscreen == m_fullscreen || m_window == nullptr)
		return;

	if (fullscreen)
	{
		m_windowedPlacement.length = sizeof(m_windowedPlacement);
		if (!GetWindowPlacement(m_window, &m_windowedPlacement))
			return;
		m_windowedStyle = GetWindowLongPtrW(m_window, GWL_STYLE);
		m_sessionHostStyle = GetWindowLongPtrW(m_sessionHost, GWL_EXSTYLE);
		m_windowedMenu = GetMenu(m_window);
		if (!SetMenu(m_window, nullptr))
			return;
		m_fullscreen = true;
		for (HWND control : {m_connectButton, m_statusLabel, m_controlButton, m_commandLabel,
			m_commandEdit, m_commandButton, m_logEdit, m_fullscreenButton, m_quickFileButton,
			m_quickDisplayButton, m_quickTerminalButton, m_quickDiagnosticsButton,
			m_copyAiPromptButton, m_quickBatchButton, m_logViewSwitchButton, m_quickRecordButton, m_qualityButton,
			m_wallpaperButton, m_audioButton, m_cursorButton, m_scaleModeButton, m_drawerButton, m_windowedBasketButton,
			m_showLauncherButton, m_whiteboardButton, m_clearWhiteboardButton, m_detailsButton})
		{
			if (control != nullptr)
				ShowWindow(control, SW_HIDE);
		}
		SetWindowLongPtrW(m_window, GWL_STYLE,
			(m_windowedStyle & ~(static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW) | WS_MAXIMIZE)) | WS_POPUP);
		SetWindowLongPtrW(m_sessionHost, GWL_EXSTYLE, m_sessionHostStyle & ~WS_EX_CLIENTEDGE);
		resizeFullscreenToMonitor();
		MarkFullscreenWindow(m_window, true);
		// Collapse into the sleek top-center floating basket pill on enter unless user pinned it open.
		m_fsBasketExpanded = m_fsBasketPinned;
		ensureFullscreenBasketWindow();
		if (m_filesPopupWindow != nullptr && IsWindow(m_filesPopupWindow) && IsWindowVisible(m_filesPopupWindow))
		{
			SetWindowPos(m_filesPopupWindow, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
	}
	else
	{
		m_fullscreen = false;
		destroyFullscreenBasketWindow();
		if (m_filesPopupWindow != nullptr && IsWindow(m_filesPopupWindow))
		{
			SetWindowPos(m_filesPopupWindow, HWND_NOTOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		MarkFullscreenWindow(m_window, false);
		SetWindowLongPtrW(m_window, GWL_STYLE, m_windowedStyle);
		SetWindowLongPtrW(m_sessionHost, GWL_EXSTYLE, m_sessionHostStyle);
		SetMenu(m_window, m_windowedMenu);
		m_windowedMenu = nullptr;
		for (HWND control : {m_connectButton, m_statusLabel, m_quickFileButton,
			m_quickTerminalButton, m_quickDiagnosticsButton, m_windowedBasketButton, m_showLauncherButton})
		{
			if (control != nullptr)
				ShowWindow(control, SW_SHOW);
		}
		if (m_fullscreenButton != nullptr)
		{
			SetWindowTextW(m_fullscreenButton, SessionUiText(m_instance, IDS_SESSION_ENTER_FULLSCREEN, L"全屏").c_str());
			ShowWindow(m_fullscreenButton, m_viewerStreaming ? SW_SHOW : SW_HIDE);
		}
		if (isManagedViewer())
		{
			updateWindowedBasketVisibility();
			updateDrawerVisibility();
			updateWhiteboardControls();
		}
		else
		{
			if (m_controller != nullptr && m_controller->supportsControlToggle())
				ShowWindow(m_controlButton, SW_SHOW);
			if (m_detailsButton != nullptr)
				ShowWindow(m_detailsButton, SW_SHOW);
			ShowWindow(m_logEdit, SW_SHOW);
			if (m_controller != nullptr && m_controller->supportsCommandSubmission())
			{
				ShowWindow(m_commandLabel, SW_SHOW);
				ShowWindow(m_commandEdit, SW_SHOW);
				ShowWindow(m_commandButton, SW_SHOW);
			}
		}
		SetWindowPlacement(m_window, &m_windowedPlacement);
		SetWindowPos(m_window, nullptr, 0, 0, 0, 0,
			SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
		if (m_connectionDetails != nullptr && m_connectionDetails->handle() != nullptr
			&& IsWindow(m_connectionDetails->handle()))
		{
			SetWindowPos(m_connectionDetails->handle(), HWND_NOTOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
	}
	SetWindowPos(m_sessionHost, nullptr, 0, 0, 0, 0,
		SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
	RECT clientArea = {};
	if (GetClientRect(m_window, &clientArea))
		layoutControls(clientArea.right, clientArea.bottom);
}

void RDSRelayAppWindow::ensureFullscreenBasketWindow()
{
	if (!m_fullscreen || m_window == nullptr)
		return;
	if (m_fsToolbarWindow != nullptr && IsWindow(m_fsToolbarWindow))
		return;
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = &RDSRelayAppWindow::fullscreenBasketProcedure;
	wc.hInstance = m_instance;
	wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
	wc.hbrBackground = nullptr;
	wc.lpszClassName = FULLSCREEN_BASKET_CLASS_NAME;
	RegisterClassExW(&wc);

	m_fsToolbarWindow = CreateWindowExW(
		WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
		FULLSCREEN_BASKET_CLASS_NAME,
		L"",
		WS_POPUP,
		0, 0, 1, 1,
		m_window,
		nullptr,
		m_instance,
		this);
	syncRecordingCaptureExclusions();
}

void RDSRelayAppWindow::destroyFullscreenBasketWindow()
{
	m_fsBasketHoveredIndex = -1;
	m_fsBasketPressedIndex = -1;
	m_fsBasketTrackingLeave = false;
	m_fsBasketLastRect = {};
	m_fsBasketLastExpanded = false;
	m_fsBasketLastVisible = false;
	m_fsBasketLastSignature.clear();
	m_fsBasketItems.clear();
	if (m_fsToolbarWindow != nullptr)
	{
		if (IsWindow(m_fsToolbarWindow))
		{
			KillTimer(m_fsToolbarWindow, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID);
			DestroyWindow(m_fsToolbarWindow);
		}
		m_fsToolbarWindow = nullptr;
	}
}

void RDSRelayAppWindow::updateFullscreenBasketWindow()
{
	if (!m_fullscreen || m_window == nullptr)
	{
		destroyFullscreenBasketWindow();
		return;
	}
	ensureFullscreenBasketWindow();
	if (m_fsToolbarWindow == nullptr || !IsWindow(m_fsToolbarWindow))
		return;

	MONITORINFO monitor{};
	monitor.cbSize = sizeof(monitor);
	if (!GetMonitorInfoW(MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST), &monitor))
		return;
	const RECT &mon = monitor.rcMonitor;
	const int monW = mon.right - mon.left;

	const bool recording = m_controller != nullptr && m_controller->hasPendingRecording();
	const bool controlToggleAvailable = m_controller != nullptr && m_controller->supportsControlToggle();
	const bool controlGranted = m_controller != nullptr && m_controller->isControlGranted();
	const bool controlPending = m_controller != nullptr && m_controller->isControlPending();
	const bool viewOnly = controlToggleAvailable && !controlGranted;
	m_fsBasketItems.clear();
	if (!m_fsBasketExpanded)
	{
		RDSFullscreenBasketItem pill{};
		pill.commandId = FULLSCREEN_BASKET_TOGGLE_CMD;
		if (recording)
			pill.label = viewOnly ? L"录屏中 · 仅观看 ▾" : L"录屏中 · 全屏工具栏 ▾";
		else if (viewOnly)
			pill.label = controlPending ? L"等待同意 · 全屏工具栏 ▾" : L"仅观看 · 请求控制 ▾";
		else
			pill.label = L"全屏工具栏 ▾";
		pill.active = viewOnly;
		pill.danger = recording;
		m_fsBasketItems.push_back(std::move(pill));
	}
	else
	{
		const bool whiteboardAvailable = m_controller != nullptr
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleWhiteboardApplicationAction);
		const bool whiteboardActive = whiteboardAvailable
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ClearWhiteboardApplicationAction);
		const bool displayAvailable = m_controller != nullptr
			&& m_controller->supportsApplicationAction(RDSApplicationAction::CycleSharedDisplayApplicationAction);
		const bool recordAvailable = m_controller != nullptr
			&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleRecordingApplicationAction);
		const long bpp = m_controller != nullptr ? m_controller->viewerColorDepth() : 32;
		const wchar_t *qualityLabel = bpp <= 16 ? L"画质:流畅" : (bpp <= 24 ? L"画质:均衡" : L"画质:清晰");
		const bool wallpaperHidden = m_controller != nullptr && m_controller->isRemoteWallpaperHidden();
		const RDSViewerCursorMode cursorMode = m_controller != nullptr
			? m_controller->cursorMode() : RDSViewerCursorMode::StandardCursorMode;
		const wchar_t *cursorLabel = cursorMode == RDSViewerCursorMode::DotCursorMode
			? L"光标:圆点"
			: (cursorMode == RDSViewerCursorMode::StandardCursorMode ? L"光标:标准" : L"光标:远端");
		const RDSViewerScaleMode scaleMode = m_controller != nullptr
			? m_controller->scaleMode() : RDSViewerScaleMode::SmartFillScaleMode;
		const wchar_t *scaleLabel = scaleMode == RDSViewerScaleMode::SmartFillScaleMode
			? L"自适应"
			: (scaleMode == RDSViewerScaleMode::NativePixelScaleMode ? L"1:1极速" : L"铺满");

		m_fsBasketItems.push_back({FULLSCREEN_BASKET_PIN_CMD, m_fsBasketPinned ? L"已固定" : L"固定", {}, m_fsBasketPinned, false, false});
		if (controlToggleAvailable)
		{
			const wchar_t *controlLabel = controlGranted
				? L"释放控制"
				: (controlPending ? L"等待同意…" : L"请求控制");
			m_fsBasketItems.push_back({CONTROL_PERMISSION_ID, controlLabel, {},
				viewOnly, false, viewOnly && !controlPending});
		}
		m_fsBasketItems.push_back({QUALITY_CONTROL_ID, qualityLabel, {}, false, false, false});
		m_fsBasketItems.push_back({SCALE_MODE_CONTROL_ID, scaleLabel, {},
			scaleMode == RDSViewerScaleMode::StretchFillScaleMode
				|| scaleMode == RDSViewerScaleMode::NativePixelScaleMode, false, false});
		m_fsBasketItems.push_back({WALLPAPER_CONTROL_ID, wallpaperHidden ? L"恢复壁纸" : L"去壁纸", {}, wallpaperHidden, false, false});
		const bool audioEnabled = m_controller != nullptr && m_controller->isRemoteAudioEnabled();
		m_fsBasketItems.push_back({REMOTE_AUDIO_CONTROL_ID, audioEnabled ? L"声音:开" : L"声音:关", {}, audioEnabled, false, false});
		m_fsBasketItems.push_back({CURSOR_CONTROL_ID, cursorLabel, {}, false, false, false});
		if (displayAvailable)
			m_fsBasketItems.push_back({QUICK_DISPLAY_CONTROL_ID, L"切屏", {}, false, false, false});
		m_fsBasketItems.push_back({QUICK_FILE_CONTROL_ID, L"传文件", {}, false, false, false});
		const RDSTerminalState termState = m_controller != nullptr
			? m_controller->terminalState() : RDSTerminalState::IdleTerminalState;
		const wchar_t *termLabel = termState == RDSTerminalState::ReadyTerminalState
			? L"关终端"
			: (termState == RDSTerminalState::RequestingTerminalState
				? L"取消申请"
				: (termState == RDSTerminalState::ClosingTerminalState ? L"关闭中…" : L"开终端"));
		m_fsBasketItems.push_back({QUICK_TERMINAL_CONTROL_ID, termLabel, {},
			termState == RDSTerminalState::ReadyTerminalState
				|| termState == RDSTerminalState::RequestingTerminalState, false, false});
		m_fsBasketItems.push_back({QUICK_DIAGNOSTICS_CONTROL_ID, L"AI诊断", {}, false, false, false});
		if (recordAvailable)
			m_fsBasketItems.push_back({QUICK_RECORD_CONTROL_ID, recording ? L"停止录屏" : L"录屏", {}, false, recording, false});
		if (whiteboardAvailable)
			m_fsBasketItems.push_back({WHITEBOARD_CONTROL_ID, whiteboardActive ? L"结束白板" : L"白板", {}, whiteboardActive, false, false});
		if (whiteboardActive)
			m_fsBasketItems.push_back({CLEAR_WHITEBOARD_CONTROL_ID, L"清空", {}, false, false, false});
		m_fsBasketItems.push_back({CONNECTION_DETAILS_CONTROL_ID, L"详情", {}, false, false, false});
		m_fsBasketItems.push_back({FULLSCREEN_CONTROL_ID, L"退出全屏", {}, false, false, true});
		m_fsBasketItems.push_back({CONNECT_CONTROL_ID, L"断开", {}, false, true, false});
		m_fsBasketItems.push_back({FULLSCREEN_BASKET_TOGGLE_CMD, L"收起 ▲", {}, false, false, false});
	}

	const HDC measureDc = GetDC(m_fsToolbarWindow);
	const HGDIOBJ oldFont = (measureDc != nullptr && m_uiFont != nullptr)
		? SelectObject(measureDc, m_uiFont) : nullptr;
	const int outerPadX = m_fsBasketExpanded ? scaled(10) : scaled(14);
	const int itemGap = scaled(4);
	const int itemPadX = m_fsBasketExpanded ? scaled(14) : scaled(22);
	const int winH = m_fsBasketExpanded ? scaled(38) : scaled(26);
	const int itemPadY = m_fsBasketExpanded ? scaled(5) : 0;

	std::vector<int> widths(m_fsBasketItems.size(), scaled(64));
	int totalItemsWidth = 0;
	for (std::size_t i = 0; i < m_fsBasketItems.size(); ++i)
	{
		SIZE textSize{};
		if (measureDc != nullptr
			&& GetTextExtentPoint32W(measureDc, m_fsBasketItems[i].label.c_str(),
				static_cast<int>(m_fsBasketItems[i].label.size()), &textSize))
		{
			widths[i] = textSize.cx + itemPadX + (m_fsBasketExpanded && i == 0 ? scaled(10) : 0)
				+ (!m_fsBasketExpanded ? scaled(10) : 0);
		}
		totalItemsWidth += widths[i];
	}
	if (oldFont != nullptr)
		SelectObject(measureDc, oldFont);
	if (measureDc != nullptr)
		ReleaseDC(m_fsToolbarWindow, measureDc);

	const int gapsWidth = m_fsBasketItems.size() > 1 ? static_cast<int>(m_fsBasketItems.size() - 1) * itemGap : 0;
	int winW = outerPadX * 2 + totalItemsWidth + gapsWidth;
	const int maxWinW = (std::max)(scaled(240), monW - scaled(24));
	if (winW > maxWinW && totalItemsWidth > 0)
	{
		const int available = (std::max)(1, maxWinW - outerPadX * 2 - gapsWidth);
		for (int &w : widths)
			w = (std::max)(scaled(32), MulDiv(w, available, totalItemsWidth));
		winW = outerPadX * 2 + gapsWidth;
		for (int w : widths)
			winW += w;
	}

	int x = outerPadX;
	for (std::size_t i = 0; i < m_fsBasketItems.size(); ++i)
	{
		m_fsBasketItems[i].rect = RECT{x, itemPadY, x + widths[i], winH - itemPadY};
		x += widths[i] + itemGap;
	}

	const int winX = mon.left + (monW - winW) / 2;
	const int winY = m_fsBasketExpanded ? (mon.top + scaled(6)) : mon.top;
	const RECT desiredRect{winX, winY, winX + winW, winY + winH};

	const HWND fg = GetForegroundWindow();
	const bool appForeground = fg == nullptr || fg == m_window || fg == m_fsToolbarWindow
		|| (m_filesPopupWindow != nullptr && fg == m_filesPopupWindow)
		|| (m_connectionDetails && fg == m_connectionDetails->handle());
	const bool shouldShow = !IsIconic(m_window) && IsWindowVisible(m_window) && appForeground;

	std::wstring signature;
	signature.reserve(160);
	for (const auto &item : m_fsBasketItems)
	{
		signature += std::to_wstring(item.commandId);
		signature.push_back(item.active ? L'A' : L'a');
		signature.push_back(item.danger ? L'D' : L'd');
		signature.push_back(item.primary ? L'P' : L'p');
		signature += item.label;
		signature.push_back(L'|');
	}
	const bool sizeChanged = (m_fsBasketLastRect.right - m_fsBasketLastRect.left) != winW
		|| (m_fsBasketLastRect.bottom - m_fsBasketLastRect.top) != winH
		|| m_fsBasketLastExpanded != m_fsBasketExpanded;
	const bool rectChanged = !EqualRect(&m_fsBasketLastRect, &desiredRect);
	const bool visibilityChanged = m_fsBasketLastVisible != shouldShow
		|| (IsWindowVisible(m_fsToolbarWindow) != FALSE) != shouldShow;
	const bool contentChanged = m_fsBasketLastSignature != signature;

	if (sizeChanged)
	{
		const int radius = scaled(m_fsBasketExpanded ? 10 : 9);
		const HRGN region = m_fsBasketExpanded
			? CreateRoundRectRgn(0, 0, winW + 1, winH + 1, radius * 2, radius * 2)
			: CreateRoundRectRgn(0, -radius, winW + 1, winH + 1, radius * 2, radius * 2);
		SetWindowRgn(m_fsToolbarWindow, region, TRUE);
		if (GetCapture() != m_fsToolbarWindow)
			m_fsBasketPressedIndex = -1;
	}
	if (rectChanged || visibilityChanged)
	{
		SetWindowPos(m_fsToolbarWindow, shouldShow ? HWND_TOPMOST : HWND_NOTOPMOST, winX, winY, winW, winH,
			SWP_NOACTIVATE | (shouldShow ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
	}
	if (shouldShow && (sizeChanged || rectChanged || visibilityChanged || contentChanged))
		InvalidateRect(m_fsToolbarWindow, nullptr, FALSE);
	m_fsBasketLastRect = desiredRect;
	m_fsBasketLastExpanded = m_fsBasketExpanded;
	m_fsBasketLastVisible = shouldShow;
	m_fsBasketLastSignature = std::move(signature);
}

void RDSRelayAppWindow::paintFullscreenBasket(HDC dc) const
{
	if (m_fsToolbarWindow == nullptr)
		return;
	RECT client{};
	GetClientRect(m_fsToolbarWindow, &client);
	const int w = client.right - client.left;
	const int h = client.bottom - client.top;
	if (w <= 0 || h <= 0)
		return;

	const HDC memDc = CreateCompatibleDC(dc);
	const HBITMAP memBmp = memDc != nullptr ? CreateCompatibleBitmap(dc, w, h) : nullptr;
	const HGDIOBJ oldBmp = (memDc != nullptr && memBmp != nullptr) ? SelectObject(memDc, memBmp) : nullptr;
	const HDC drawDc = oldBmp != nullptr ? memDc : dc;

	const int saved = SaveDC(drawDc);
	SelectObject(drawDc, GetStockObject(DC_BRUSH));
	SelectObject(drawDc, GetStockObject(DC_PEN));

	const COLORREF bg = RGB(24, 34, 48);
	const COLORREF border = m_fsBasketExpanded ? RGB(56, 74, 98) : RGB(59, 130, 246);
	SetDCBrushColor(drawDc, bg);
	SetDCPenColor(drawDc, border);
	const int radius = scaled(m_fsBasketExpanded ? 10 : 9);
	if (m_fsBasketExpanded)
		RoundRect(drawDc, 0, 0, w, h, radius * 2, radius * 2);
	else
		RoundRect(drawDc, 0, -radius, w, h, radius * 2, radius * 2);

	if (m_uiFont != nullptr)
		SelectObject(drawDc, m_uiFont);
	SetBkMode(drawDc, TRANSPARENT);

	const int itemRadius = scaled(6);
	for (std::size_t i = 0; i < m_fsBasketItems.size(); ++i)
	{
		const auto &item = m_fsBasketItems[i];
		const bool hovered = static_cast<int>(i) == m_fsBasketHoveredIndex;
		const bool pressed = static_cast<int>(i) == m_fsBasketPressedIndex;
		COLORREF fill = bg;
		COLORREF ink = RGB(226, 232, 240);
		if (!m_fsBasketExpanded)
		{
			fill = pressed ? RGB(37, 52, 74) : (hovered ? RGB(33, 47, 68) : bg);
			ink = RGB(241, 245, 249);
			if (hovered || pressed)
			{
				SetDCBrushColor(drawDc, fill);
				SetDCPenColor(drawDc, fill);
				Rectangle(drawDc, 1, 0, w - 1, h - 1);
			}
			// Live emerald, view-only amber, or recording red indicator dot on left of handle pill
			const int dotSize = scaled(7);
			const int dotX = scaled(12);
			const int dotY = (h - dotSize) / 2;
			const COLORREF dotColor = item.danger ? RGB(239, 68, 68)
				: (item.active ? RGB(245, 158, 11) : RGB(34, 197, 94));
			SetDCBrushColor(drawDc, dotColor);
			SetDCPenColor(drawDc, dotColor);
			Ellipse(drawDc, dotX, dotY, dotX + dotSize, dotY + dotSize);

			RECT textRc = item.rect;
			textRc.left += scaled(10);
			SetTextColor(drawDc, ink);
			DrawTextW(drawDc, item.label.c_str(), -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
			continue;
		}

		if (item.danger)
		{
			fill = pressed ? RGB(153, 27, 27) : (hovered ? RGB(239, 68, 68) : RGB(220, 38, 38));
			ink = RGB(255, 255, 255);
		}
		else if (item.active || item.primary)
		{
			fill = pressed ? RGB(29, 78, 216) : (hovered ? RGB(59, 130, 246) : RGB(37, 99, 235));
			ink = RGB(255, 255, 255);
		}
		else if (pressed)
		{
			fill = RGB(58, 76, 102);
			ink = RGB(255, 255, 255);
		}
		else if (hovered)
		{
			fill = RGB(45, 62, 86);
			ink = RGB(255, 255, 255);
		}
		if (fill != bg)
		{
			SetDCBrushColor(drawDc, fill);
			SetDCPenColor(drawDc, fill);
			RoundRect(drawDc, item.rect.left, item.rect.top, item.rect.right, item.rect.bottom,
				itemRadius * 2, itemRadius * 2);
		}
		RECT textRc = item.rect;
		if (item.commandId == FULLSCREEN_BASKET_PIN_CMD)
		{
			const int pinSize = scaled(6);
			const int pinX = item.rect.left + scaled(7);
			const int pinY = (item.rect.top + item.rect.bottom - pinSize) / 2;
			const COLORREF pinColor = m_fsBasketPinned ? RGB(255, 255, 255) : RGB(148, 163, 184);
			SetDCBrushColor(drawDc, pinColor);
			SetDCPenColor(drawDc, pinColor);
			Ellipse(drawDc, pinX, pinY, pinX + pinSize, pinY + pinSize);
			textRc.left += scaled(10);
		}
		SetTextColor(drawDc, ink);
		DrawTextW(drawDc, item.label.c_str(), -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	}

	if (saved != 0)
		RestoreDC(drawDc, saved);
	if (oldBmp != nullptr)
	{
		BitBlt(dc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
		SelectObject(memDc, oldBmp);
	}
	if (memBmp != nullptr)
		DeleteObject(memBmp);
	if (memDc != nullptr)
		DeleteDC(memDc);
}

LRESULT CALLBACK RDSRelayAppWindow::fullscreenBasketProcedure(
	HWND window,
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter)
{
	if (message == WM_NCCREATE)
	{
		const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(longParameter);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
		return TRUE;
	}
	auto *self = reinterpret_cast<RDSRelayAppWindow *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	if (self == nullptr)
		return DefWindowProcW(window, message, wordParameter, longParameter);

	const auto hitTestIndex = [self](int x, int y) -> int
	{
		const POINT pt{x, y};
		if (!self->m_fsBasketExpanded && !self->m_fsBasketItems.empty())
			return 0;
		for (std::size_t i = 0; i < self->m_fsBasketItems.size(); ++i)
		{
			if (PtInRect(&self->m_fsBasketItems[i].rect, pt) != FALSE)
				return static_cast<int>(i);
		}
		return -1;
	};

	switch (message)
	{
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT:
	{
		PAINTSTRUCT paint{};
		const HDC dc = BeginPaint(window, &paint);
		self->paintFullscreenBasket(dc);
		EndPaint(window, &paint);
		return 0;
	}
	case WM_MOUSEMOVE:
	{
		KillTimer(window, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID);
		const int idx = hitTestIndex(static_cast<short>(LOWORD(longParameter)),
			static_cast<short>(HIWORD(longParameter)));
		if (idx != self->m_fsBasketHoveredIndex)
		{
			self->m_fsBasketHoveredIndex = idx;
			InvalidateRect(window, nullptr, FALSE);
		}
		if (!self->m_fsBasketTrackingLeave)
		{
			TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, window, 0};
			if (TrackMouseEvent(&tme) != FALSE)
				self->m_fsBasketTrackingLeave = true;
		}
		return 0;
	}
	case WM_MOUSELEAVE:
		self->m_fsBasketTrackingLeave = false;
		if (self->m_fsBasketHoveredIndex != -1
			|| (GetCapture() != window && self->m_fsBasketPressedIndex != -1))
		{
			self->m_fsBasketHoveredIndex = -1;
			if (GetCapture() != window)
				self->m_fsBasketPressedIndex = -1;
			InvalidateRect(window, nullptr, FALSE);
		}
		if (self->m_fsBasketExpanded && !self->m_fsBasketPinned && GetCapture() != window)
			SetTimer(window, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID, FULLSCREEN_BASKET_AUTOHIDE_MS, nullptr);
		return 0;
	case WM_CAPTURECHANGED:
		if (self->m_fsBasketPressedIndex != -1)
		{
			self->m_fsBasketPressedIndex = -1;
			InvalidateRect(window, nullptr, FALSE);
		}
		return 0;
	case WM_TIMER:
		if (wordParameter == FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID)
		{
			KillTimer(window, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID);
			if (self->m_fsBasketExpanded && !self->m_fsBasketPinned)
			{
				self->m_fsBasketExpanded = false;
				self->m_fsBasketHoveredIndex = -1;
				self->m_fsBasketPressedIndex = -1;
				self->updateFullscreenBasketWindow();
			}
		}
		return 0;
	case WM_LBUTTONDOWN:
	{
		const int idx = hitTestIndex(static_cast<short>(LOWORD(longParameter)),
			static_cast<short>(HIWORD(longParameter)));
		self->m_fsBasketPressedIndex = idx;
		if (idx >= 0)
		{
			SetCapture(window);
			InvalidateRect(window, nullptr, FALSE);
		}
		return 0;
	}
	case WM_LBUTTONUP:
	{
		// Snapshot pressed index BEFORE ReleaseCapture(), which synchronously dispatches
		// WM_CAPTURECHANGED and clears m_fsBasketPressedIndex back to -1.
		const int pressedIdx = self->m_fsBasketPressedIndex;
		self->m_fsBasketPressedIndex = -1;
		if (GetCapture() == window)
			ReleaseCapture();
		const int x = static_cast<short>(LOWORD(longParameter));
		const int y = static_cast<short>(HIWORD(longParameter));
		RECT clientRc{};
		const bool insideWindow = GetClientRect(window, &clientRc) != FALSE
			&& PtInRect(&clientRc, POINT{x, y}) != FALSE;
		const int releasedIdx = insideWindow ? hitTestIndex(x, y) : -1;
		InvalidateRect(window, nullptr, FALSE);
		if (pressedIdx >= 0 && pressedIdx == releasedIdx
			&& static_cast<std::size_t>(pressedIdx) < self->m_fsBasketItems.size())
		{
			const int cmd = self->m_fsBasketItems[static_cast<std::size_t>(pressedIdx)].commandId;
			if (cmd == FULLSCREEN_BASKET_TOGGLE_CMD)
			{
				KillTimer(window, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID);
				self->m_fsBasketExpanded = !self->m_fsBasketExpanded;
				if (!self->m_fsBasketExpanded)
					self->m_fsBasketPinned = false;
				self->m_fsBasketHoveredIndex = -1;
				self->updateFullscreenBasketWindow();
				self->restoreViewerFocus();
			}
			else if (cmd == FULLSCREEN_BASKET_PIN_CMD)
			{
				self->m_fsBasketPinned = !self->m_fsBasketPinned;
				if (self->m_fsBasketPinned)
					KillTimer(window, FULLSCREEN_BASKET_AUTOHIDE_TIMER_ID);
				self->updateFullscreenBasketWindow();
				self->restoreViewerFocus();
			}
			else
			{
				if (!self->m_fsBasketPinned
					&& (cmd == QUICK_FILE_CONTROL_ID || cmd == CONNECTION_DETAILS_CONTROL_ID
						|| cmd == QUICK_TERMINAL_CONTROL_ID || cmd == QUICK_DIAGNOSTICS_CONTROL_ID))
				{
					self->m_fsBasketExpanded = false;
					self->updateFullscreenBasketWindow();
				}
				PostMessageW(self->m_window, WM_COMMAND, MAKEWPARAM(cmd, BN_CLICKED), 0);
			}
		}
		return 0;
	}
	case WM_NCDESTROY:
		SetWindowLongPtrW(window, GWLP_USERDATA, 0);
		if (self->m_fsToolbarWindow == window)
			self->m_fsToolbarWindow = nullptr;
		break;
	default:
		break;
	}
	return DefWindowProcW(window, message, wordParameter, longParameter);
}

void RDSRelayAppWindow::drawViewerToolbarButton(const DRAWITEMSTRUCT &item) const
{
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const bool hovered = !disabled && IsControlHovered(item.hwndItem);
	const bool onDrawer = item.CtlID == SUBMIT_COMMAND_ID
		|| (!isTerminalOnlyWindow()
			&& (item.CtlID == QUICK_BATCH_CONTROL_ID || item.CtlID == COPY_AI_PROMPT_CONTROL_ID));

	const bool recordingActive = item.CtlID == QUICK_RECORD_CONTROL_ID
		&& m_controller != nullptr && m_controller->hasPendingRecording();
	const bool disconnectActive = item.CtlID == CONNECT_CONTROL_ID
		&& (m_connectionActive || m_registrationRetry != 0);
	const bool danger = recordingActive || disconnectActive;

	const bool whiteboardActive = item.CtlID == WHITEBOARD_CONTROL_ID
		&& m_controller != nullptr
		&& m_controller->supportsApplicationAction(RDSApplicationAction::ClearWhiteboardApplicationAction);
	const bool wallpaperActive = item.CtlID == WALLPAPER_CONTROL_ID
		&& m_controller != nullptr && m_controller->isRemoteWallpaperHidden();
	const bool audioActive = item.CtlID == REMOTE_AUDIO_CONTROL_ID
		&& m_controller != nullptr && m_controller->isRemoteAudioEnabled();
	const bool terminalActive = item.CtlID == QUICK_TERMINAL_CONTROL_ID
		&& m_controller != nullptr && m_controller->isTerminalReady();
	const bool basketActive = item.CtlID == WINDOWED_BASKET_TOGGLE_ID && m_windowedBasketExpanded;
	const bool aiAccent = item.CtlID == COPY_AI_PROMPT_CONTROL_ID;
	const bool primary = item.CtlID == FULLSCREEN_CONTROL_ID || item.CtlID == SUBMIT_COMMAND_ID;
	const bool active = whiteboardActive || wallpaperActive || audioActive || terminalActive || basketActive;

	COLORREF bg = disabled ? RGB(241, 245, 249)
		: (pressed ? RGB(226, 232, 240) : (hovered ? RGB(241, 245, 249) : RGB(255, 255, 255)));
	COLORREF ink = disabled ? RGB(148, 163, 184) : RGB(30, 41, 59);
	COLORREF border = hovered && !disabled ? RGB(148, 163, 184) : RGB(203, 213, 225);

	if (!disabled && danger)
	{
		bg = pressed ? RGB(153, 27, 27) : (hovered ? RGB(239, 68, 68) : RGB(220, 38, 38));
		ink = RGB(255, 255, 255);
		border = bg;
	}
	else if (!disabled && aiAccent)
	{
		bg = pressed ? RGB(17, 94, 89) : (hovered ? RGB(13, 148, 136) : RGB(15, 118, 110));
		ink = RGB(255, 255, 255);
		border = bg;
	}
	else if (!disabled && (primary || active))
	{
		bg = pressed ? RGB(29, 78, 216) : (hovered ? RGB(59, 130, 246) : RGB(37, 99, 235));
		ink = RGB(255, 255, 255);
		border = bg;
	}

	HIGHCONTRASTW hc{};
	hc.cbSize = sizeof(hc);
	const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, hc.cbSize, &hc, 0) != FALSE
		&& (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
	if (highContrast)
	{
		bg = GetSysColor(pressed || active ? COLOR_HIGHLIGHT : COLOR_BTNFACE);
		ink = GetSysColor(disabled ? COLOR_GRAYTEXT : (pressed || active ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
		border = GetSysColor(COLOR_BTNTEXT);
	}

	const HDC dc = item.hDC;
	const int saved = SaveDC(dc);
	SelectObject(dc, GetStockObject(DC_BRUSH));
	SelectObject(dc, GetStockObject(DC_PEN));

	const COLORREF outerColor = highContrast ? GetSysColor(COLOR_BTNFACE)
		: (onDrawer ? VIEWER_CANVAS_BG : VIEWER_TOOLBAR_BG);
	SetDCBrushColor(dc, outerColor);
	FillRect(dc, &item.rcItem, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

	const int radius = scaled(5);
	SetDCBrushColor(dc, bg);
	SetDCPenColor(dc, border);
	RoundRect(dc, item.rcItem.left, item.rcItem.top, item.rcItem.right, item.rcItem.bottom,
		radius * 2, radius * 2);

	std::array<wchar_t, 128> text{};
	GetWindowTextW(item.hwndItem, text.data(), static_cast<int>(text.size()));
	const auto font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
	if (font != nullptr)
		SelectObject(dc, font);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, ink);
	RECT textRc = item.rcItem;
	DrawTextW(dc, text.data(), -1, &textRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0)
	{
		InflateRect(&textRc, -3, -3);
		DrawFocusRect(dc, &textRc);
	}
	if (saved != 0)
		RestoreDC(dc, saved);
}

void RDSRelayAppWindow::resizeFullscreenToMonitor()
{
	MONITORINFO monitor = {};
	monitor.cbSize = sizeof(monitor);
	if (!GetMonitorInfoW(MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST), &monitor))
		return;
	const RECT &bounds = monitor.rcMonitor;
	SetWindowPos(m_window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
		bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

void RDSRelayAppWindow::updateFullscreenShortcut(bool active)
{
	if (active && m_viewerStreaming && !m_fullscreenShortcutRegistered)
	{
		m_fullscreenShortcutRegistered =
			RegisterHotKey(m_window, FULLSCREEN_SHORTCUT_ID, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_RETURN) != FALSE;
	}
	else if ((!active || !m_viewerStreaming) && m_fullscreenShortcutRegistered)
	{
		UnregisterHotKey(m_window, FULLSCREEN_SHORTCUT_ID);
		m_fullscreenShortcutRegistered = false;
	}
}

void RDSRelayAppWindow::stopViewerPresentation()
{
	if (!m_viewerStreaming)
		return;
	m_viewerStreaming = false;
	m_enterFullscreenOnRestore = false;
	m_wasTerminalReady = false;
	if (m_noticeBanner != nullptr && m_noticeBannerVisible)
	{
		m_noticeBannerVisible = false;
		ShowWindow(m_noticeBanner, SW_HIDE);
	}
	updateFullscreenShortcut(false);
	setFullscreen(false);
	ShowWindow(m_fullscreenButton, SW_HIDE);
	updateWhiteboardControls();
	SetWindowTextW(m_sessionHost, L"远程桌面会话已结束，可关闭窗口或重新连接。");
	RECT clientArea{};
	if (GetClientRect(m_window, &clientArea))
		layoutControls(clientArea.right, clientArea.bottom);
	InvalidateRect(m_sessionHost, nullptr, TRUE);
}

void RDSRelayAppWindow::toggleConnection()
{
	if (m_connectionActive || m_registrationRetry != 0)
		disconnectFromRelay();
	else if (!m_deviceAccessToken.empty() && !m_deviceAccessPersistent
		&& m_role == RDSRelayRole::ServerRelayRole && m_registrationAttempted)
		setStatus(L"Return to the device window to generate a fresh access password.");
	else
		connectToRelay();
}

void RDSRelayAppWindow::connectToRelay()
{
	m_connectionIssue.clear();
	m_fatalConnectionError = false;
	RDSRdpBackendPolicy backendPolicy = m_backendPolicy;
	if (m_fileOnly)
	{
		backendPolicy = RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy;
	}
	else if (m_terminalOnly)
	{
		backendPolicy = RDSRdpBackendPolicy::AutomaticRdpBackendPolicy;
	}
	else if (!IsWindows10OrGreater())
	{
		if (backendPolicy == RDSRdpBackendPolicy::DirectOnlyRdpBackendPolicy)
		{
			setStatus(L"Direct COM requires Windows 10 or later. Choose Loopback in the Session menu.");
			return;
		}
		backendPolicy = RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy;
	}
	const bool retrying = m_registrationRetry != 0;
	const bool managedAccess = !m_deviceAccessToken.empty();
	std::wstring address = m_registeredRelayAddress;
	std::uint16_t port = m_registeredRelayPort;
	if (!retrying && !managedAccess)
	{
		address = WindowText(m_addressEdit);
		const std::wstring portText = WindowText(m_portEdit);
		wchar_t *end = nullptr;
		const unsigned long parsedPort = std::wcstoul(portText.c_str(), &end, 10);
		if (address.empty() || portText.empty() || end == nullptr || *end != L'\0'
			|| parsedPort == 0 || parsedPort > 65535)
		{
			MessageBoxW(m_window, L"Enter a valid Relay address and port.",
				L"Invalid input", MB_OK | MB_ICONWARNING);
			return;
		}
		port = static_cast<std::uint16_t>(parsedPort);
	}

	std::wstring token = managedAccess ? m_deviceAccessToken : WindowText(m_keyEdit);
	const bool server = m_role == RDSRelayRole::ServerRelayRole;
	int result = ERROR_SUCCESS;
	if (server && !managedAccess && (m_registrationAttempted || token.empty()))
	{
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		result = GeneratePairingToken(&token);
	}
	if (result == ERROR_SUCCESS)
		result = m_connection.start(m_role, address, port, token, backendPolicy, managedAccess);
	m_connectionActive = result == ERROR_SUCCESS;
	if (result == ERROR_SUCCESS && server)
	{
		m_registrationAttempted = true;
		m_registeredRelayAddress = address;
		m_registeredRelayPort = port;
		if (!managedAccess)
			SetWindowTextW(m_keyEdit, token.c_str());
	}
	SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
	if (result != ERROR_SUCCESS)
	{
		if (retrying)
		{
			if (managedAccess && server && m_registrationRecoveryEnabled
				&& (m_deviceAccessPersistent || isTemporaryAccessAvailable()))
			{
				scheduleRegistrationRetry();
				return;
			}
			disconnectFromRelay();
			setStatus(L"Could not restart Relay registration. Check local settings and register again.");
			return;
		}
		if (managedAccess && server)
		{
			const std::wstring status = HresultMessage(L"Device registration could not start", HRESULT_FROM_WIN32(result));
			appendLog(status);
			setStatus(status);
			return;
		}
		MessageBoxW(
			m_window,
			managedAccess ? L"Device access could not start. Check relay settings and device credentials."
			: server ? L"Registration could not start. Check the Relay endpoint, token and local settings."
				: L"Connection could not start. Use a 64-character one-time token generated by the Server.",
			L"Connection error",
			MB_OK | MB_ICONERROR);
		return;
	}

	setConnectionControlsEnabled(false);
	SetWindowTextW(m_connectButton, L"断开连接");
	InvalidateRect(m_connectButton, nullptr, FALSE);
	appendLog(L"已启动后台连接任务。");
}

void RDSRelayAppWindow::disconnectFromRelay()
{
	KillTimer(m_window, REGISTRATION_RETRY_TIMER_ID);
	m_registrationRetry = 0;
	stopRelaySession();
	setStatus(L"已断开连接。");
}

void RDSRelayAppWindow::chooseRdpBackend(UINT command)
{
	if (m_connectionActive || m_registrationRetry != 0 || m_sessionMenu == nullptr
		|| (command == RDP_BACKEND_DIRECT_MENU_ID && !IsWindows10OrGreater()))
		return;
	for (const auto &item : RDP_BACKEND_MENU_ITEMS)
	{
		if (command != item.id)
			continue;
		m_backendPolicy = item.policy;
		CheckMenuRadioItem(m_sessionMenu, RDP_BACKEND_AUTO_MENU_ID, RDP_BACKEND_LOOPBACK_MENU_ID,
			command, MF_BYCOMMAND);
		setStatus(std::wstring(item.label) + L" for the next connection.");
		break;
	}
}

void RDSRelayAppWindow::stopRelaySession()
{
	if (m_stoppingSession)
		return;
	m_stoppingSession = true;
	const bool wasActive = m_connectionActive;
	m_connectionActive = false;
	m_authenticatedSession = false;
	m_registered = false;
	m_terminalOnlyWelcomeShown = false;
	m_lastDiagnosticReport.clear();
	m_aiPromptCopiedUntil = 0;
	updateAiCopyButtonLabel();
	if (!m_fileOnly)
		closeInSessionFilesWindow();
	else if (m_remoteFiles)
		m_remoteFiles->setReady(false, false);
	if (m_window != nullptr)
		KillTimer(m_window, DEVICE_ACCESS_RENEWAL_TIMER_ID);
	// Abort blocking relay socket I/O before joining controller worker threads so
	// in-flight sends unwind immediately instead of stalling the UI thread.
	m_connection.abortIo();
	if (m_controller != nullptr)
		m_controller->stop();
	m_connection.stop();
	stopViewerPresentation();
	// Drop events left by the joined worker before a new connection can reuse these observers.
	MSG pending = {};
	while (PeekMessageW(&pending, m_window, RELAY_EVENT_MESSAGE, RELAY_DATA_OFFER_MESSAGE, PM_REMOVE))
	{
		if (pending.message == WM_QUIT)
		{
			PostQuitMessage(static_cast<int>(pending.wParam));
			break;
		}
		DispatchMessageW(&pending);
	}
	if (wasActive)
		SetWindowTextW(m_keyEdit, L"");
	setConnectionControlsEnabled(true);
	const bool server = m_role == RDSRelayRole::ServerRelayRole;
	SetWindowTextW(m_connectButton, server ? L"注册上线" : L"重新连接");
	InvalidateRect(m_connectButton, nullptr, FALSE);
	setControlButtonLabel(server ? L"Approve request" : L"Request control");
	m_stoppingSession = false;
}

void RDSRelayAppWindow::toggleRegistrationRecovery()
{
	if (m_role != RDSRelayRole::ServerRelayRole || !m_deviceAccessToken.empty())
		return;
	m_registrationRecoveryEnabled = !m_registrationRecoveryEnabled;
	CheckMenuItem(GetMenu(m_window), REGISTRATION_RECOVERY_MENU_ID,
		MF_BYCOMMAND | (m_registrationRecoveryEnabled ? MF_CHECKED : MF_UNCHECKED));
	if (!m_registrationRecoveryEnabled && m_registrationRetry != 0)
		disconnectFromRelay();
	const wchar_t *status = m_registrationRecoveryEnabled
		? L"Server can retry registration up to three times after a network loss. New pairing is required."
		: L"Automatic Relay registration recovery disabled.";
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::scheduleRegistrationRetry()
{
	const unsigned int shift = (std::min)(m_registrationRetry, 3U);
	UINT delay = (std::min)(
		REGISTRATION_RETRY_BASE_DELAY_MILLISECONDS << shift,
		REGISTRATION_RETRY_MAX_DELAY_MILLISECONDS);
	if (!m_deviceAccessToken.empty() && !m_deviceAccessPersistent)
	{
		const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
			m_deviceAccessEnabledAt + TEMPORARY_DEVICE_ACCESS_LIFETIME - std::chrono::steady_clock::now()).count();
		delay = static_cast<UINT>(std::clamp<std::chrono::milliseconds::rep>(remaining, 1, delay));
	}
	if (m_registrationRetry < MAXIMUM_REGISTRATION_RETRIES)
		++m_registrationRetry;
	if (SetTimer(m_window, REGISTRATION_RETRY_TIMER_ID, delay, nullptr) == 0)
	{
		m_registrationRetry = 0;
		setStatus(L"Could not schedule Relay retry. Register again with a fresh token.");
		return;
	}
	setConnectionControlsEnabled(false);
	SetWindowTextW(m_connectButton, L"Cancel retry");
	const std::wstring status = !m_deviceAccessToken.empty()
		? L"Relay lost. Device will register again automatically while the access password is valid."
		: L"Relay lost. Registration retry " + std::to_wstring(m_registrationRetry)
			+ L"/" + std::to_wstring(MAXIMUM_REGISTRATION_RETRIES) + L" scheduled; old sessions ended.";
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::retryRegistration()
{
	if (m_elevationPending || m_stoppingSession)
		return;
	KillTimer(m_window, REGISTRATION_RETRY_TIMER_ID);
	if (!m_registrationRecoveryEnabled || m_registrationRetry == 0 || m_connectionActive)
		return;
	if (!m_deviceAccessToken.empty() && !m_deviceAccessPersistent && !isTemporaryAccessAvailable())
	{
		disconnectFromRelay();
		setStatus(L"The temporary access password has expired or was already used.");
		return;
	}
	connectToRelay();
}

bool RDSRelayAppWindow::isTemporaryAccessAvailable() const
{
	return !isTemporaryAccessConsumed() && !isTemporaryAccessExpired();
}

bool RDSRelayAppWindow::isTemporaryAccessExpired() const
{
	return !m_deviceAccessToken.empty() && !m_deviceAccessPersistent
		&& m_deviceAccessEnabledAt != std::chrono::steady_clock::time_point()
		&& std::chrono::steady_clock::now() - m_deviceAccessEnabledAt >= TEMPORARY_DEVICE_ACCESS_LIFETIME;
}

bool RDSRelayAppWindow::isDispatching() const
{
	return m_dispatchDepth > 0;
}

void RDSRelayAppWindow::renewDeviceAccess()
{
	if (m_deviceAccessToken.empty() || !m_registered || !m_connectionActive)
		return;
	if (!m_deviceAccessPersistent && !isTemporaryAccessAvailable())
		return;
	const int result = m_connection.rotatePairingToken(m_deviceAccessToken);
	if (result != ERROR_SUCCESS)
		appendLog(HresultMessage(L"Device registration renewal", HRESULT_FROM_WIN32(result)));
}

void RDSRelayAppWindow::restartWithElevation()
{
	if (m_role != RDSRelayRole::ServerRelayRole || m_ownerWindow != nullptr
		|| !m_privilegeStatusKnown || m_isElevated)
		return;
	m_elevationPending = true;
	if (MessageBoxW(m_window,
		L"Close all current sessions and tasks, then ask Windows to restart this Server as administrator? "
		L"The local user must approve the Windows UAC prompt. The new Server creates a fresh token; "
		L"viewers must pair again and request permission. If UAC is cancelled, this window remains disconnected.",
		L"Restart with administrator privileges", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
	{
		m_elevationPending = false;
		return;
	}

	std::vector<wchar_t> executable(32768, L'\0');
	const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
	if (length == 0 || length >= executable.size())
	{
		m_elevationPending = false;
		setStatus(L"Could not resolve the application path; restart cancelled.");
		return;
	}
	const std::wstring path(executable.data(), length);
	const std::wstring directory = path.substr(0, path.find_last_of(L"\\/"));
	// Revoke remote input and stop tasks before Windows displays the local consent prompt.
	disconnectFromRelay();
	generatePairingToken();
	SHELLEXECUTEINFOW execution = {};
	execution.cbSize = sizeof(execution);
	execution.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	execution.hwnd = m_window;
	execution.lpVerb = L"runas";
	execution.lpFile = path.c_str();
	execution.lpDirectory = directory.c_str();
	execution.nShow = SW_SHOWNORMAL;
	// No token, invitation, task, --startup flag, or previous command line crosses the boundary.
	const BOOL started = ShellExecuteExW(&execution);
	const DWORD error = started ? ERROR_SUCCESS : GetLastError();
	if (execution.hProcess != nullptr)
		CloseHandle(execution.hProcess);
	m_elevationPending = false;
	if (!started)
	{
		setStatus(error == ERROR_CANCELLED ? L"Administrator restart cancelled. Register again with a fresh token."
			: L"Administrator restart failed. Win32 error " + std::to_wstring(error) + L".");
		return;
	}
	PostMessageW(m_window, WM_CLOSE, 0, 0);
}

void RDSRelayAppWindow::handleRelayEvent(const RDSRelayEvent &event)
{
	appendLog(FormatRelayEvent(event));
	const bool isClosingStage = event.stage == RDSRelayConnectionStage::ClosingRelayConnectionStage
		|| event.stage == RDSRelayConnectionStage::ClosedRelayConnectionStage;
	if (event.type == RDSRelayEventType::ErrorRelayEventType && m_connectionIssue.empty())
	{
		if (event.message.find(L"DEVICE_OWNERSHIP_MISMATCH") != std::wstring::npos)
		{
			m_connectionIssue = L"此识别码与已登记的设备身份不符，请检查两端的设备信息。";
			m_fatalConnectionError = true;
		}
		else if (event.errorCode == WSAEPROTONOSUPPORT)
		{
			m_connectionIssue = L"协议版本不兼容，请核对两端和中继的版本。";
			m_fatalConnectionError = true;
		}
		else if (event.stage == RDSRelayConnectionStage::TcpConnectingRelayConnectionStage)
			m_connectionIssue = L"无法连接中继，请检查网络、中继地址和 TCP 端口。";
		else if (event.stage == RDSRelayConnectionStage::TlsAuthenticatingRelayConnectionStage)
		{
			m_connectionIssue = L"中继 TLS 握手失败，请检查服务器证书、客户端信任配置和系统时间。";
			if (event.errorCode == ERROR_ACCESS_DENIED)
				m_fatalConnectionError = true;
		}
		else if (m_role == RDSRelayRole::ServerRelayRole && !m_deviceAccessToken.empty()
			&& event.stage == RDSRelayConnectionStage::RegisteringRelayConnectionStage
			&& event.errorCode == ERROR_GEN_FAILURE)
		{
			m_connectionIssue = SessionUiText(m_instance, IDS_SESSION_DEVICE_IDENTITY_FAILED,
				L"Windows device identity could not sign in. Check the host console for the Windows error.");
			m_fatalConnectionError = true;
		}
		else if (event.stage == RDSRelayConnectionStage::WaitingForPeerRelayConnectionStage)
			m_connectionIssue = L"设备配对失败，请核对识别码，并确认对方已上线。";
	}
	if (!m_connectionIssue.empty() && (isClosingStage || event.type == RDSRelayEventType::ErrorRelayEventType))
		setStatus(m_connectionIssue);
	else if (!m_fileOnly || !isClosingStage)
		setStatus(event.message);
	if (event.type == RDSRelayEventType::RegisteredRelayEventType)
	{
		m_registered = true;
		m_connectionIssue.clear();
		m_fatalConnectionError = false;
		if (m_deviceAccessPersistent
			&& SetTimer(m_window, DEVICE_ACCESS_RENEWAL_TIMER_ID, DEVICE_ACCESS_RENEWAL_MILLISECONDS, nullptr) == 0)
			appendLog(L"Automatic device registration renewal could not be scheduled.");
		if (m_registrationRetry != 0)
		{
			m_registrationRetry = 0;
			const wchar_t *status = m_deviceAccessToken.empty()
				? L"Relay registration recovered. Share the fresh token for a new session."
				: L"Relay registration recovered. The device is available for a new connection.";
			appendLog(status);
			setStatus(status);
		}
	}
	else if (event.type == RDSRelayEventType::PairedRelayEventType
		&& m_controller != nullptr)
	{
		if (!m_deviceAccessToken.empty() && !m_deviceAccessPersistent
			&& m_role == RDSRelayRole::ServerRelayRole)
		{
			if (!isTemporaryAccessAvailable())
			{
				m_controller->onParticipantDisconnected(event.sessionId);
				m_connection.closeSession(event.sessionId);
				setStatus(L"The temporary access password has expired or was already used.");
				return;
			}
		}
		renewDeviceAccess();
		const HRESULT result = m_controller->onPaired(
			&m_connection,
			event.sessionId,
			event.rdpBackend);
		if (FAILED(result))
		{
			appendLog(HresultMessage(L"RDP session setup", result));
			if (IsMissingRdpComponent(result))
			{
				m_connectionIssue = SessionUiText(m_instance, IDS_SESSION_RDP_COMPONENT_MISSING, L"Windows RDP Sharing is unavailable.");
				setStatus(m_connectionIssue);
			}
			else
				setStatus(result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
				? L"Direct RDP is unavailable. Disconnect, choose Loopback in Session, and pair again."
				: (result == HRESULT_FROM_WIN32(ERROR_ACCOUNT_LOCKED_OUT)
					? L"多次验证失败，已暂时锁定连接。"
					: L"RDP session setup failed."));
		}
		else if (result == S_FALSE)
		{
			const wchar_t *message = m_deviceAccessToken.empty()
				? L"Ephemeral key exchange started; compare the code on both endpoints."
				: L"Authenticating the device and the access password.";
			appendLog(message);
			setStatus(message);
		}
		else
		{
			appendLog(L"RDP transport is ready.");
			setStatus(L"Remote desktop transport is ready.");
		}
	}
	else if (event.type
		== RDSRelayEventType::ParticipantDisconnectedRelayEventType
		|| event.type == RDSRelayEventType::SessionResetRelayEventType)
	{
		if (m_controller == nullptr)
			return;
		m_authenticatedSession = false;
		if (m_remoteFiles)
			m_remoteFiles->setReady(false, false);
		const bool controllerDisconnected = m_controller->onParticipantDisconnected(event.sessionId);
		stopViewerPresentation();
		if (event.type == RDSRelayEventType::SessionResetRelayEventType && m_controlButton != nullptr)
		{
			setControlButtonLabel(
				m_role == RDSRelayRole::ServerRelayRole ? L"Approve request" : L"Request control");
			setStatus(event.message);
		}
		else if (controllerDisconnected && m_controlButton != nullptr)
		{
			setControlButtonLabel(L"Approve request");
		}
	}
	else if (event.type == RDSRelayEventType::DisconnectedRelayEventType)
	{
		const bool wasRetrying = m_registrationRetry != 0;
		const bool retryAllowed = m_deviceAccessToken.empty()
			? (m_registered || wasRetrying) && m_registrationRetry < MAXIMUM_REGISTRATION_RETRIES
			: m_deviceAccessPersistent || isTemporaryAccessAvailable();
		const bool retry = m_role == RDSRelayRole::ServerRelayRole && !m_elevationPending
			&& m_registrationRecoveryEnabled && event.retryableConnectionLoss && retryAllowed;
		stopRelaySession();
		if (retry)
		{
			scheduleRegistrationRetry();
			return;
		}
		m_registrationRetry = 0;
		if (wasRetrying)
		{
			setStatus(m_deviceAccessToken.empty() ? L"Relay registration recovery ended. Register again with a fresh token."
				: L"Relay registration recovery ended. Return to the device window to start receiving again.");
		}
	}
}

void RDSRelayAppWindow::handleDataOffer(
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer)
{
	if (m_controller == nullptr)
		return;
	const HRESULT result = m_controller->onDataOffer(
		&m_connection,
		sessionId,
		offer);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"KCP data route setup", result));
		return;
	}
	appendLog(L"Authenticated UDP/KCP route offer accepted; binding started.");
}

void RDSRelayAppWindow::handleInvitation(
	const RDSRelaySessionId &sessionId,
	std::vector<std::uint8_t> *invitation)
{
	if (invitation == nullptr)
		return;

	HRESULT result = E_NOTIMPL;
	if (m_controller != nullptr)
		result = m_controller->onInvitation(
			&m_connection,
			sessionId,
			*invitation);
	if (!invitation->empty())
		SecureZeroMemory(invitation->data(), invitation->size());
	invitation->clear();

	if (FAILED(result))
	{
		appendLog(HresultMessage(L"RDP Viewer setup", result));
		const std::wstring status = IsMissingRdpComponent(result)
			? SessionUiText(m_instance, IDS_SESSION_RDP_COMPONENT_MISSING, L"Windows RDP Sharing is unavailable.")
			: result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
			? L"Direct RDP is unavailable. Disconnect, choose Loopback in Session, and pair again."
			: L"Remote desktop connection failed. Check the RDP error in the activity log.";
		appendLog(status);
		setStatus(status);
		return;
	}
	appendLog(L"RDP Viewer connection requested; waiting for authentication and streaming confirmation.");
	setStatus(L"Remote desktop authentication in progress.");
}

void RDSRelayAppWindow::handleControlMessage(
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId)
{
	if (m_controller == nullptr)
		return;

	std::wstring status;
	std::wstring nextButtonLabel;
	const HRESULT result = m_controller->onControlMessage(
		&m_connection,
		messageType,
		sessionId,
		&status,
		&nextButtonLabel);
	updateWhiteboardControls();
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Control message", result));
		return;
	}
	appendLog(status);
	setStatus(status);
	setControlButtonLabel(nextButtonLabel.c_str());
}

void RDSRelayAppWindow::handleTaskMessage(
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	if (m_controller == nullptr)
		return;
	const bool pendingListing = m_remoteFiles && m_controller->isListingRequest(sessionId, requestId);
	const bool fileListResult = pendingListing && messageType == RDSRelayMessageType::FileListResultRelayMessageType;
	const bool fileListError = pendingListing && (messageType == RDSRelayMessageType::TaskErrorRelayMessageType
		|| messageType == RDSRelayMessageType::FileCancelRelayMessageType);
	std::wstring status;
	const HRESULT result = m_controller->onTaskMessage(
		&m_connection,
		messageType,
		requestId,
		sessionId,
		payload,
		&status);
	if (FAILED(result))
	{
		const std::wstring error = HresultMessage(L"Task message", result);
		appendLog(error);
		if (fileListResult || fileListError)
			m_remoteFiles->requestFailed(error);
		return;
	}
	if (!status.empty())
	{
		if (!m_deviceAccessToken.empty() && m_role == RDSRelayRole::ClientRelayRole
			&& messageType == RDSRelayMessageType::KeyRejectRelayMessageType)
			m_connectionIssue = status;
		if (messageType == RDSRelayMessageType::TerminalOutputRelayMessageType)
		{
			appendTerminalRaw(status);
		}
		else if (messageType == RDSRelayMessageType::TerminalAcceptRelayMessageType)
		{
			appendLog(status);
			m_terminalRemoteIdentity.clear();
			m_terminalRemoteCwd.clear();
			m_terminalBuffer.clear();
			setLogViewMode(true);
			setStatus(status);
		}
		else if (messageType == RDSRelayMessageType::TerminalResultRelayMessageType)
		{
			appendTerminalRaw(L"\r\n[终端会话已结束]\r\n");
			appendLog(status);
			setStatus(status);
		}
		else if (messageType == RDSRelayMessageType::CommandAcceptRelayMessageType
			|| messageType == RDSRelayMessageType::CommandResultRelayMessageType)
		{
			// Keep single-command lifecycle chatter in the status bar & session log only.
			appendLog(status);
			setStatus(status);
		}
		else if (messageType == RDSRelayMessageType::CommandOutputRelayMessageType)
		{
			if (m_showingTerminalView)
				appendTerminalRaw(status);
			appendLog(status);
		}
		else
		{
			appendLog(status);
			// The file pane owns its status while a listing refresh is pending.
			if (fileListResult || fileListError)
				SetWindowTextW(m_statusLabel, status.c_str());
			else
				setStatus(status);
		}
	}
	if (result == S_OK && messageType == RDSRelayMessageType::KeyConfirmationRelayMessageType
		&& m_role == RDSRelayRole::ServerRelayRole && !m_deviceAccessToken.empty()
		&& !m_deviceAccessPersistent && m_controller->hasAuthenticatedDeviceSession())
	{
		m_temporaryAccessConsumed = true;
	}
	if (result == S_OK && messageType == RDSRelayMessageType::StreamingRelayMessageType
		&& m_role == RDSRelayRole::ClientRelayRole)
	{
		m_connectionIssue.clear();
		m_authenticatedSession = true;
		m_didAuthenticateSession = true;
	}
	if (result == S_OK && m_remoteFiles)
	{
		if (messageType == RDSRelayMessageType::StreamingRelayMessageType)
		{
			m_remoteFiles->setReady(true, m_controller->supportsManagedFiles());
		}
		else if (fileListResult)
		{
			std::wstring listing;
			if (DecodeTaskText(payload, &listing) == RDSTaskDecodeResult::SuccessTaskDecodeResult)
				m_remoteFiles->showListing(listing);
		}
		else if (fileListError)
		{
			m_remoteFiles->requestFailed(status);
		}
	}
	if (m_remoteFiles && (messageType == RDSRelayMessageType::FileVerifyRelayMessageType
		|| messageType == RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == RDSRelayMessageType::TaskErrorRelayMessageType))
	{
		m_remoteFiles->tick();
	}
	if (result == S_OK && messageType == RDSRelayMessageType::DiagnosticResultRelayMessageType
		&& m_role == RDSRelayRole::ClientRelayRole)
	{
		std::wstring decodedReport;
		if (DecodeTaskText(payload, &decodedReport) == RDSTaskDecodeResult::SuccessTaskDecodeResult)
		{
			m_lastDiagnosticReport = std::move(decodedReport);
			if (isManagedViewer() && !m_fullscreen)
				toggleDrawer(true);
			setStatus(L"已收到被控端 AI 诊断摘要，可点击「复制AI提示词」直接发送给 AI 协助分析。");
		}
	}
	if (result == S_OK && messageType == RDSRelayMessageType::StreamingRelayMessageType
		&& isTerminalOnlyWindow())
	{
		if (m_viewerStreaming)
			stopViewerPresentation();
		applyTerminalOnlyLayoutMode();
		if (!m_terminalOnlyWelcomeShown)
		{
			m_terminalOnlyWelcomeShown = true;
			appendLog(
				L"============================================================\r\n"
				L"  纯 TLS 加密终端／AI 排障通道已就绪（无需 RDP 组件与 UDP）\r\n"
				L"  1. 点击「开终端」开启交互 cmd，或直接在下方输入单条命令回车执行\r\n"
				L"  2. 点击「AI诊断」采集对方系统／硬件／网络／进程／RDP 组件脱敏快照\r\n"
				L"  3. 点击「复制AI提示词」一键导出 Markdown 现场，直接粘贴给 AI 分析与写补丁\r\n"
				L"  4. 点击「传文件」全盘直传 exe／日志，「发.bat」可直接下发本地批处理脚本\r\n"
				L"============================================================");
		}
		updateCommandControls();
		refreshNoticeBanner();
		RECT clientArea{};
		if (GetClientRect(m_window, &clientArea))
			layoutControls(clientArea.right, clientArea.bottom);
		if (m_commandEdit != nullptr && IsWindowVisible(m_commandEdit) && IsWindowEnabled(m_commandEdit))
			SetFocus(m_commandEdit);
	}
	else if (result == S_OK && messageType == RDSRelayMessageType::StreamingRelayMessageType
		&& isManagedViewer() && !m_viewerStreaming)
	{
		m_viewerStreaming = true;
		SetWindowTextW(m_sessionHost, L"");
		InvalidateRect(m_sessionHost, nullptr, TRUE);
		if (!m_fullscreen)
			ShowWindow(m_fullscreenButton, SW_SHOW);
		updateWhiteboardControls();
		RECT clientArea{};
		if (GetClientRect(m_window, &clientArea))
			layoutControls(clientArea.right, clientArea.bottom);
		updateFullscreenShortcut(GetActiveWindow() == m_window && !IsIconic(m_window));
	}
}

void RDSRelayAppWindow::handleControlLeaseTimer()
{
	if (m_controller == nullptr || m_stoppingSession || isDispatching())
		return;

	std::wstring status;
	std::wstring nextButtonLabel;
	++m_dispatchDepth;
	const HRESULT result = m_controller->updateControlLease(
		&status,
		&nextButtonLabel);
	--m_dispatchDepth;
	if (m_remoteFiles)
		m_remoteFiles->tick();
	if (m_viewerStreaming || isTerminalOnlyWindow())
		refreshNoticeBanner();
	updateAiCopyButtonLabel();
	if (result == S_FALSE)
		return;
	updateWhiteboardControls();
	if (status.empty() && FAILED(result))
		status = HresultMessage(L"Session background task", result);
	if (m_role == RDSRelayRole::ClientRelayRole && status.rfind(L"[Transport Failed] ", 0) == 0)
		m_connectionIssue = status.substr(std::size(L"[Transport Failed] ") - 1);
	appendLog(status);
	setStatus(status);
	if (!nextButtonLabel.empty())
		setControlButtonLabel(nextButtonLabel.c_str());
}

bool RDSRelayAppWindow::canRevokeControl() const
{
	return m_role == RDSRelayRole::ServerRelayRole && m_connectionActive
		&& m_controller != nullptr && m_controller->canRevokeControl();
}

void RDSRelayAppWindow::revokeControl()
{
	if (canRevokeControl())
		toggleControlPermission();
}

void RDSRelayAppWindow::setRequireControlApproval(bool requireApproval)
{
	if (m_role == RDSRelayRole::ServerRelayRole && m_controller != nullptr)
		m_controller->setRequireControlApproval(requireApproval);
}

std::size_t RDSRelayAppWindow::activeParticipantCount() const
{
	return m_role == RDSRelayRole::ServerRelayRole && m_connectionActive && m_controller != nullptr
		? m_controller->activeParticipantCount()
		: 0U;
}

void RDSRelayAppWindow::toggleControlPermission()
{
	if (m_controller == nullptr || !m_controller->supportsControlToggle())
		return;

	std::wstring status;
	std::wstring nextButtonLabel;
	const HRESULT result = m_controller->toggleControl(&status, &nextButtonLabel);
	updateWhiteboardControls();
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Control permission change", result));
		return;
	}
	appendLog(status);
	setStatus(status);
	setControlButtonLabel(nextButtonLabel.c_str());
}

void RDSRelayAppWindow::submitCommand()
{
	if (m_controller == nullptr || !m_controller->supportsCommandSubmission())
		return;
	const bool terminalReady = m_controller->isTerminalReady();
	const std::wstring inputText = WindowText(m_commandEdit);
	if (terminalReady)
	{
		const std::size_t first = inputText.find_first_not_of(L" \t");
		const std::size_t last = inputText.find_last_not_of(L" \t");
		const std::wstring trimmed = (first != std::wstring::npos && last != std::wstring::npos)
			? inputText.substr(first, last - first + 1U)
			: std::wstring();
		if (_wcsicmp(trimmed.c_str(), L"cls") == 0 || _wcsicmp(trimmed.c_str(), L"clear") == 0)
		{
			m_terminalBuffer.clear();
			if (m_showingTerminalView && m_logEdit != nullptr)
				SetWindowTextW(m_logEdit, L"");
			if (!m_terminalRemoteCwd.empty())
				appendTerminalRaw(m_terminalRemoteCwd + L">");
			if (m_commandEdit != nullptr)
			{
				SetWindowTextW(m_commandEdit, L"");
				SetFocus(m_commandEdit);
			}
			return;
		}
		if (!m_showingTerminalView)
			setLogViewMode(true);
		if (!trimmed.empty())
		{
			constexpr std::size_t MAX_COMMAND_HISTORY = 100U;
			if (m_commandHistory.empty() || m_commandHistory.back() != trimmed)
			{
				if (m_commandHistory.size() >= MAX_COMMAND_HISTORY)
					m_commandHistory.erase(m_commandHistory.begin());
				m_commandHistory.push_back(trimmed);
			}
			m_commandHistoryIndex = m_commandHistory.size();
			m_commandHistoryDraft.clear();
			// Echo verbatim inline right after the remote cmd.exe prompt (e.g. C:\Users\wps\Desktop>dir).
			appendTerminalRaw(trimmed + L"\r\n");
			if (trimmed.size() > 3U && _wcsnicmp(trimmed.c_str(), L"cd", 2) == 0
				&& (trimmed[2] == L' ' || trimmed[2] == L'\t'))
			{
				std::wstring arg = trimmed.substr(3);
				while (!arg.empty() && (arg.front() == L' ' || arg.front() == L'\t' || arg.front() == L'"'))
					arg.erase(arg.begin());
				while (!arg.empty() && (arg.back() == L' ' || arg.back() == L'\t' || arg.back() == L'"'))
					arg.pop_back();
				const std::size_t dot = arg.find_last_of(L'.');
				if (dot != std::wstring::npos)
				{
					const wchar_t *ext = arg.c_str() + dot;
					if (_wcsicmp(ext, L".exe") == 0 || _wcsicmp(ext, L".bat") == 0
						|| _wcsicmp(ext, L".cmd") == 0 || _wcsicmp(ext, L".msi") == 0
						|| _wcsicmp(ext, L".lnk") == 0)
					{
						setStatus(L"提示：cd 仅用于切换目录；启动程序请用 start \"\" \"" + arg + L"\"（操作的是远端电脑）。");
					}
				}
			}
		}
		else
		{
			appendTerminalRaw(L"\r\n");
		}
	}
	else if (!inputText.empty())
	{
		constexpr std::size_t MAX_COMMAND_HISTORY = 100U;
		if (m_commandHistory.empty() || m_commandHistory.back() != inputText)
		{
			if (m_commandHistory.size() >= MAX_COMMAND_HISTORY)
				m_commandHistory.erase(m_commandHistory.begin());
			m_commandHistory.push_back(inputText);
		}
		m_commandHistoryIndex = m_commandHistory.size();
		m_commandHistoryDraft.clear();
		if (m_showingTerminalView)
			appendTerminalRaw(L"\r\n> " + inputText + L"\r\n");
	}
	std::wstring status;
	const HRESULT result = m_controller->submitCommand(inputText, &status);
	updateViewerOptionControls();
	if (FAILED(result))
	{
		const std::wstring failure = !status.empty() ? status : HresultMessage(L"命令提交", result);
		appendLog(failure);
		setStatus(failure);
		return;
	}
	if (!status.empty())
	{
		if (!terminalReady)
			appendLog(status);
		setStatus(status);
	}
	if (result == S_OK && terminalReady && m_commandEdit != nullptr)
	{
		SetWindowTextW(m_commandEdit, L"");
		SetFocus(m_commandEdit);
	}
	else if (result == S_OK && !terminalReady && m_commandEdit != nullptr)
	{
		if (!m_showingTerminalView)
			setStatus(status);
		SetFocus(m_commandEdit);
	}
}

void RDSRelayAppWindow::offerFile()
{
	if (m_controller == nullptr)
		return;
	++m_dispatchDepth;
	std::vector<wchar_t> path(32768, L'\0');
	OPENFILENAMEW dialog = {};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = m_window;
	dialog.lpstrFile = path.data();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.lpstrFilter = L"All files\0*.*\0\0";
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&dialog))
	{
		--m_dispatchDepth;
		return;
	}
	std::wstring status;
	const HRESULT result = m_controller->offerFile(path.data(), &status);
	--m_dispatchDepth;
	if (FAILED(result))
	{
		const auto failure = status.empty() ? HresultMessage(L"File offer", result) : status;
		appendLog(failure);
		setStatus(failure);
		return;
	}
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::offerBackup()
{
	if (m_controller == nullptr || !m_controller->supportsApplicationAction(
		RDSApplicationAction::OfferBackupApplicationAction))
		return;
	++m_dispatchDepth;
	std::wstring sourceDirectory;
	const auto scopeTitle = SessionUiText(m_instance, IDS_SESSION_BACKUP_SOURCE, L"选择备份源目录");
	if (!ChooseFileSystemFolder(m_window, scopeTitle.c_str(), &sourceDirectory))
	{
		--m_dispatchDepth;
		return;
	}
	std::vector<wchar_t> archivePath(32768, L'\0');
	OPENFILENAMEW dialog = {};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = m_window;
	dialog.lpstrFile = archivePath.data();
	dialog.nMaxFile = static_cast<DWORD>(archivePath.size());
	dialog.lpstrFilter = L"Remote Desktop backup\0*.rdsbackup\0\0";
	dialog.lpstrDefExt = L"rdsbackup";
	dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT;
	if (!GetSaveFileNameW(&dialog))
	{
		--m_dispatchDepth;
		return;
	}
	std::wstring status;
	const HRESULT result = m_controller->performApplicationAction(
		RDSApplicationAction::OfferBackupApplicationAction,
		sourceDirectory + L"\n" + archivePath.data(),
		&status);
	--m_dispatchDepth;
	if (FAILED(result))
	{
		const auto failure = status.empty() ? HresultMessage(L"Backup upload", result) : status;
		appendLog(failure);
		setStatus(failure);
		return;
	}
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::performApplicationAction(RDSApplicationAction action)
{
	performApplicationAction(action, std::wstring());
}

void RDSRelayAppWindow::performApplicationAction(
	RDSApplicationAction action,
	const std::wstring &argument)
{
	if (m_controller == nullptr || !m_controller->supportsApplicationAction(action))
		return;
	std::wstring status;
	const HRESULT result = m_controller->performApplicationAction(
		action,
		argument,
		&status);
	if (FAILED(result))
	{
		const std::wstring failure = !status.empty() ? status : HresultMessage(L"操作失败", result);
		appendLog(failure);
		setStatus(failure);
		return;
	}
	if (!status.empty())
	{
		appendLog(status);
		setStatus(status);
	}
}

void RDSRelayAppWindow::toggleRecording()
{
	if (m_controller == nullptr
		|| !m_controller->supportsApplicationAction(
			RDSApplicationAction::ToggleRecordingApplicationAction))
		return;
	std::wstring path;
	if (!m_controller->hasPendingRecording())
	{
		++m_dispatchDepth;
		std::vector<wchar_t> buffer(32768, L'\0');
		SYSTEMTIME localNow{};
		GetLocalTime(&localNow);
		swprintf_s(buffer.data(), buffer.size(),
			L"远程桌面录屏_%04u%02u%02u_%02u%02u%02u.mp4",
			localNow.wYear, localNow.wMonth, localNow.wDay,
			localNow.wHour, localNow.wMinute, localNow.wSecond);
		OPENFILENAMEW dialog = {};
		dialog.lStructSize = sizeof(dialog);
		dialog.hwndOwner = m_window;
		dialog.lpstrTitle = L"选择录屏保存位置（MP4: 15fps H.264 + 远程声音 / 仅录远端视图）";
		dialog.lpstrFile = buffer.data();
		dialog.nMaxFile = static_cast<DWORD>(buffer.size());
		dialog.lpstrFilter = L"MP4 高清视频 (*.mp4)\0*.mp4\0AVI 兼容文件 (*.avi)\0*.avi\0\0";
		dialog.lpstrDefExt = L"mp4";
		dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT;
		const BOOL picked = GetSaveFileNameW(&dialog);
		--m_dispatchDepth;
		if (GetForegroundWindow() == m_window)
			m_controller->setViewerWindowActive(true);
		if (!picked)
			return;
		path = buffer.data();
	}
	std::wstring status;
	const HRESULT result = m_controller->performApplicationAction(
		RDSApplicationAction::ToggleRecordingApplicationAction,
		path,
		&status);
	if (FAILED(result))
	{
		if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
			return;
		if (status.empty())
			status = HresultMessage(L"录屏", result);
	}

	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::generatePairingToken()
{
	if (!m_deviceAccessToken.empty())
		return;
	if (m_role != RDSRelayRole::ServerRelayRole)
		return;
	if (m_registrationRetry != 0)
	{
		setStatus(L"Wait for registration to recover before rotating its token.");
		return;
	}

	std::wstring token;
	const int generationResult = GeneratePairingToken(&token);
	if (generationResult != ERROR_SUCCESS)
	{
		appendLog(L"Secure one-time token generation failed.");
		setStatus(L"One-time token generation failed.");
		return;
	}
	if (m_connection.isRunning())
	{
		const int rotationResult = m_connection.rotatePairingToken(token);
		if (rotationResult != ERROR_SUCCESS)
		{
			SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
			appendLog(L"The new one-time token could not be sent to Relay.");
			setStatus(L"One-time token rotation send failed.");
			return;
		}
	}

	SetWindowTextW(m_keyEdit, token.c_str());
	SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
	appendLog(L"Fresh 256-bit one-time token generated; it expires after five minutes by default.");
	setStatus(L"One-time token ready. Share it through a trusted channel.");
}

void RDSRelayAppWindow::copyPairingToken()
{
	if (!m_deviceAccessToken.empty())
		return;
	if (m_role != RDSRelayRole::ServerRelayRole)
		return;
	std::wstring token = WindowText(m_keyEdit);
	if (!IsValidPairingToken(token))
	{
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		MessageBoxW(
			m_window,
			L"Generate a valid one-time token first.",
			L"Token unavailable",
			MB_OK | MB_ICONWARNING);
		return;
	}

	const SIZE_T byteCount = (token.size() + 1U) * sizeof(wchar_t);
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, byteCount);
	if (memory == nullptr)
	{
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		return;
	}
	void *destination = GlobalLock(memory);
	if (destination == nullptr)
	{
		GlobalFree(memory);
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		return;
	}
	CopyMemory(destination, token.c_str(), byteCount);
	GlobalUnlock(memory);

	bool copied = false;
	if (OpenClipboard(m_window))
	{
		if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory) != nullptr)
		{
			memory = nullptr;
			copied = true;
		}
		CloseClipboard();
	}
	if (memory != nullptr)
		GlobalFree(memory);
	SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
	if (copied)
	{
		appendLog(L"One-time token copied explicitly; clear the clipboard after sharing it.");
		setStatus(L"One-time token copied to the clipboard.");
	}
	else
	{
		appendLog(L"The one-time token could not be copied to the clipboard.");
		setStatus(L"Clipboard copy failed.");
	}
}

void RDSRelayAppWindow::viewTrustedDevices()
{
	std::vector<RDSTrustedDeviceRecord> records;
	const HRESULT result = ListTrustedDevices(
		m_role == RDSRelayRole::ServerRelayRole,
		&records);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Trusted device list", result));
		return;
	}
	if (records.empty())
	{
		MessageBoxW(
			m_window,
			L"No peer device identities are currently trusted.",
			L"Trusted devices",
			MB_OK | MB_ICONINFORMATION);
		return;
	}

	std::wstring message;
	const std::size_t displayedCount = (std::min)(
		records.size(),
		static_cast<std::size_t>(20));
	for (std::size_t index = 0; index < displayedCount; ++index)
	{
		const RDSTrustedDeviceRecord &record = records[index];
		message += record.displayName + L"\n  "
			+ FormatTrustedDeviceFingerprint(record.fingerprint)
			+ L"\n  Last connected: "
			+ FormatTrustedDeviceLastSeen(record.lastSeenFileTime)
			+ L"\n  Scope: " + record.permissionScope + L"\n\n";
	}
	if (records.size() > displayedCount)
		message += L"Additional devices are omitted from this view.\n";
	MessageBoxW(
		m_window,
		message.c_str(),
		L"Trusted devices",
		MB_OK | MB_ICONINFORMATION);
}

void RDSRelayAppWindow::revokeTrustedDevices()
{
	if (MessageBoxW(
		m_window,
		L"Revoke every trusted peer identity for this application role? "
			L"Future connections will require a fresh session-code comparison.",
		L"Revoke trusted devices",
		MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
	{
		return;
	}
	const HRESULT result = RevokeAllTrustedDevices(
		m_role == RDSRelayRole::ServerRelayRole);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Trusted device revocation", result));
		setStatus(L"Trusted device revocation failed.");
		return;
	}
	if (m_connectionActive || m_registrationRetry != 0)
		disconnectFromRelay();
	if (m_role == RDSRelayRole::ServerRelayRole)
		generatePairingToken();
	appendLog(L"All trusted peer identities for this role were revoked.");
	setStatus(L"Trusted devices revoked and active sessions closed.");
}

void RDSRelayAppWindow::savePersistentConnection()
{
	if (!m_deviceAccessToken.empty())
		return;
	RDSPersistentConnection connection;
	connection.address = WindowText(m_addressEdit);
	connection.pairingKey = PERSISTED_ONE_TIME_TOKEN_MARKER;
	const std::wstring portText = WindowText(m_portEdit);
	wchar_t *end = nullptr;
	const unsigned long port = std::wcstoul(portText.c_str(), &end, 10);
	if (connection.address.empty() || end == nullptr || *end != L'\0'
		|| port == 0 || port > 65535)
	{
		SecureZeroMemory(
			connection.pairingKey.data(),
			connection.pairingKey.size() * sizeof(wchar_t));
		MessageBoxW(
			m_window,
			L"Enter a valid Relay address and port first.",
			L"Cannot save Relay endpoint",
			MB_OK | MB_ICONWARNING);
		return;
	}
	if (MessageBoxW(
		m_window,
		L"Save only the Relay address and port for the current Windows user? "
		L"The short-lived pairing token is never persisted.",
		L"Save Relay endpoint securely",
		MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
	{
		SecureZeroMemory(
			connection.pairingKey.data(),
			connection.pairingKey.size() * sizeof(wchar_t));
		return;
	}
	connection.port = static_cast<std::uint16_t>(port);
	const HRESULT result = SavePersistentConnection(
		m_role == RDSRelayRole::ServerRelayRole,
		connection);
	SecureZeroMemory(
		connection.pairingKey.data(),
		connection.pairingKey.size() * sizeof(wchar_t));
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Secure pairing save", result));
		return;
	}
	appendLog(L"Relay endpoint saved without the one-time pairing token.");
	setStatus(L"Relay endpoint saved securely; startup remains opt-in.");
}

void RDSRelayAppWindow::forgetPersistentConnection()
{
	if (MessageBoxW(
		m_window,
		L"Forget the saved pairing, disable Server startup, clear the key field, "
		L"and disconnect the current session?",
		L"Revoke saved pairing",
		MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
		return;
	if (m_connectionActive || m_registrationRetry != 0)
		disconnectFromRelay();
	const HRESULT deleteResult = DeletePersistentConnection(
		m_role == RDSRelayRole::ServerRelayRole);
	HRESULT startupResult = S_OK;
	if (m_role == RDSRelayRole::ServerRelayRole)
		startupResult = SetLoginStartupEnabled(RDSLoginStartupTarget::ServerLoginStartupTarget, false);
	SetWindowTextW(m_keyEdit, L"");
	if (m_role == RDSRelayRole::ServerRelayRole)
		generatePairingToken();
	if (FAILED(deleteResult) || FAILED(startupResult))
	{
		appendLog(HresultMessage(
			L"Pairing revocation",
			FAILED(deleteResult) ? deleteResult : startupResult));
		return;
	}
	appendLog(L"Saved pairing revoked, startup disabled, and active session disconnected.");
	setStatus(L"Saved pairing revoked.");
}

void RDSRelayAppWindow::setStartupEnabled(bool enabled)
{
	if (m_role != RDSRelayRole::ServerRelayRole)
		return;
	if (enabled)
	{
		RDSPersistentConnection saved;
		const HRESULT loadResult = LoadPersistentConnection(true, &saved);
		if (SUCCEEDED(loadResult))
		{
			SecureZeroMemory(
				saved.pairingKey.data(),
				saved.pairingKey.size() * sizeof(wchar_t));
		}
		if (FAILED(loadResult))
		{
			MessageBoxW(
				m_window,
				L"Save the Relay endpoint securely before enabling startup.",
				L"Startup not enabled",
				MB_OK | MB_ICONWARNING);
			return;
		}
		if (MessageBoxW(
			m_window,
			L"Start the Server visibly when this Windows user signs in, generate a fresh "
			L"one-time token, and register it? The window remains visible and this can "
			L"be disabled from the same menu.",
			L"Enable visible startup",
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
			return;
	}
	const HRESULT result = SetLoginStartupEnabled(RDSLoginStartupTarget::ServerLoginStartupTarget, enabled);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Startup setting", result));
		return;
	}
	const std::wstring status = enabled
		? L"Visible per-user Server startup enabled."
		: L"Server startup disabled.";
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::appendLog(const std::wstring &message)
{
	const std::wstring normalized = NormalizeLogLineEndings(message);
	if (normalized.empty())
		return;
	const std::wstring chunk = normalized + L"\r\n";
	m_sessionLogBuffer += chunk;
	if (m_sessionLogBuffer.size() > TRIM_LOG_EDIT_THRESHOLD)
		m_sessionLogBuffer.erase(0, m_sessionLogBuffer.size() / 2U);
	if (m_logEdit == nullptr || m_showingTerminalView)
		return;
	int existingLength = GetWindowTextLengthW(m_logEdit);
	if (existingLength > static_cast<int>(TRIM_LOG_EDIT_THRESHOLD))
	{
		SendMessageW(m_logEdit, EM_SETSEL, 0, existingLength / 2);
		SendMessageW(m_logEdit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
		existingLength = GetWindowTextLengthW(m_logEdit);
	}
	SendMessageW(m_logEdit, EM_SETSEL, static_cast<WPARAM>(existingLength), static_cast<LPARAM>(existingLength));
	SendMessageW(
		m_logEdit,
		EM_REPLACESEL,
		FALSE,
		reinterpret_cast<LPARAM>(chunk.c_str()));
	SendMessageW(m_logEdit, EM_SCROLLCARET, 0, 0);
}

void RDSRelayAppWindow::updateTerminalContextFromOutput(const std::wstring &chunk)
{
	const std::size_t idTag = chunk.find(L"[远端 ");
	if (idTag != std::wstring::npos)
	{
		const std::size_t idEnd = chunk.find(L" | CMD]", idTag + 4U);
		if (idEnd != std::wstring::npos && idEnd > idTag + 4U)
			m_terminalRemoteIdentity = chunk.substr(idTag + 4U, idEnd - (idTag + 4U));
	}
	// Detect trailing Windows CMD prompt line such as "C:\Users\wps\Desktop>" or "D:\>".
	const std::size_t tailStart = m_terminalBuffer.size() > 300U ? (m_terminalBuffer.size() - 300U) : 0U;
	const std::size_t lastNl = m_terminalBuffer.find_last_of(L"\r\n");
	const std::size_t lineStart = (lastNl == std::wstring::npos || lastNl + 1U < tailStart)
		? (lastNl == std::wstring::npos ? 0U : lastNl + 1U)
		: (lastNl + 1U);
	if (lineStart < m_terminalBuffer.size())
	{
		const std::wstring line = m_terminalBuffer.substr(lineStart);
		if (line.size() >= 4U && line.back() == L'>'
			&& ((line[0] >= L'A' && line[0] <= L'Z') || (line[0] >= L'a' && line[0] <= L'z'))
			&& line[1] == L':' && line[2] == L'\\')
		{
			m_terminalRemoteCwd = line.substr(0, line.size() - 1U);
		}
	}
	refreshTerminalStatusContext();
}

void RDSRelayAppWindow::refreshTerminalStatusContext()
{
	const bool ready = m_controller != nullptr && m_controller->isTerminalReady();
	if (!ready)
		return;
	if (m_commandLabel != nullptr)
	{
		const std::wstring label = !m_terminalRemoteIdentity.empty()
			? (m_terminalRemoteIdentity + L">")
			: L"远端终端>";
		wchar_t current[128] = {};
		GetWindowTextW(m_commandLabel, current, static_cast<int>(std::size(current)));
		if (label != current)
			SetWindowTextW(m_commandLabel, label.c_str());
	}
	if (m_statusLabel != nullptr && m_showingTerminalView)
	{
		std::wstring ctx = L"远端终端";
		if (!m_terminalRemoteIdentity.empty())
			ctx += L" [" + m_terminalRemoteIdentity + L"]";
		if (!m_terminalRemoteCwd.empty())
			ctx += L"  |  当前目录：" + m_terminalRemoteCwd;
		ctx += L"  |  ↑/↓ 历史 · Ctrl+L 清屏";
		wchar_t current[512] = {};
		GetWindowTextW(m_statusLabel, current, static_cast<int>(std::size(current)));
		if (ctx != current)
			SetWindowTextW(m_statusLabel, ctx.c_str());
	}
}

void RDSRelayAppWindow::appendTerminalRaw(const std::wstring &rawChunk)
{
	if (rawChunk.empty())
		return;
	std::wstring normalized;
	normalized.reserve(rawChunk.size() + 8U);
	for (std::size_t i = 0; i < rawChunk.size(); ++i)
	{
		const wchar_t ch = rawChunk[i];
		if (ch == L'\r')
		{
			if (i + 1U < rawChunk.size() && rawChunk[i + 1U] == L'\n')
				++i;
			normalized += L"\r\n";
		}
		else if (ch == L'\n')
		{
			normalized += L"\r\n";
		}
		else
		{
			normalized.push_back(ch);
		}
	}
	m_terminalBuffer += normalized;
	if (m_terminalBuffer.size() > TRIM_LOG_EDIT_THRESHOLD)
		m_terminalBuffer.erase(0, m_terminalBuffer.size() / 2U);
	updateTerminalContextFromOutput(normalized);
	if (m_logEdit == nullptr || !m_showingTerminalView)
		return;
	int existingLength = GetWindowTextLengthW(m_logEdit);
	if (existingLength > static_cast<int>(TRIM_LOG_EDIT_THRESHOLD))
	{
		SendMessageW(m_logEdit, EM_SETSEL, 0, existingLength / 2);
		SendMessageW(m_logEdit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));
		existingLength = GetWindowTextLengthW(m_logEdit);
	}
	SendMessageW(m_logEdit, EM_SETSEL, static_cast<WPARAM>(existingLength), static_cast<LPARAM>(existingLength));
	SendMessageW(m_logEdit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(normalized.c_str()));
	SendMessageW(m_logEdit, EM_SCROLLCARET, 0, 0);
}

void RDSRelayAppWindow::setLogViewMode(bool showTerminal)
{
	if (m_showingTerminalView == showTerminal && m_logEdit != nullptr)
	{
		if (m_logViewSwitchButton != nullptr)
			SetWindowTextW(m_logViewSwitchButton, m_showingTerminalView ? L"看日志" : L"看终端");
		return;
	}
	m_showingTerminalView = showTerminal;
	if (m_logViewSwitchButton != nullptr)
		SetWindowTextW(m_logViewSwitchButton, m_showingTerminalView ? L"看日志" : L"看终端");
	if (m_drawerButton != nullptr && isManagedViewer())
	{
		const bool termActive = m_controller != nullptr && m_controller->isTerminalReady();
		SetWindowTextW(m_drawerButton,
			m_drawerExpanded ? (m_showingTerminalView ? L"收起终端" : L"收起日志")
				: (termActive ? L"展开终端" : L"指令／日志"));
	}
	if (m_logEdit != nullptr)
	{
		const std::wstring &content = m_showingTerminalView ? m_terminalBuffer : m_sessionLogBuffer;
		SetWindowTextW(m_logEdit, content.c_str());
		const int len = GetWindowTextLengthW(m_logEdit);
		SendMessageW(m_logEdit, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
		SendMessageW(m_logEdit, EM_SCROLLCARET, 0, 0);
		InvalidateRect(m_logEdit, nullptr, TRUE);
	}
	if (m_showingTerminalView)
		refreshTerminalStatusContext();
}

void RDSRelayAppWindow::setConnectionControlsEnabled(bool enabled)
{
	EnableWindow(m_addressEdit, enabled ? TRUE : FALSE);
	EnableWindow(m_portEdit, enabled ? TRUE : FALSE);
	EnableWindow(m_keyEdit, enabled ? TRUE : FALSE);
	if (m_sessionMenu == nullptr)
		return;
	const bool directSupported = IsWindows10OrGreater();
	for (const auto &item : RDP_BACKEND_MENU_ITEMS)
	{
		const bool available = enabled && (item.id != RDP_BACKEND_DIRECT_MENU_ID || directSupported);
		EnableMenuItem(m_sessionMenu, item.id, MF_BYCOMMAND | (available ? MF_ENABLED : MF_GRAYED));
	}
}

void RDSRelayAppWindow::setStatus(const std::wstring &status)
{
	m_lastRawStatus = status;
	std::wstring display = status;
	if (m_role == RDSRelayRole::ClientRelayRole)
	{
		if (status == L"Control request denied; another controller may be active.")
		{
			const int reason = m_controller != nullptr ? m_controller->controlViewOnlyReasonCode() : 0;
			if (reason == 1)
				display = L"当前为仅观看模式（被控端需本机同意），点击「请求控制」可申请键鼠权限。";
			else if (reason == 2)
				display = L"当前为仅观看模式（已有其他控制端正在控制），稍后可点击「请求控制」。";
			else if (reason == 3)
				display = L"被控端已拒绝本次键鼠控制请求，当前保持仅观看模式。";
			else
				display = L"当前为仅观看模式（被控端需本机同意或已有其他控制端），点击「请求控制」可申请键鼠权限。";
		}
		else if (status == L"Keyboard and mouse control granted.")
			display = L"已获得键鼠控制权。";
		else if (status == L"Control request approved; this Client is interactive.")
			display = L"控制请求已批准，当前可操作键鼠。";
		else if (status == L"Server revoked control; this Client remains view-only.")
			display = L"被控端已收回键鼠控制权，当前为仅观看模式。";
		else if (status == L"Control released; this Client remains view-only.")
			display = L"已释放键鼠控制权，当前为仅观看模式。";
		else if (status == L"Waiting for keyboard and mouse access.")
			display = L"正在等待被控端同意键鼠控制…";
		else if (status == L"Waiting for the authenticated desktop connection.")
			display = L"正在等待远程桌面连接就绪…";
		else if (status == L"Remote desktop shutdown or in progress.")
			display = L"远程桌面正在断开或尚未就绪。";
	}
	SetWindowTextW(m_statusLabel, display.c_str());
	if (m_fileOnly && m_remoteFiles)
		m_remoteFiles->setStatus(display);
}

int RDSRelayAppWindow::scaled(int value) const
{
	return MulDiv(value, m_dpi, 96);
}

int RunRelayApplication(
	HINSTANCE instance,
	int showCommand,
	RDSRelayRole role,
	IRDSRelayApplicationController *controller,
	bool autoConnect)
{
	SetProcessDPIAware();
	RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
		return static_cast<int>(apartment.result());

	RDSRelayAppWindow application(role, controller, autoConnect);
	const int result = application.init(instance, showCommand);
	if (result != ERROR_SUCCESS)
	{
		const std::wstring message = HresultMessage(L"Application startup", static_cast<HRESULT>(result));
		MessageBoxW(
			nullptr,
			message.c_str(),
			L"Startup error",
			MB_OK | MB_ICONERROR);
		return result;
	}
	return application.run();
}
}
