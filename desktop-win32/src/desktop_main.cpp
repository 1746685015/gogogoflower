/*
 * File: desktop_main.cpp
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Start the unified Win32 remote desktop window and own both session roles.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <shellapi.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "../resources/resource.h"
#include "desktop_activity.h"
#include "linux_access.h"
#include "system_image_backup.h"
#include "app/client_session_controller.h"
#include "app/server_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/device_access.h"
#include "remote/file_transfer_history.h"
#include "remote/persistent_config.h"
#include "remote/process_privilege.h"
#include "remote/relay_app_window.h"
#include "remote/session_ui_text.h"
#include "remote/shell_path.h"
#include "remote/tls_client_stream.h"
#include "remote/visual_studio_debugger.h"

namespace
{
constexpr wchar_t SETTINGS_PATH[] = L"Software\\RemoteDesktopCourseProject\\Desktop";
constexpr wchar_t RELAY_SETTING[] = L"Relay";
constexpr wchar_t LONG_PASSWORD_SETTING[] = L"UseLongTermPassword";
constexpr wchar_t RECEPTION_PAUSED_SETTING[] = L"ReceptionPaused";
constexpr wchar_t ELEVATED_RESTART_ARGUMENT[] = L"--elevated-restart";
constexpr wchar_t DESKTOP_INSTANCE_MUTEX[] = L"Local\\RemoteDesktopCourseProject-Desktop-SingleInstance";
constexpr DWORD DESKTOP_RESTART_WAIT_MS = 20000;
constexpr wchar_t RELAY_PIN_ENVIRONMENT[] = L"RDS_RELAY_CERT_SHA256";
constexpr UINT_PTR UI_TIMER = 1;
constexpr UINT UI_TIMER_INTERVAL_MS = 1000;
constexpr ULONGLONG TEMPORARY_LIFETIME_MS = 5 * 60 * 1000;
constexpr UINT MAX_ADDRESS_LENGTH = 253;
constexpr UINT MAX_DEVICE_ENTRY_LENGTH = 64;
constexpr UINT MAX_RELAY_PIN_LENGTH = 128;
constexpr COLORREF DESKTOP_BACKGROUND = RGB(244, 247, 250);
constexpr COLORREF DESKTOP_SIDEBAR = RGB(27, 36, 50);
constexpr COLORREF DESKTOP_SIDEBAR_CARD = RGB(36, 48, 66);
constexpr COLORREF DESKTOP_SIDEBAR_ACTIVE = RGB(41, 58, 86);
constexpr COLORREF DESKTOP_SIDEBAR_DIVIDER = RGB(47, 60, 80);
constexpr COLORREF DESKTOP_SIDEBAR_TEXT = RGB(226, 232, 240);
constexpr COLORREF DESKTOP_SIDEBAR_MUTED = RGB(148, 163, 184);
constexpr COLORREF DESKTOP_TEXT = RGB(23, 35, 50);
constexpr COLORREF DESKTOP_SECONDARY_TEXT = RGB(91, 107, 126);
constexpr COLORREF DESKTOP_BORDER = RGB(214, 224, 234);
constexpr COLORREF DESKTOP_CARD_SHADOW = RGB(231, 238, 245);
constexpr COLORREF DESKTOP_ACTION = RGB(15, 118, 110);
constexpr COLORREF DESKTOP_ACTION_PRESSED = RGB(17, 94, 89);
constexpr COLORREF DESKTOP_CONNECT = RGB(37, 99, 235);
constexpr COLORREF DESKTOP_CONNECT_PRESSED = RGB(29, 78, 216);
constexpr COLORREF DESKTOP_MODE_ACTIVE_BG = RGB(239, 246, 255);
constexpr COLORREF DESKTOP_DANGER_BG = RGB(254, 242, 242);
constexpr COLORREF DESKTOP_DANGER_BORDER = RGB(252, 165, 165);
constexpr COLORREF DESKTOP_DANGER_TEXT = RGB(185, 28, 28);
constexpr COLORREF DESKTOP_ONLINE = RGB(22, 163, 74);
constexpr COLORREF DESKTOP_OFFLINE_DOT = RGB(148, 163, 184);
constexpr ULONGLONG CLIPBOARD_FEEDBACK_MS = 2000;
constexpr std::size_t MAXIMUM_CLIPBOARD_TEXT_CHARACTERS = 512;

struct RDSSystemImageLaunch
{
	HRESULT result = E_FAIL;
	std::unique_ptr<void, decltype(&CloseHandle)> process{nullptr, CloseHandle};
	std::wstring target;
};

struct RDSRelaySettings
{
	RDSRelaySettings()
		: address()
		, pin()
		, port(50031)
	{
	}

	std::wstring address;
	std::wstring pin;
	std::uint16_t port;
};

struct RDSSettingsDialog
{
	RDSSettingsDialog(HINSTANCE instanceValue, const RDSRelaySettings &settingsValue)
		: instance(instanceValue)
		, settings(settingsValue)
	{
	}

	HINSTANCE instance;
	RDSRelaySettings settings;
};

HFONT CreateDesktopFont(int points, int dpi, int weight, const wchar_t *face = L"Microsoft YaHei UI")
{
	return CreateFontW(-MulDiv(points, dpi, 72), 0, 0, 0, weight,
		FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

template <typename Controller>
struct RDSRoleWindow
{
	explicit RDSRoleWindow(remote::RDSRelayRole role)
		: controller()
		, window(role, &controller, false)
	{
	}

	Controller controller;
	remote::RDSRelayAppWindow window;
};

std::wstring LoadText(HINSTANCE instance, UINT resource)
{
	std::array<wchar_t, 256> buffer{};
	const int length = LoadStringW(instance, resource, buffer.data(), static_cast<int>(buffer.size()));
	return length > 0 ? std::wstring(buffer.data(), static_cast<std::size_t>(length)) : std::wstring();
}

std::wstring ReadControl(HWND dialog, int control)
{
	std::array<wchar_t, MAX_ADDRESS_LENGTH + 1> buffer{};
	const int length = GetDlgItemTextW(dialog, control, buffer.data(), static_cast<int>(buffer.size()));
	std::wstring value(buffer.data(), static_cast<std::size_t>(length));
	SecureZeroMemory(buffer.data(), sizeof(buffer));
	return value;
}

void ClearSecret(std::wstring *secret)
{
	if (!secret->empty())
		SecureZeroMemory(secret->data(), secret->size() * sizeof(wchar_t));
	secret->clear();
}

bool IsRelayAddressValid(const std::wstring &address)
{
	if (address.empty() || address.size() > MAX_ADDRESS_LENGTH)
		return false;
	for (const wchar_t character : address)
	{
		if (character <= L' ' || character == L'/' || character == L'\\')
			return false;
	}
	return true;
}

bool ParseRelayPort(const std::wstring &text, std::uint16_t *port)
{
	if (text.empty() || text.size() > 5 || text.find_first_not_of(L"0123456789") != std::wstring::npos)
		return false;
	const unsigned long value = std::wcstoul(text.c_str(), nullptr, 10);
	if (value == 0 || value > 65535)
		return false;
	*port = static_cast<std::uint16_t>(value);
	return true;
}

bool IsRelayPinValid(const std::wstring &pin)
{
	remote::RDSTlsCertificateSha256 digest{};
	return pin.empty() || remote::ParseTlsCertificateSha256(pin, &digest);
}

bool ApplyRelayPin(const std::wstring &pin)
{
	if (pin.empty() && GetEnvironmentVariableW(RELAY_PIN_ENVIRONMENT, nullptr, 0) == 0)
		return true;
	return SetEnvironmentVariableW(RELAY_PIN_ENVIRONMENT, pin.empty() ? nullptr : pin.c_str()) != FALSE;
}

void ApplyBundledRelayPin(RDSRelaySettings *settings)
{
	if (settings->pin.empty() && settings->port == RDS_DEFAULT_RELAY_PORT
		&& _wcsicmp(settings->address.c_str(), RDS_DEFAULT_RELAY_ADDRESS) == 0)
		settings->pin = RDS_DEFAULT_RELAY_PIN;
}

void LoadRelaySettings(RDSRelaySettings *settings)
{
	std::array<wchar_t, MAX_ADDRESS_LENGTH + MAX_RELAY_PIN_LENGTH + 9> buffer{};
	DWORD bytes = static_cast<DWORD>(sizeof(buffer));
	if (RegGetValueW(HKEY_CURRENT_USER, SETTINGS_PATH, RELAY_SETTING,
		RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes) == ERROR_SUCCESS)
	{
		const std::wstring saved(buffer.data());
		const std::size_t separator = saved.find(L'\n');
		if (separator != std::wstring::npos)
		{
			const std::size_t pinSeparator = saved.find(L'\n', separator + 1);
			const std::wstring address = pinSeparator == std::wstring::npos
				? saved.substr(separator + 1) : saved.substr(separator + 1, pinSeparator - separator - 1);
			const std::wstring pin = pinSeparator == std::wstring::npos ? L"" : saved.substr(pinSeparator + 1);
			if (IsRelayAddressValid(address) && IsRelayPinValid(pin)
				&& ParseRelayPort(saved.substr(0, separator), &settings->port))
			{
				settings->address = address;
				settings->pin = pin;
				if (pinSeparator == std::wstring::npos)
					ApplyBundledRelayPin(settings);
				return;
			}
		}
	}

	std::array<wchar_t, MAX_RELAY_PIN_LENGTH + 1> environmentPin{};
	const DWORD pinLength = GetEnvironmentVariableW(RELAY_PIN_ENVIRONMENT,
		environmentPin.data(), static_cast<DWORD>(environmentPin.size()));
	if (pinLength != 0 && pinLength < environmentPin.size())
		settings->pin.assign(environmentPin.data(), pinLength);
	remote::RDSPersistentConnection saved;
	for (const bool hostRole : {true, false})
	{
		const HRESULT loaded = remote::LoadPersistentConnection(hostRole, &saved);
		ClearSecret(&saved.pairingKey);
		if (SUCCEEDED(loaded) && IsRelayAddressValid(saved.address) && saved.port != 0)
		{
			settings->address = saved.address;
			settings->port = saved.port;
			ApplyBundledRelayPin(settings);
			return;
		}
	}

	settings->address = RDS_DEFAULT_RELAY_ADDRESS;
	settings->port = RDS_DEFAULT_RELAY_PORT;
	ApplyBundledRelayPin(settings);
}

bool SaveRelaySettings(const RDSRelaySettings &settings)
{
	const std::wstring saved = std::to_wstring(settings.port) + L"\n" + settings.address + L"\n" + settings.pin;
	const DWORD bytes = static_cast<DWORD>((saved.size() + 1) * sizeof(wchar_t));
	return RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS_PATH, RELAY_SETTING, REG_SZ, saved.c_str(), bytes)
		== ERROR_SUCCESS;
}

INT_PTR CALLBACK RelaySettingsProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_INITDIALOG)
	{
		auto *data = reinterpret_cast<RDSSettingsDialog *>(parameter);
		SetWindowLongPtrW(dialog, DWLP_USER, parameter);
		SetDlgItemTextW(dialog, IDC_RELAY_ADDRESS, data->settings.address.c_str());
		SetDlgItemInt(dialog, IDC_RELAY_PORT, data->settings.port, FALSE);
		SetDlgItemTextW(dialog, IDC_RELAY_PIN, data->settings.pin.c_str());
		SendDlgItemMessageW(dialog, IDC_RELAY_ADDRESS, EM_SETLIMITTEXT, MAX_ADDRESS_LENGTH, 0);
		SendDlgItemMessageW(dialog, IDC_RELAY_PORT, EM_SETLIMITTEXT, 5, 0);
		SendDlgItemMessageW(dialog, IDC_RELAY_PIN, EM_SETLIMITTEXT, MAX_RELAY_PIN_LENGTH, 0);
		return TRUE;
	}
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(word) == IDCANCEL))
	{
		EndDialog(dialog, IDCANCEL);
		return TRUE;
	}
	if (message != WM_COMMAND || LOWORD(word) != IDOK)
		return FALSE;

	auto *data = reinterpret_cast<RDSSettingsDialog *>(GetWindowLongPtrW(dialog, DWLP_USER));
	const std::wstring address = ReadControl(dialog, IDC_RELAY_ADDRESS);
	const std::wstring pin = ReadControl(dialog, IDC_RELAY_PIN);
	std::uint16_t port = 0;
	if (!IsRelayAddressValid(address) || !ParseRelayPort(ReadControl(dialog, IDC_RELAY_PORT), &port))
	{
		const std::wstring error = LoadText(data->instance, IDS_RELAY_INVALID);
		MessageBoxW(dialog, error.c_str(), nullptr, MB_OK | MB_ICONINFORMATION);
		return TRUE;
	}
	if (!IsRelayPinValid(pin))
	{
		const std::wstring error = LoadText(data->instance, IDS_RELAY_PIN_INVALID);
		MessageBoxW(dialog, error.c_str(), nullptr, MB_OK | MB_ICONINFORMATION);
		return TRUE;
	}
	data->settings.address = address;
	data->settings.port = port;
	data->settings.pin = pin;
	EndDialog(dialog, IDOK);
	return TRUE;
}

bool CopyText(HWND owner, const std::wstring &value)
{
	if (value.empty() || !OpenClipboard(owner))
		return false;
	HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (value.size() + 1) * sizeof(wchar_t));
	bool copied = false;
	if (memory != nullptr)
	{
		void *content = GlobalLock(memory);
		if (content != nullptr)
		{
			std::memcpy(content, value.c_str(), (value.size() + 1) * sizeof(wchar_t));
			GlobalUnlock(memory);
			copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
		}
		if (!copied)
			GlobalFree(memory);
	}
	CloseClipboard();
	return copied;
}

bool ReadClipboardText(HWND owner, std::wstring *value)
{
	if (value == nullptr)
		return false;
	value->clear();
	if (!OpenClipboard(owner))
		return false;
	const HANDLE data = GetClipboardData(CF_UNICODETEXT);
	if (data != nullptr)
	{
		const SIZE_T bytes = GlobalSize(data);
		const std::size_t scanLimit = (std::min<std::size_t>)(
			static_cast<std::size_t>(bytes / sizeof(wchar_t)),
			MAXIMUM_CLIPBOARD_TEXT_CHARACTERS + 1);
		if (scanLimit != 0)
		{
			const auto *text = static_cast<const wchar_t *>(GlobalLock(data));
			if (text != nullptr)
			{
				const std::size_t length = wcsnlen(text, scanLimit);
				if (length < scanLimit)
					value->assign(text, length);
				GlobalUnlock(data);
			}
		}
	}
	CloseClipboard();
	return !value->empty();
}

std::wstring FormatDeviceCode(const std::wstring &code)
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

std::wstring NormalizeDeviceCode(const std::wstring &code)
{
	std::wstring normalized;
	for (wchar_t character : code)
	{
		if (character == L'-' || character == L' ')
			continue;
		if (character >= L'a' && character <= L'f')
			character = static_cast<wchar_t>(character - L'a' + L'A');
		normalized += character;
	}
	return normalized;
}

class RDSDesktopWindow
{
public:
	explicit RDSDesktopWindow(HINSTANCE instance);
	~RDSDesktopWindow();
	int run();

private:
	using RDSHostWindow = RDSRoleWindow<remote::RDSServerSessionController>;
	using RDSClientWindow = RDSRoleWindow<remote::RDSClientSessionController>;

	RDSDesktopWindow(const RDSDesktopWindow &) = delete;
	RDSDesktopWindow &operator=(const RDSDesktopWindow &) = delete;

	static INT_PTR CALLBACK dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter);
	INT_PTR handleMessage(UINT message, WPARAM word, LPARAM parameter);
	void initializeControls();
	void initializeAppearance();
	void updateSystemAppearance();
	void paintBackground(HDC context) const;
	INT_PTR colorLabel(HDC context, HWND control) const;
	void drawButton(const DRAWITEMSTRUCT &item) const;
	void handleCommand(WORD control, WORD notification);
	void updateControls();
	void setText(int control, UINT resource) const;
	void showError(UINT resource) const;
	bool confirm(UINT resource) const;
	void editSettings();
	void showLocalTools();
	HRESULT withLocalConsent(const std::function<HRESULT()> &action);
	void startSystemImageBackup();
	void updateSystemImageBackup();
	void restartElevated();
	void changeMode();
	void changePassword();
	void copyAccessDetails();
	void pasteAccessDetails();
	void togglePasswordVisibility();
	void toggleTargetPasswordVisibility();
	void setFileMode(bool fileMode);
	void stopHost();
	void startHost();
	void connectToDevice();
	void editDeviceActivity();
	void updateDeviceActivity();
	bool ensureRelay();
	bool hostOpen() const;
	bool clientOpen() const;
	bool temporaryExpired() const;
	bool localPasswordAvailable() const;

	HINSTANCE m_instance;
	HWND m_dialog;
	RDSRelaySettings m_settings;
	std::unique_ptr<RDSHostWindow> m_host;
	std::unique_ptr<RDSClientWindow> m_client;
	remote::RDSDesktopActivity m_activity;
	std::wstring m_localCode;
	std::wstring m_localPassword;
	ULONGLONG m_temporaryIssueTime;
	bool m_persistent;
	bool m_passwordVisible;
	bool m_targetPasswordVisible;
	bool m_fileMode;
	bool m_isElevated;
	bool m_receiveEnabled;
	bool m_localConsentPending = false;
	std::future<RDSSystemImageLaunch> m_systemImageLaunch;
	RDSSystemImageLaunch m_systemImage;
	bool m_relayPinApplied;
	bool m_hostStartFailed;
	HBRUSH m_canvasBrush;
	HBRUSH m_sidebarBrush;
	HFONT m_headingFont;
	HFONT m_sectionFont;
	HFONT m_codeFont;
	HFONT m_captionFont;
	bool m_highContrast;
	bool m_localOnline;
	ULONGLONG m_accessCopiedUntil;
};

RDSDesktopWindow::RDSDesktopWindow(HINSTANCE instance)
	: m_instance(instance)
	, m_dialog(nullptr)
	, m_settings()
	, m_host()
	, m_client()
	, m_activity()
	, m_localCode()
	, m_localPassword()
	, m_temporaryIssueTime(0)
	, m_persistent(false)
	, m_passwordVisible(false)
	, m_targetPasswordVisible(false)
	, m_fileMode(false)
	, m_isElevated(false)
	, m_receiveEnabled(true)
	, m_relayPinApplied(false)
	, m_hostStartFailed(false)
	, m_canvasBrush(nullptr)
	, m_sidebarBrush(nullptr)
	, m_headingFont(nullptr)
	, m_sectionFont(nullptr)
	, m_codeFont(nullptr)
	, m_captionFont(nullptr)
	, m_highContrast(false)
	, m_localOnline(false)
	, m_accessCopiedUntil(0)
{
}

RDSDesktopWindow::~RDSDesktopWindow()
{
	ClearSecret(&m_localPassword);
	for (HFONT font : {m_headingFont, m_sectionFont, m_codeFont, m_captionFont})
	{
		if (font != nullptr)
			DeleteObject(font);
	}
	if (m_canvasBrush != nullptr)
		DeleteObject(m_canvasBrush);
	if (m_sidebarBrush != nullptr)
		DeleteObject(m_sidebarBrush);
}

int RDSDesktopWindow::run()
{
	const INT_PTR result = DialogBoxParamW(m_instance, MAKEINTRESOURCEW(IDD_REMOTE_DESKTOP),
		nullptr, &RDSDesktopWindow::dialogProcedure, reinterpret_cast<LPARAM>(this));
	return result == -1 ? static_cast<int>(GetLastError()) : ERROR_SUCCESS;
}

INT_PTR CALLBACK RDSDesktopWindow::dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_INITDIALOG)
	{
		auto *window = reinterpret_cast<RDSDesktopWindow *>(parameter);
		SetWindowLongPtrW(dialog, DWLP_USER, parameter);
		SetPropW(dialog, L"RDSDesktopMainWindow", reinterpret_cast<HANDLE>(1));
		window->m_dialog = dialog;
		window->initializeControls();
		SendMessageW(dialog, DM_SETDEFID, IDC_CONNECT_REMOTE, 0);
		SetFocus(GetDlgItem(dialog, IDC_TARGET_CODE));
		return FALSE;
	}
	auto *window = reinterpret_cast<RDSDesktopWindow *>(GetWindowLongPtrW(dialog, DWLP_USER));
	return window == nullptr ? FALSE : window->handleMessage(message, word, parameter);
}

INT_PTR RDSDesktopWindow::handleMessage(UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_SETTINGCHANGE || message == WM_SYSCOLORCHANGE)
		updateSystemAppearance();
	if (!m_highContrast && m_canvasBrush != nullptr)
	{
		if (message == WM_CTLCOLORDLG)
			return reinterpret_cast<INT_PTR>(m_canvasBrush);
		if (message == WM_CTLCOLORSTATIC)
			return colorLabel(reinterpret_cast<HDC>(word), reinterpret_cast<HWND>(parameter));
		if (message == WM_PAINT)
		{
			PAINTSTRUCT paint{};
			const HDC context = BeginPaint(m_dialog, &paint);
			paintBackground(context);
			EndPaint(m_dialog, &paint);
			return TRUE;
		}
		if (message == WM_PRINTCLIENT)
		{
			paintBackground(reinterpret_cast<HDC>(word));
			return TRUE;
		}
	}
	if (message == WM_DRAWITEM)
	{
		const auto *item = reinterpret_cast<const DRAWITEMSTRUCT *>(parameter);
		if (item->CtlType == ODT_BUTTON)
		{
			drawButton(*item);
			return TRUE;
		}
	}
	if (message == WM_COMMAND && LOWORD(word) != IDCANCEL)
	{
		if (!m_localConsentPending)
			handleCommand(LOWORD(word), HIWORD(word));
		return TRUE;
	}
	if (message == WM_TIMER && word == UI_TIMER)
	{
		updateControls();
		updateSystemImageBackup();
		return TRUE;
	}
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(word) == IDCANCEL))
	{
		if (m_localConsentPending || (m_host && m_host->window.isDispatching())
			|| (m_client && m_client->window.isDispatching()))
		{
			MessageBeep(MB_ICONWARNING);
			return TRUE;
		}
		KillTimer(m_dialog, UI_TIMER);
		if (clientOpen())
			m_client->window.close();
		updateDeviceActivity();
		stopHost();
		RemovePropW(m_dialog, L"RDSDesktopMainWindow");
		EndDialog(m_dialog, IDCANCEL);
		return TRUE;
	}
	return FALSE;
}

void RDSDesktopWindow::initializeControls()
{
	initializeAppearance();
	m_activity.init(SETTINGS_PATH);
	LoadRelaySettings(&m_settings);
	m_relayPinApplied = ApplyRelayPin(m_settings.pin);
	const std::wstring temporary = LoadText(m_instance, IDS_TEMPORARY);
	const std::wstring persistent = LoadText(m_instance, IDS_PERSISTENT);
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(temporary.c_str()));
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(persistent.c_str()));
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, 0, 0);
	SendDlgItemMessageW(m_dialog, IDC_TARGET_CODE, EM_SETLIMITTEXT, MAX_DEVICE_ENTRY_LENGTH, 0);
	SendDlgItemMessageW(m_dialog, IDC_TARGET_PASSWORD, EM_SETLIMITTEXT, MAX_DEVICE_ENTRY_LENGTH, 0);
	bool elevated = false;
	if (remote::QueryProcessElevation(&elevated) == ERROR_SUCCESS)
		m_isElevated = elevated;
	setFileMode(false);
	if (remote::LoadLocalDeviceCode(&m_localCode) != ERROR_SUCCESS)
		m_localCode.clear();
	else
		m_localCode = NormalizeDeviceCode(m_localCode);
	DWORD longTerm = 0;
	DWORD length = sizeof(longTerm);
	m_persistent = RegGetValueW(HKEY_CURRENT_USER, SETTINGS_PATH, LONG_PASSWORD_SETTING,
		RRF_RT_REG_DWORD, nullptr, &longTerm, &length) == ERROR_SUCCESS && longTerm == 1;
	DWORD paused = 0;
	length = sizeof(paused);
	if (RegGetValueW(HKEY_CURRENT_USER, SETTINGS_PATH, RECEPTION_PAUSED_SETTING,
		RRF_RT_REG_DWORD, nullptr, &paused, &length) == ERROR_SUCCESS)
		m_receiveEnabled = paused == 0;
	if (m_persistent)
	{
		if (remote::LoadPersistentDevicePassword(&m_localPassword) != ERROR_SUCCESS)
		{
			m_persistent = false;
			showError(IDS_LOAD_PASSWORD_FAILED);
		}
	}
	if (!m_persistent && remote::GenerateDeviceAccessPassword(false, &m_localPassword) != ERROR_SUCCESS)
		ClearSecret(&m_localPassword);
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, m_persistent ? 1 : 0, 0);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_CODE, FormatDeviceCode(m_localCode).c_str());
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, remote::FormatDeviceAccessPassword(m_localPassword).c_str());
	setText(IDC_TARGET_STATUS, IDS_TARGET_IDLE);
	startHost();
	updateControls();
	SetTimer(m_dialog, UI_TIMER, UI_TIMER_INTERVAL_MS, nullptr);
}

void RDSDesktopWindow::initializeAppearance()
{
	m_canvasBrush = CreateSolidBrush(DESKTOP_BACKGROUND);
	m_sidebarBrush = CreateSolidBrush(DESKTOP_SIDEBAR);
	updateSystemAppearance();
	const HDC context = GetDC(m_dialog);
	if (context == nullptr)
		return;
	const int dpi = GetDeviceCaps(context, LOGPIXELSY);
	ReleaseDC(m_dialog, context);
	m_headingFont = CreateDesktopFont(12, dpi, FW_BOLD);
	m_sectionFont = CreateDesktopFont(11, dpi, FW_SEMIBOLD);
	m_codeFont = CreateDesktopFont(13, dpi, FW_SEMIBOLD, L"Consolas");
	m_captionFont = CreateDesktopFont(8, dpi, FW_NORMAL);
	const auto setFont = [this](int control, HFONT font)
	{
		if (font != nullptr)
			SendDlgItemMessageW(m_dialog, control, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
	};
	setFont(IDC_DESKTOP_HEADING, m_headingFont);
	setFont(IDC_LOCAL_HEADING, m_sectionFont);
	setFont(IDC_TARGET_HEADING, m_sectionFont);
	setFont(IDC_LOCAL_CODE, m_codeFont);
	setFont(IDC_LOCAL_PASSWORD, m_codeFont);
	setFont(IDC_TARGET_CODE, m_codeFont);
	setFont(IDC_TARGET_PASSWORD, m_codeFont);
	const int fieldInset = MulDiv(9, dpi, 96);
	for (int control : {IDC_LOCAL_CODE, IDC_LOCAL_PASSWORD, IDC_TARGET_CODE, IDC_TARGET_PASSWORD})
		SendDlgItemMessageW(m_dialog, control, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(fieldInset, fieldInset));
}

void RDSDesktopWindow::updateSystemAppearance()
{
	HIGHCONTRASTW settings{};
	settings.cbSize = sizeof(settings);
	m_highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, settings.cbSize, &settings, 0)
		&& (settings.dwFlags & HCF_HIGHCONTRASTON) != 0;
	RedrawWindow(m_dialog, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void RDSDesktopWindow::paintBackground(HDC context) const
{
	RECT client{};
	GetClientRect(m_dialog, &client);
	FillRect(context, &client, m_canvasBrush);

	const HGDIOBJ previousBrush = SelectObject(context, GetStockObject(DC_BRUSH));
	const HGDIOBJ previousPen = SelectObject(context, GetStockObject(DC_PEN));

	// Left dark navigation sidebar (ToDesk / Sunlogin / UU style)
	RECT sidebar{0, 0, 118, 316};
	MapDialogRect(m_dialog, &sidebar);
	sidebar.bottom = client.bottom;
	SetDCBrushColor(context, DESKTOP_SIDEBAR);
	SetDCPenColor(context, DESKTOP_SIDEBAR);
	Rectangle(context, sidebar.left, sidebar.top, sidebar.right, sidebar.bottom);

	// Brand mark icon badge inside sidebar header
	RECT badge{14, 14, 34, 34};
	RECT badgeRadius{0, 0, 5, 5};
	MapDialogRect(m_dialog, &badge);
	MapDialogRect(m_dialog, &badgeRadius);
	SetDCBrushColor(context, DESKTOP_CONNECT);
	SetDCPenColor(context, DESKTOP_CONNECT);
	RoundRect(context, badge.left, badge.top, badge.right, badge.bottom, badgeRadius.right, badgeRadius.bottom);
	RECT innerScreen = badge;
	InflateRect(&innerScreen, -(badge.right - badge.left) / 4, -(badge.bottom - badge.top) / 4);
	SetDCBrushColor(context, DESKTOP_CONNECT);
	SetDCPenColor(context, RGB(255, 255, 255));
	Rectangle(context, innerScreen.left, innerScreen.top, innerScreen.right, innerScreen.bottom);

	// Sidebar brand subtitle
	RECT subtitleRect{40, 27, 112, 39};
	MapDialogRect(m_dialog, &subtitleRect);
	const HGDIOBJ oldFont = m_captionFont != nullptr ? SelectObject(context, m_captionFont) : nullptr;
	SetBkMode(context, TRANSPARENT);
	SetTextColor(context, DESKTOP_SIDEBAR_MUTED);
	DrawTextW(context, L"安全跨网远控", -1, &subtitleRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

	// Sidebar header divider
	RECT sideDivider{10, 46, 108, 47};
	MapDialogRect(m_dialog, &sideDivider);
	SetDCPenColor(context, DESKTOP_SIDEBAR_DIVIDER);
	MoveToEx(context, sideDivider.left, sideDivider.top, nullptr);
	LineTo(context, sideDivider.right, sideDivider.top);

	// Sidebar bottom host status capsule
	RECT capsule{10, 204, 108, 307};
	RECT capsuleRadius{0, 0, 6, 6};
	MapDialogRect(m_dialog, &capsule);
	MapDialogRect(m_dialog, &capsuleRadius);
	SetDCBrushColor(context, DESKTOP_SIDEBAR_CARD);
	SetDCPenColor(context, DESKTOP_SIDEBAR_DIVIDER);
	RoundRect(context, capsule.left, capsule.top, capsule.right, capsule.bottom, capsuleRadius.right, capsuleRadius.bottom);

	RECT sideDot{18, 214, 24, 220};
	MapDialogRect(m_dialog, &sideDot);
	const int sideDotSize = (std::min)(sideDot.right - sideDot.left, sideDot.bottom - sideDot.top);
	const COLORREF dotColor = m_localOnline ? DESKTOP_ONLINE : DESKTOP_OFFLINE_DOT;
	SetDCBrushColor(context, dotColor);
	SetDCPenColor(context, dotColor);
	Ellipse(context, sideDot.left, sideDot.top, sideDot.left + sideDotSize, sideDot.top + sideDotSize);

	RECT capsuleTitle{28, 211, 104, 223};
	RECT capsuleSub{18, 224, 104, 236};
	MapDialogRect(m_dialog, &capsuleTitle);
	MapDialogRect(m_dialog, &capsuleSub);
	SetTextColor(context, DESKTOP_SIDEBAR_TEXT);
	DrawTextW(context, m_localOnline ? L"本机已上线" : L"本机未上线", -1,
		&capsuleTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	SetTextColor(context, DESKTOP_SIDEBAR_MUTED);
	DrawTextW(context, m_isElevated ? L"权限：管理员模式" : L"权限：标准用户", -1,
		&capsuleSub, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	if (oldFont != nullptr)
		SelectObject(context, oldFont);

	// Right workspace status dot beside IDC_LOCAL_STATUS
	RECT topDot{136, 17, 143, 24};
	MapDialogRect(m_dialog, &topDot);
	const int topDotSize = (std::min)(topDot.right - topDot.left, topDot.bottom - topDot.top);
	SetDCBrushColor(context, dotColor);
	SetDCPenColor(context, dotColor);
	Ellipse(context, topDot.left, topDot.top, topDot.left + topDotSize, topDot.top + topDotSize);

	// Two spacious elevated white cards stacked vertically
	std::array<RECT, 2> cards{{{134, 42, 574, 162}, {134, 174, 574, 304}}};
	std::array<COLORREF, 2> accents{DESKTOP_ACTION, DESKTOP_CONNECT};
	RECT corners{0, 0, 8, 8};
	RECT accentWidth{0, 0, 3, 0};
	MapDialogRect(m_dialog, &corners);
	MapDialogRect(m_dialog, &accentWidth);
	for (std::size_t index = 0; index < cards.size(); ++index)
	{
		RECT card = cards[index];
		MapDialogRect(m_dialog, &card);
		RECT shadow = card;
		OffsetRect(&shadow, 0, 2);
		SetDCBrushColor(context, DESKTOP_CARD_SHADOW);
		SetDCPenColor(context, DESKTOP_CARD_SHADOW);
		RoundRect(context, shadow.left, shadow.top, shadow.right, shadow.bottom, corners.right, corners.bottom);

		SetDCBrushColor(context, RGB(255, 255, 255));
		SetDCPenColor(context, DESKTOP_BORDER);
		RoundRect(context, card.left, card.top, card.right, card.bottom, corners.right, corners.bottom);

		RECT bar{card.left + 1, card.top + corners.bottom, card.left + 1 + accentWidth.right, card.bottom - corners.bottom};
		SetDCBrushColor(context, accents[index]);
		SetDCPenColor(context, accents[index]);
		Rectangle(context, bar.left, bar.top, bar.right, bar.bottom);
	}

	SelectObject(context, previousPen);
	SelectObject(context, previousBrush);
}

INT_PTR RDSDesktopWindow::colorLabel(HDC context, HWND control) const
{
	const int id = GetDlgCtrlID(control);
	if (id == IDC_DESKTOP_HEADING)
	{
		SetTextColor(context, RGB(255, 255, 255));
		SetBkColor(context, DESKTOP_SIDEBAR);
		return reinterpret_cast<INT_PTR>(m_sidebarBrush);
	}
	const bool onCanvas = id == IDC_LOCAL_STATUS || id == IDC_RELAY_STATUS;
	const bool heading = id == IDC_LOCAL_HEADING || id == IDC_TARGET_HEADING;
	const bool credential = id == IDC_LOCAL_CODE || id == IDC_LOCAL_PASSWORD;
	COLORREF textColor = heading || credential ? DESKTOP_TEXT : DESKTOP_SECONDARY_TEXT;
	if (id == IDC_LOCAL_STATUS && m_localOnline)
		textColor = DESKTOP_ONLINE;
	SetTextColor(context, textColor);
	SetBkColor(context, onCanvas ? DESKTOP_BACKGROUND : RGB(255, 255, 255));
	return reinterpret_cast<INT_PTR>(onCanvas ? m_canvasBrush : GetStockObject(WHITE_BRUSH));
}

void RDSDesktopWindow::drawButton(const DRAWITEMSTRUCT &item) const
{
	const bool disabled = (item.itemState & ODS_DISABLED) != 0;
	const bool pressed = (item.itemState & ODS_SELECTED) != 0;
	const bool isNavActive = item.CtlID == IDC_NAV_REMOTE;
	const bool isSidebarNav = isNavActive || item.CtlID == IDC_DESKTOP_ACTIVITY
		|| item.CtlID == IDC_OPEN_HISTORY_MAIN || item.CtlID == IDC_LINUX_ACCESS
		|| item.CtlID == IDC_RELAY_SETTINGS || item.CtlID == IDC_LOCAL_TOOLS;
	const bool isSidebarCapsule = item.CtlID == IDC_RECEIVE_REMOTE || item.CtlID == IDC_OPEN_HOST
		|| item.CtlID == IDC_REVOKE_CONTROL;
	const bool isModeButton = item.CtlID == IDC_MODE_DESKTOP || item.CtlID == IDC_MODE_FILES;
	const bool isModeActive = (item.CtlID == IDC_MODE_DESKTOP && !m_fileMode)
		|| (item.CtlID == IDC_MODE_FILES && m_fileMode);
	const bool copyPrimary = item.CtlID == IDC_COPY_ACCESS;
	const bool connectPrimary = item.CtlID == IDC_CONNECT_REMOTE;
	const bool dangerButton = item.CtlID == IDC_REVOKE_CONTROL;

	COLORREF background = disabled ? RGB(241, 245, 249) : (pressed ? RGB(226, 232, 240) : RGB(255, 255, 255));
	COLORREF ink = disabled ? RGB(148, 163, 184) : DESKTOP_TEXT;
	COLORREF border = DESKTOP_BORDER;

	if (isSidebarNav)
	{
		background = isNavActive ? DESKTOP_SIDEBAR_ACTIVE : (pressed ? DESKTOP_SIDEBAR_CARD : DESKTOP_SIDEBAR);
		ink = isNavActive ? RGB(255, 255, 255) : DESKTOP_SIDEBAR_TEXT;
		border = background;
	}
	else if (isSidebarCapsule)
	{
		if (dangerButton && !disabled)
		{
			background = pressed ? RGB(153, 27, 27) : RGB(185, 28, 28);
			ink = RGB(255, 255, 255);
			border = background;
		}
		else
		{
			background = disabled ? RGB(43, 55, 74) : (pressed ? RGB(64, 82, 108) : RGB(51, 65, 85));
			ink = disabled ? DESKTOP_SIDEBAR_MUTED : DESKTOP_SIDEBAR_TEXT;
			border = RGB(71, 85, 105);
		}
	}
	else if (isModeButton)
	{
		background = isModeActive ? DESKTOP_MODE_ACTIVE_BG : (pressed ? RGB(241, 245, 249) : RGB(255, 255, 255));
		ink = isModeActive ? DESKTOP_CONNECT : DESKTOP_SECONDARY_TEXT;
		border = isModeActive ? DESKTOP_CONNECT : DESKTOP_BORDER;
	}
	else if (copyPrimary)
	{
		background = disabled ? RGB(226, 232, 240) : (pressed ? DESKTOP_ACTION_PRESSED : DESKTOP_ACTION);
		ink = disabled ? DESKTOP_SECONDARY_TEXT : RGB(255, 255, 255);
		border = background;
	}
	else if (connectPrimary)
	{
		background = disabled ? RGB(226, 232, 240) : (pressed ? DESKTOP_CONNECT_PRESSED : DESKTOP_CONNECT);
		ink = disabled ? DESKTOP_SECONDARY_TEXT : RGB(255, 255, 255);
		border = background;
	}
	if (m_highContrast)
	{
		background = GetSysColor(pressed || isModeActive || isNavActive ? COLOR_HIGHLIGHT : COLOR_BTNFACE);
		ink = GetSysColor(disabled ? COLOR_GRAYTEXT : (pressed || isModeActive || isNavActive ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
		border = GetSysColor(COLOR_BTNTEXT);
	}

	const HDC context = item.hDC;
	const int saved = SaveDC(context);
	const RECT &bounds = item.rcItem;
	HBRUSH outerBrush = GetSysColorBrush(COLOR_BTNFACE);
	if (!m_highContrast)
	{
		if (isSidebarNav)
			outerBrush = m_sidebarBrush;
		else if (isSidebarCapsule)
			outerBrush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
		else
			outerBrush = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
	}
	if (isSidebarCapsule && !m_highContrast)
	{
		SetDCBrushColor(context, DESKTOP_SIDEBAR_CARD);
		FillRect(context, &bounds, outerBrush);
	}
	else if (outerBrush != nullptr)
	{
		FillRect(context, &bounds, outerBrush);
	}

	SelectObject(context, GetStockObject(DC_BRUSH));
	SelectObject(context, GetStockObject(DC_PEN));
	SetDCBrushColor(context, background);
	SetDCPenColor(context, border);
	RECT corners{0, 0, 5, 5};
	MapDialogRect(m_dialog, &corners);
	RoundRect(context, bounds.left, bounds.top, bounds.right, bounds.bottom, corners.right, corners.bottom);

	if (isNavActive && !m_highContrast)
	{
		RECT indicator{bounds.left, bounds.top + 4, bounds.left + 4, bounds.bottom - 4};
		SetDCBrushColor(context, DESKTOP_CONNECT);
		SetDCPenColor(context, DESKTOP_CONNECT);
		Rectangle(context, indicator.left, indicator.top, indicator.right, indicator.bottom);
	}

	std::array<wchar_t, 128> label{};
	GetWindowTextW(item.hwndItem, label.data(), static_cast<int>(label.size()));
	const auto font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
	if (font != nullptr)
		SelectObject(context, font);
	SetBkMode(context, TRANSPARENT);
	SetTextColor(context, ink);
	RECT textBounds = bounds;
	if (isSidebarNav)
	{
		textBounds.left += MulDiv(14, 96, 96);
		DrawTextW(context, label.data(), -1, &textBounds, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	}
	else
	{
		DrawTextW(context, label.data(), -1, &textBounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	}
	if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0)
	{
		RECT focusBounds = bounds;
		InflateRect(&focusBounds, -4, -4);
		DrawFocusRect(context, &focusBounds);
	}
	if (saved != 0)
		RestoreDC(context, saved);
}

void RDSDesktopWindow::handleCommand(WORD control, WORD notification)
{
	switch (control)
	{
	case IDC_NAV_REMOTE:
		SetFocus(GetDlgItem(m_dialog, IDC_TARGET_CODE));
		break;
	case IDC_OPEN_HISTORY_MAIN:
		remote::ShowFileTransferHistory(m_dialog, m_instance);
		break;
	case IDC_RELAY_SETTINGS:
		editSettings();
		break;
	case IDC_DESKTOP_ACTIVITY:
		editDeviceActivity();
		break;
	case IDC_LINUX_ACCESS:
		remote::ShowLinuxAccessDialog(m_dialog, m_instance);
		break;
	case IDC_LOCAL_TOOLS:
		showLocalTools();
		return;
	case IDC_PASSWORD_MODE:
		if (notification == CBN_SELCHANGE)
			changeMode();
		break;
	case IDC_CHANGE_PASSWORD:
		changePassword();
		break;
	case IDC_SHOW_PASSWORD:
		if (localPasswordAvailable())
			togglePasswordVisibility();
		break;
	case IDC_SHOW_TARGET_PASSWORD:
		toggleTargetPasswordVisibility();
		break;
	case IDC_PASTE_ACCESS:
		pasteAccessDetails();
		break;
	case IDC_MODE_DESKTOP:
		setFileMode(false);
		break;
	case IDC_MODE_FILES:
		setFileMode(true);
		break;
	case IDC_COPY_CODE:
		if (!CopyText(m_dialog, m_localCode))
			showError(IDS_REVEAL_CREDENTIAL_FAILED);
		break;
	case IDC_COPY_PASSWORD:
		if (localPasswordAvailable() && !CopyText(m_dialog, m_localPassword))
			showError(IDS_REVEAL_CREDENTIAL_FAILED);
		break;
	case IDC_COPY_ACCESS:
		copyAccessDetails();
		break;
	case IDC_RECEIVE_REMOTE:
	{
		if (m_host && m_host->window.isDispatching())
		{
			MessageBeep(MB_ICONWARNING);
			break;
		}
		const bool receive = !hostOpen() || !m_host->window.isConnectionActive();
		const DWORD paused = receive ? 0 : 1;
		if (RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS_PATH, RECEPTION_PAUSED_SETTING, REG_DWORD,
			&paused, sizeof(paused)) != ERROR_SUCCESS)
		{
			showError(IDS_RECEIVE_SETTING_FAILED);
			break;
		}
		m_receiveEnabled = receive;
		stopHost();
		startHost();
		break;
	}
	case IDC_OPEN_HOST:
		if (hostOpen())
			m_host->window.show();
		break;
	case IDC_REVOKE_CONTROL:
		if (hostOpen())
			m_host->window.revokeControl();
		break;
	case IDOK:
	case IDC_CONNECT_REMOTE:
		connectToDevice();
		break;
	case IDC_OPEN_CLIENT:
		if (clientOpen())
			m_client->window.show();
		break;
	default:
		break;
	}
	updateControls();
}

void RDSDesktopWindow::updateControls()
{
	updateDeviceActivity();
	const bool expired = temporaryExpired();
	if (!m_localConsentPending && !m_persistent && expired && hostOpen() && m_host->window.isConnectionActive()
		&& !m_host->controller.hasActiveSessions() && !m_host->window.isDispatching())
		stopHost();
	const bool hostIsOpen = hostOpen();
	const bool hostActive = hostIsOpen && m_host->window.isConnectionActive();
	const bool registered = hostIsOpen && m_host->window.isRegistered();
	const bool consumed = hostIsOpen && m_host->window.isTemporaryAccessConsumed();
	const bool clientIsOpen = clientOpen();
	const bool clientActive = clientIsOpen && m_client->window.isConnectionActive();
	const bool credentialsAvailable = !m_localCode.empty() && !m_localPassword.empty();
	const bool passwordAvailable = localPasswordAvailable();
	const bool online = hostActive && registered;
	if (m_localOnline != online)
	{
		m_localOnline = online;
		RECT statusDirty{10, 204, 108, 240};
		RECT topDotDirty{130, 10, 150, 32};
		MapDialogRect(m_dialog, &statusDirty);
		MapDialogRect(m_dialog, &topDotDirty);
		InvalidateRect(m_dialog, &statusDirty, TRUE);
		InvalidateRect(m_dialog, &topDotDirty, TRUE);
		InvalidateRect(GetDlgItem(m_dialog, IDC_LOCAL_STATUS), nullptr, TRUE);
	}
	EnableWindow(GetDlgItem(m_dialog, IDC_OPEN_HOST), hostIsOpen);
	EnableWindow(GetDlgItem(m_dialog, IDC_REVOKE_CONTROL), hostIsOpen && m_host->window.canRevokeControl());
	EnableWindow(GetDlgItem(m_dialog, IDC_RECEIVE_REMOTE),
		hostIsOpen || (credentialsAvailable && !m_settings.address.empty() && m_relayPinApplied));
	EnableWindow(GetDlgItem(m_dialog, IDC_SHOW_PASSWORD), passwordAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_COPY_PASSWORD), passwordAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_COPY_ACCESS), passwordAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_COPY_CODE), !m_localCode.empty());
	EnableWindow(GetDlgItem(m_dialog, IDC_OPEN_CLIENT), clientIsOpen);

	if (!passwordAvailable && m_passwordVisible)
		togglePasswordVisibility();
	setText(IDC_RELAY_STATUS, m_settings.address.empty() ? IDS_RELAY_UNSET : IDS_RELAY_CONFIGURED);
	setText(IDC_RECEIVE_REMOTE, hostActive ? IDS_RECEIVE_STOP
		: (hostIsOpen ? IDS_RECEIVE_RESTART : IDS_RECEIVE_START));
	setText(IDC_SHOW_PASSWORD, m_passwordVisible ? IDS_HIDE_PASSWORD : IDS_SHOW_PASSWORD);
	setText(IDC_SHOW_TARGET_PASSWORD, m_targetPasswordVisible ? IDS_HIDE_PASSWORD : IDS_SHOW_PASSWORD);
	setText(IDC_COPY_ACCESS, GetTickCount64() < m_accessCopiedUntil ? IDS_ACCESS_COPIED : IDS_COPY_ACCESS);
	setText(IDC_CONNECT_REMOTE, clientIsOpen ? IDS_RECONNECT_REMOTE : IDS_CONNECT_REMOTE);
	if (m_localCode.empty())
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_CODE_FAILED);
	else if (m_localPassword.empty())
		setText(IDC_LOCAL_STATUS, IDS_LOAD_PASSWORD_FAILED);
	else if (!m_relayPinApplied)
		setText(IDC_LOCAL_STATUS, IDS_RELAY_PIN_FAILED);
	else if (m_settings.address.empty())
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_NEEDS_RELAY);
	else if (m_receiveEnabled && m_hostStartFailed)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_WINDOW_FAILED);
	else if (!m_receiveEnabled)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_OFFLINE);
	else if (consumed)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_CONSUMED);
	else if (expired)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_EXPIRED);
	else if (!hostIsOpen)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_OFFLINE);
	else if (!hostActive)
	{
		const auto &issue = m_host->window.connectionIssue();
		if (!issue.empty())
		{
			if (ReadControl(m_dialog, IDC_LOCAL_STATUS) != issue)
				SetDlgItemTextW(m_dialog, IDC_LOCAL_STATUS, issue.c_str());
		}
		else
			setText(IDC_LOCAL_STATUS, IDS_LOCAL_ENDED);
	}
	else if (!registered)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_REGISTERING);
	else if (const unsigned int lockout = m_host->window.authLockoutRemainingSeconds(); lockout > 0)
	{
		const std::wstring locked = L"多次验证失败，已暂时锁定（剩余 " + std::to_wstring(lockout) + L" 秒）。";
		if (ReadControl(m_dialog, IDC_LOCAL_STATUS) != locked)
			SetDlgItemTextW(m_dialog, IDC_LOCAL_STATUS, locked.c_str());
	}
	else if (!m_persistent && m_temporaryIssueTime != 0)
	{
		const ULONGLONG elapsed = GetTickCount64() - m_temporaryIssueTime;
		const ULONGLONG remainingSec = elapsed < TEMPORARY_LIFETIME_MS ? (TEMPORARY_LIFETIME_MS - elapsed + 999) / 1000 : 0;
		const std::wstring countdown = L"已上线 · 临时验证码一次有效（剩余 "
			+ std::to_wstring(remainingSec / 60) + L" 分 "
			+ (remainingSec % 60 < 10 ? L"0" : L"") + std::to_wstring(remainingSec % 60) + L" 秒）";
		if (ReadControl(m_dialog, IDC_LOCAL_STATUS) != countdown)
			SetDlgItemTextW(m_dialog, IDC_LOCAL_STATUS, countdown.c_str());
	}
	else
		setText(IDC_LOCAL_STATUS, m_persistent ? IDS_LOCAL_ACTIVE : IDS_TEMPORARY_ONLINE);
	if (clientIsOpen && !m_client->window.connectionIssue().empty())
	{
		const auto &issue = m_client->window.connectionIssue();
		if (ReadControl(m_dialog, IDC_TARGET_STATUS) != issue)
			SetDlgItemTextW(m_dialog, IDC_TARGET_STATUS, issue.c_str());
	}
	else if (clientActive && m_client->window.hasAuthenticatedSession())
		setText(IDC_TARGET_STATUS, IDS_TARGET_CONNECTED);
	else
		setText(IDC_TARGET_STATUS, clientActive ? IDS_TARGET_STARTED : (clientIsOpen ? IDS_TARGET_ENDED : IDS_TARGET_IDLE));
}

void RDSDesktopWindow::setText(int control, UINT resource) const
{
	const std::wstring text = LoadText(m_instance, resource);
	if (ReadControl(m_dialog, control) != text)
		SetDlgItemTextW(m_dialog, control, text.c_str());
}

void RDSDesktopWindow::showError(UINT resource) const
{
	const std::wstring text = LoadText(m_instance, resource);
	const std::wstring title = LoadText(m_instance, IDS_CONFIRM_TITLE);
	MessageBoxW(m_dialog, text.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION);
}

bool RDSDesktopWindow::confirm(UINT resource) const
{
	const std::wstring text = LoadText(m_instance, resource);
	const std::wstring title = LoadText(m_instance, IDS_CONFIRM_TITLE);
	return MessageBoxW(m_dialog, text.c_str(), title.c_str(), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

HRESULT RDSDesktopWindow::withLocalConsent(const std::function<HRESULT()> &action)
{
	if (m_localConsentPending || (m_host && m_host->window.isDispatching()))
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	m_localConsentPending = true;
	const HRESULT result = hostOpen() ? m_host->controller.withRemoteInputPaused(action) : action();
	m_localConsentPending = false;
	return result;
}

void RDSDesktopWindow::showLocalTools()
{
	const HMENU menu = CreatePopupMenu();
	if (menu == nullptr)
		return;
	using remote::RDSLoginStartupTarget;
	constexpr auto target = RDSLoginStartupTarget::DesktopLoginStartupTarget;
	const bool startupEnabled = remote::IsLoginStartupEnabled(target);
	const auto startup = LoadText(m_instance, IDS_LOGIN_STARTUP);
	const auto elevate = LoadText(m_instance, IDS_ELEVATE);
	const auto debugger = remote::SessionUiText(m_instance, IDS_SESSION_VS_DEBUG_TITLE, L"Visual Studio 远程调试");
	const auto backup = remote::SessionUiText(m_instance, IDS_SESSION_BACKUP_STORAGE, L"备份接收目录…");
	const bool imageBusy = m_systemImageLaunch.valid() || m_systemImage.process != nullptr;
	const auto imageBackup = LoadText(m_instance, imageBusy ? IDS_SYSTEM_IMAGE_RUNNING : IDS_SYSTEM_IMAGE_BACKUP);
	AppendMenuW(menu, MF_STRING, 1, debugger.c_str());
	AppendMenuW(menu, MF_STRING | (m_isElevated ? MF_GRAYED : MF_ENABLED), 2, elevate.c_str());
	AppendMenuW(menu, MF_STRING | (startupEnabled ? MF_CHECKED : MF_UNCHECKED), 3, startup.c_str());
	AppendMenuW(menu, MF_STRING, 4, backup.c_str());
	AppendMenuW(menu, MF_STRING | (imageBusy ? MF_GRAYED : MF_ENABLED), 5, imageBackup.c_str());
	RECT button{};
	GetWindowRect(GetDlgItem(m_dialog, IDC_LOCAL_TOOLS), &button);
	const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, button.left, button.bottom, 0,
		m_dialog, nullptr);
	DestroyMenu(menu);
	switch (selected)
	{
	case 1:
	{
		const HRESULT result = withLocalConsent([this]()
		{
			return remote::StartVisualStudioRemoteDebugger(m_dialog);
		});
		if (FAILED(result))
		{
			UINT resource = IDS_SESSION_VS_DEBUG_FAILED;
			if (result == TRUST_E_SUBJECT_NOT_TRUSTED)
				resource = IDS_SESSION_VS_DEBUG_SIGNATURE;
			else if (result == remote::VS_DEBUGGER_REQUIRES_STANDARD_PRIVILEGES)
				resource = IDS_SESSION_VS_DEBUG_STANDARD_PRIVILEGES;
			const auto message = remote::SessionUiText(m_instance, resource, L"无法启动 Remote Debugger。");
			MessageBoxW(m_dialog, message.c_str(), debugger.c_str(), MB_OK | MB_ICONWARNING);
		}
		break;
	}
	case 2:
		restartElevated();
		break;
	case 3:
	{
		const HRESULT result = withLocalConsent([this, startupEnabled]()
		{
			if (!confirm(startupEnabled ? IDS_LOGIN_STARTUP_DISABLE_CONFIRM : IDS_LOGIN_STARTUP_ENABLE_CONFIRM))
				return S_FALSE;
			return remote::SetLoginStartupEnabled(remote::RDSLoginStartupTarget::DesktopLoginStartupTarget,
				!startupEnabled);
		});
		if (FAILED(result))
			showError(result == HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE)
				? IDS_LOGIN_STARTUP_PATH_TOO_LONG : IDS_LOGIN_STARTUP_FAILED);
		break;
	}
	case 4:
	{
		const HRESULT result = withLocalConsent([this, &backup]()
		{
			std::wstring directory;
			return remote::ChooseFileSystemFolder(m_dialog, backup.c_str(), &directory)
				? remote::SaveBackupStorageDirectory(directory) : S_FALSE;
		});
		if (FAILED(result))
			showError(IDS_SESSION_BACKUP_STORAGE_FAILED);
		break;
	}
	case 5:
		startSystemImageBackup();
		break;
	default:
		break;
	}
}

void RDSDesktopWindow::startSystemImageBackup()
{
	if (m_systemImageLaunch.valid() || m_systemImage.process != nullptr)
		return;
	if (!m_isElevated)
	{
		showError(IDS_SYSTEM_IMAGE_ADMIN);
		return;
	}

	const auto title = LoadText(m_instance, IDS_SYSTEM_IMAGE_BACKUP);
	std::wstring destination;
	const HRESULT confirmed = withLocalConsent([&]()
	{
		std::wstring selected;
		if (!remote::ChooseFileSystemFolder(m_dialog, title.c_str(), &selected))
			return S_FALSE;
		const HRESULT resolved = remote::ResolveSystemImageStorage(selected, &destination);
		if (FAILED(resolved))
			return resolved;
		const auto prompt = LoadText(m_instance, IDS_SYSTEM_IMAGE_CONFIRM) + L"\n\n" + destination;
		return MessageBoxW(m_dialog, prompt.c_str(), title.c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES
			? S_OK : S_FALSE;
	});
	if (confirmed != S_OK)
	{
		if (FAILED(confirmed))
			showError(IDS_SYSTEM_IMAGE_TARGET);
		return;
	}

	try
	{
		std::packaged_task<RDSSystemImageLaunch()> launch([destination = std::move(destination)]()
		{
			RDSSystemImageLaunch image;
			try
			{
				HANDLE process = nullptr;
				image.result = remote::StartSystemImageBackup(destination, &process, &image.target);
				image.process.reset(process);
			}
			catch (const std::bad_alloc &)
			{
				image.result = E_OUTOFMEMORY;
			}
			return image;
		});
		auto pending = launch.get_future();
		std::thread(std::move(launch)).detach();
		m_systemImageLaunch = std::move(pending);
	}
	catch (const std::system_error &)
	{
		showError(IDS_SYSTEM_IMAGE_FAILED);
	}
}

void RDSDesktopWindow::updateSystemImageBackup()
{
	if (m_localConsentPending || (m_host && m_host->window.isDispatching())
		|| (m_client && m_client->window.isDispatching()))
		return;
	if (m_systemImageLaunch.valid() && m_systemImageLaunch.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		m_systemImage = m_systemImageLaunch.get();
		if (FAILED(m_systemImage.result))
		{
			showError(m_systemImage.result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
				? IDS_SYSTEM_IMAGE_UNAVAILABLE : IDS_SYSTEM_IMAGE_FAILED);
		}
	}
	if (m_systemImage.process != nullptr && WaitForSingleObject(m_systemImage.process.get(), 0) == WAIT_OBJECT_0)
	{
		DWORD exitCode = 1;
		GetExitCodeProcess(m_systemImage.process.get(), &exitCode);
		m_systemImage.process.reset();
		const auto title = LoadText(m_instance, IDS_SYSTEM_IMAGE_BACKUP);
		const auto message = LoadText(m_instance, exitCode == 0 ? IDS_SYSTEM_IMAGE_COMPLETED : IDS_SYSTEM_IMAGE_FAILED)
			+ L"\n\n" + m_systemImage.target;
		MessageBoxW(m_dialog, message.c_str(), title.c_str(), MB_OK | (exitCode == 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
	}
}

void RDSDesktopWindow::restartElevated()
{
	if (m_isElevated || (m_client && m_client->window.isDispatching()))
		return;

	std::array<wchar_t, 32768> executable{};
	const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
	if (length == 0 || length >= executable.size())
	{
		showError(IDS_ELEVATE_FAILED);
		return;
	}
	const HRESULT confirmed = withLocalConsent([this]()
	{
		if (!confirm(IDS_ELEVATE_CONFIRM))
			return S_FALSE;
		if (clientOpen())
			m_client->window.close();
		updateDeviceActivity();
		stopHost();
		return S_OK;
	});
	if (confirmed != S_OK)
	{
		if (FAILED(confirmed))
			showError(IDS_ELEVATE_FAILED);
		return;
	}
	SHELLEXECUTEINFOW execution{};
	execution.cbSize = sizeof(execution);
	execution.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	execution.hwnd = m_dialog;
	execution.lpVerb = L"runas";
	execution.lpFile = executable.data();
	execution.lpParameters = ELEVATED_RESTART_ARGUMENT;
	execution.nShow = SW_SHOWNORMAL;
	if (!ShellExecuteExW(&execution))
	{
		const DWORD error = GetLastError();
		startHost();
		updateControls();
		if (error != ERROR_CANCELLED)
			showError(IDS_ELEVATE_FAILED);
		return;
	}
	SendMessageW(m_dialog, WM_CLOSE, 0, 0);
}

void RDSDesktopWindow::editSettings()
{
	if ((m_host && m_host->window.isDispatching())
		|| (m_client && m_client->window.isDispatching()))
	{
		MessageBeep(MB_ICONWARNING);
		return;
	}
	RDSSettingsDialog dialog(m_instance, m_settings);
	if (DialogBoxParamW(m_instance, MAKEINTRESOURCEW(IDD_RELAY_SETTINGS),
		m_dialog, RelaySettingsProcedure, reinterpret_cast<LPARAM>(&dialog)) != IDOK)
	{
		return;
	}
	if (dialog.settings.address == m_settings.address && dialog.settings.port == m_settings.port
		&& dialog.settings.pin == m_settings.pin)
	{
		return;
	}
	if (((hostOpen() && m_host->controller.hasActiveSessions())
		|| (clientOpen() && m_client->window.isConnectionActive())) && !confirm(IDS_SETTINGS_CLOSE_SESSIONS))
		return;
	if (!SaveRelaySettings(dialog.settings))
	{
		showError(IDS_RELAY_SAVE_FAILED);
		return;
	}
	if (clientOpen())
		m_client->window.close();
	stopHost();
	m_settings = std::move(dialog.settings);
	m_relayPinApplied = ApplyRelayPin(m_settings.pin);
	startHost();
}

void RDSDesktopWindow::changeMode()
{
	const bool persistent = SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_GETCURSEL, 0, 0) == 1;
	if (persistent == m_persistent)
		return;
	if (m_host && m_host->window.isDispatching())
	{
		SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, m_persistent ? 1 : 0, 0);
		MessageBeep(MB_ICONWARNING);
		return;
	}
	if (hostOpen() && m_host->controller.hasActiveSessions() && !confirm(IDS_REPLACE_CREDENTIAL))
	{
		SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, m_persistent ? 1 : 0, 0);
		return;
	}

	std::wstring password;
	int result = persistent ? remote::LoadPersistentDevicePassword(&password) : ERROR_NOT_FOUND;
	if (result == ERROR_NOT_FOUND || result == ERROR_FILE_NOT_FOUND)
	{
		result = remote::GenerateDeviceAccessPassword(persistent, &password);
		if (result == ERROR_SUCCESS && persistent)
			result = remote::SavePersistentDevicePassword(password);
	}
	if (result == ERROR_SUCCESS)
	{
		const DWORD saved = persistent ? 1 : 0;
		result = RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS_PATH, LONG_PASSWORD_SETTING, REG_DWORD,
			&saved, sizeof(saved));
	}
	if (result != ERROR_SUCCESS)
	{
		ClearSecret(&password);
		SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, m_persistent ? 1 : 0, 0);
		showError(IDS_MODE_CHANGE_FAILED);
		return;
	}
	stopHost();
	m_persistent = persistent;
	m_temporaryIssueTime = 0;
	if (m_passwordVisible)
		togglePasswordVisibility();
	ClearSecret(&m_localPassword);
	m_localPassword = std::move(password);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, remote::FormatDeviceAccessPassword(m_localPassword).c_str());
	startHost();
}

void RDSDesktopWindow::changePassword()
{
	if (m_host && m_host->window.isDispatching())
	{
		MessageBeep(MB_ICONWARNING);
		return;
	}
	if (hostOpen() && m_host->controller.hasActiveSessions() && !confirm(IDS_REPLACE_CREDENTIAL))
		return;
	std::wstring password;
	int result = remote::GenerateDeviceAccessPassword(m_persistent, &password);
	if (result == ERROR_SUCCESS && m_persistent)
		result = remote::SavePersistentDevicePassword(password);
	if (result != ERROR_SUCCESS)
	{
		ClearSecret(&password);
		showError(IDS_LOAD_PASSWORD_FAILED);
		return;
	}
	stopHost();
	m_temporaryIssueTime = 0;
	if (m_passwordVisible)
		togglePasswordVisibility();
	ClearSecret(&m_localPassword);
	m_localPassword = std::move(password);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, remote::FormatDeviceAccessPassword(m_localPassword).c_str());
	startHost();
}

void RDSDesktopWindow::togglePasswordVisibility()
{
	m_passwordVisible = !m_passwordVisible;
	const HWND password = GetDlgItem(m_dialog, IDC_LOCAL_PASSWORD);
	SendMessageW(password, EM_SETPASSWORDCHAR, m_passwordVisible ? 0 : L'*', 0);
	InvalidateRect(password, nullptr, TRUE);
}

void RDSDesktopWindow::toggleTargetPasswordVisibility()
{
	m_targetPasswordVisible = !m_targetPasswordVisible;
	const HWND password = GetDlgItem(m_dialog, IDC_TARGET_PASSWORD);
	SendMessageW(password, EM_SETPASSWORDCHAR, m_targetPasswordVisible ? 0 : L'*', 0);
	InvalidateRect(password, nullptr, TRUE);
}

void RDSDesktopWindow::setFileMode(bool fileMode)
{
	m_fileMode = fileMode;
	InvalidateRect(GetDlgItem(m_dialog, IDC_MODE_DESKTOP), nullptr, TRUE);
	InvalidateRect(GetDlgItem(m_dialog, IDC_MODE_FILES), nullptr, TRUE);
}

void RDSDesktopWindow::pasteAccessDetails()
{
	std::wstring clip;
	if (!ReadClipboardText(m_dialog, &clip))
		return;
	std::wstring parsedCode;
	std::wstring parsedPassword;
	std::size_t lineStart = 0;
	while (lineStart < clip.size())
	{
		const std::size_t lineEnd = clip.find_first_of(L"\r\n", lineStart);
		std::wstring line = clip.substr(lineStart, lineEnd == std::wstring::npos ? std::wstring::npos : lineEnd - lineStart);
		lineStart = lineEnd == std::wstring::npos ? clip.size() : lineEnd + 1;
		while (!line.empty() && (line.front() == L' ' || line.front() == L'\t'))
			line.erase(line.begin());
		if (line.empty())
			continue;

		const auto extractTail = [](const std::wstring &src) -> std::wstring
		{
			const std::size_t colon = src.find_first_of(L":：");
			std::wstring tail = colon != std::wstring::npos ? src.substr(colon + 1) : src;
			// Strip leading Chinese/English label prefix before space if present.
			if (colon == std::wstring::npos)
			{
				const std::size_t firstAscii = tail.find_first_of(L"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
				if (firstAscii != std::wstring::npos)
					tail = tail.substr(firstAscii);
			}
			while (!tail.empty() && (tail.front() == L' ' || tail.front() == L'\t'))
				tail.erase(tail.begin());
			while (!tail.empty() && (tail.back() == L' ' || tail.back() == L'\t'))
				tail.pop_back();
			return tail;
		};

		if (line.find(L"识别码") != std::wstring::npos || line.find(L"ID") != std::wstring::npos)
		{
			parsedCode = NormalizeDeviceCode(extractTail(line));
		}
		else if (line.find(L"验证码") != std::wstring::npos || line.find(L"密码") != std::wstring::npos)
		{
			parsedPassword = extractTail(line);
		}
		else
		{
			const std::wstring candidate = NormalizeDeviceCode(extractTail(line));
			if (parsedCode.empty() && (candidate.size() == 9 || candidate.size() == 20))
				parsedCode = candidate;
			else if (parsedPassword.empty() && !candidate.empty())
				parsedPassword = extractTail(line);
		}
	}
	ClearSecret(&clip);

	if (!parsedCode.empty())
		SetDlgItemTextW(m_dialog, IDC_TARGET_CODE, FormatDeviceCode(parsedCode).c_str());
	if (!parsedPassword.empty())
		SetDlgItemTextW(m_dialog, IDC_TARGET_PASSWORD, parsedPassword.c_str());
	ClearSecret(&parsedPassword);
	SetFocus(GetDlgItem(m_dialog, parsedCode.empty() ? IDC_TARGET_CODE : IDC_TARGET_PASSWORD));
}

void RDSDesktopWindow::copyAccessDetails()
{
	if (!localPasswordAvailable())
		return;
	std::wstring access = LoadText(m_instance, IDS_COPY_DEVICE_LABEL) + L" "
		+ FormatDeviceCode(m_localCode) + L"\r\n" + LoadText(m_instance, IDS_COPY_PASSWORD_LABEL) + L" ";
	access += m_localPassword;
	const bool copied = CopyText(m_dialog, access);
	ClearSecret(&access);
	if (copied)
		m_accessCopiedUntil = GetTickCount64() + CLIPBOARD_FEEDBACK_MS;
	else
		showError(IDS_REVEAL_CREDENTIAL_FAILED);
}

void RDSDesktopWindow::stopHost()
{
	if (hostOpen())
		m_host->window.close();
}

void RDSDesktopWindow::startHost()
{
	m_hostStartFailed = false;
	m_accessCopiedUntil = 0;
	if (!m_receiveEnabled || m_settings.address.empty() || !m_relayPinApplied
		|| m_localCode.empty() || m_localPassword.empty())
	{
		return;
	}
	// Keep a previously live temporary code from being reactivated after closing its window.
	if (!m_persistent && m_temporaryIssueTime != 0)
	{
		m_temporaryIssueTime = 0;
		if (remote::GenerateDeviceAccessPassword(false, &m_localPassword) != ERROR_SUCCESS)
		{
			ClearSecret(&m_localPassword);
			SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, L"");
			return;
		}
		SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, remote::FormatDeviceAccessPassword(m_localPassword).c_str());
	}
	std::wstring relayToken;
	std::wstring bindingKey;
	int result = remote::DeriveDeviceAccessCredentials(m_localCode, m_localPassword, &relayToken, &bindingKey);
	if (result == ERROR_SUCCESS)
	{
		m_host = std::make_unique<RDSHostWindow>(remote::RDSRelayRole::ServerRelayRole);
		m_host->window.setOwnerWindow(m_dialog);
		result = m_host->window.configureDeviceAccess(m_settings.address, m_settings.port,
			relayToken, bindingKey, L"", m_persistent);
		if (result == ERROR_SUCCESS)
			result = m_host->window.init(m_instance, SW_HIDE);
	}
	ClearSecret(&relayToken);
	ClearSecret(&bindingKey);
	if (result != ERROR_SUCCESS)
	{
		stopHost();
		m_hostStartFailed = true;
		return;
	}
	m_temporaryIssueTime = m_persistent ? 0 : GetTickCount64();
}

void RDSDesktopWindow::connectToDevice()
{
	if (m_client && m_client->window.isDispatching())
	{
		MessageBeep(MB_ICONWARNING);
		return;
	}
	if (!ensureRelay())
		return;
	const std::wstring targetCode = NormalizeDeviceCode(ReadControl(m_dialog, IDC_TARGET_CODE));
	std::wstring password = ReadControl(m_dialog, IDC_TARGET_PASSWORD);
	std::wstring relayToken;
	std::wstring bindingKey;
	const int credentialResult = remote::DeriveDeviceAccessCredentials(targetCode, password, &relayToken, &bindingKey);
	ClearSecret(&password);
	if (credentialResult != ERROR_SUCCESS || targetCode == m_localCode)
	{
		ClearSecret(&relayToken);
		ClearSecret(&bindingKey);
		showError(targetCode == m_localCode ? IDS_TARGET_LOCAL : IDS_TARGET_CREDENTIALS_INVALID);
		return;
	}
	if (clientOpen() && m_client->window.isConnectionActive() && !confirm(IDS_CONFIRM_RECONNECT))
	{
		ClearSecret(&relayToken);
		ClearSecret(&bindingKey);
		return;
	}
	if (clientOpen())
		m_client->window.close();
	updateDeviceActivity();
	const bool fileOnly = m_fileMode;
	m_activity.beginConnection({targetCode, fileOnly});
	m_client = std::make_unique<RDSClientWindow>(remote::RDSRelayRole::ClientRelayRole);
	m_client->window.setOwnerWindow(m_dialog);
	int result = m_client->window.configureDeviceAccess(m_settings.address, m_settings.port,
		relayToken, bindingKey, targetCode, false, fileOnly);
	ClearSecret(&relayToken);
	ClearSecret(&bindingKey);
	SetDlgItemTextW(m_dialog, IDC_TARGET_PASSWORD, L"");
	if (result == ERROR_SUCCESS)
		result = m_client->window.init(m_instance, SW_SHOW);
	if (result != ERROR_SUCCESS)
	{
		if (clientOpen())
			m_client->window.close();
		showError(IDS_TARGET_WINDOW_FAILED);
		return;
	}
}

void RDSDesktopWindow::editDeviceActivity()
{
	const remote::RDSRecentTarget candidate{NormalizeDeviceCode(ReadControl(m_dialog, IDC_TARGET_CODE)), m_fileMode};
	remote::RDSRecentTarget selected{};
	if (m_activity.pickTarget(m_dialog, m_instance, candidate, &selected))
	{
		SetDlgItemTextW(m_dialog, IDC_TARGET_CODE, FormatDeviceCode(selected.code).c_str());
		SetDlgItemTextW(m_dialog, IDC_TARGET_PASSWORD, L"");
		setFileMode(selected.files);
		SetFocus(GetDlgItem(m_dialog, IDC_TARGET_PASSWORD));
	}
}

void RDSDesktopWindow::updateDeviceActivity()
{
	m_activity.updateConnection(clientOpen() && m_client->window.isConnectionActive(),
		m_client && m_client->window.hasAuthenticatedSession(), m_client && m_client->window.didAuthenticateSession());
}

bool RDSDesktopWindow::ensureRelay()
{
	if (m_settings.address.empty())
		editSettings();
	if (!m_relayPinApplied)
		showError(IDS_RELAY_PIN_FAILED);
	return m_relayPinApplied && !m_settings.address.empty();
}

bool RDSDesktopWindow::hostOpen() const
{
	return m_host && m_host->window.isOpen();
}

bool RDSDesktopWindow::clientOpen() const
{
	return m_client && m_client->window.isOpen();
}

bool RDSDesktopWindow::temporaryExpired() const
{
	if (m_persistent)
		return false;
	if (hostOpen())
		return m_host->window.isTemporaryAccessExpired();
	return m_temporaryIssueTime != 0 && GetTickCount64() - m_temporaryIssueTime >= TEMPORARY_LIFETIME_MS;
}

bool RDSDesktopWindow::localPasswordAvailable() const
{
	return hostOpen() && m_host->window.isRegistered()
		&& !m_localPassword.empty() && !temporaryExpired() && !m_host->window.isTemporaryAccessConsumed();
}

void EnablePerMonitorDpiAwareness()
{
	using SetProcessDpiAwarenessContextFn = BOOL(WINAPI *)(DPI_AWARENESS_CONTEXT);
	if (const HMODULE user32 = GetModuleHandleW(L"user32.dll"); user32 != nullptr)
	{
		const auto setContext = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
			GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
		if (setContext != nullptr && setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
			return;
	}
	SetProcessDPIAware();
}

BOOL CALLBACK FocusExistingDesktopWindow(HWND window, LPARAM)
{
	if (GetPropW(window, L"RDSDesktopMainWindow") == nullptr)
		return TRUE;
	if (IsIconic(window))
		ShowWindow(window, SW_RESTORE);
	SetForegroundWindow(window);
	return FALSE;
}

DWORD AcquireDesktopInstance(bool restarting, HANDLE *instanceMutex)
{
	SetLastError(ERROR_SUCCESS);
	const HANDLE mutex = CreateMutexExW(nullptr, DESKTOP_INSTANCE_MUTEX, CREATE_MUTEX_INITIAL_OWNER,
		SYNCHRONIZE | MUTEX_MODIFY_STATE);
	const DWORD creation = GetLastError();
	if (mutex == nullptr)
		return creation;
	if (creation == ERROR_ALREADY_EXISTS)
	{
		if (!restarting)
		{
			CloseHandle(mutex);
			return ERROR_ALREADY_EXISTS;
		}
		const DWORD wait = WaitForSingleObject(mutex, DESKTOP_RESTART_WAIT_MS);
		if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
		{
			CloseHandle(mutex);
			return ERROR_BUSY;
		}
	}
	*instanceMutex = mutex;
	return ERROR_SUCCESS;
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int)
{
	const bool restarting = arguments != nullptr && std::wcscmp(arguments, ELEVATED_RESTART_ARGUMENT) == 0;
	HANDLE instanceMutex = nullptr;
	const DWORD acquired = AcquireDesktopInstance(restarting, &instanceMutex);
	if (acquired != ERROR_SUCCESS)
	{
		if (acquired == ERROR_ALREADY_EXISTS)
		{
			EnumWindows(&FocusExistingDesktopWindow, 0);
			return ERROR_SUCCESS;
		}
		if (acquired == ERROR_ACCESS_DENIED && !EnumWindows(&FocusExistingDesktopWindow, 0))
			return ERROR_SUCCESS;
		const auto title = LoadText(instance, IDS_CONFIRM_TITLE);
		const auto error = LoadText(instance, restarting ? IDS_ELEVATE_WAIT_FAILED : IDS_INSTANCE_LOCK_FAILED);
		MessageBoxW(nullptr, error.c_str(), title.c_str(), MB_OK | MB_ICONWARNING);
		return static_cast<int>(acquired);
	}

	EnablePerMonitorDpiAwareness();
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	int exitCode = static_cast<int>(apartment.result());
	if (apartment.isInitialized())
	{
		RDSDesktopWindow application(instance);
		exitCode = application.run();
	}
	ReleaseMutex(instanceMutex);
	CloseHandle(instanceMutex);
	return exitCode;
}
