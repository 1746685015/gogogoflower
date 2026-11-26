/*
 * File: desktop_main.cpp
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Start the unified Win32 remote desktop window and own both session roles.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>

#include "../resources/resource.h"
#include "desktop_activity.h"
#include "linux_access.h"
#include "app/client_session_controller.h"
#include "app/server_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/device_access.h"
#include "remote/persistent_config.h"
#include "remote/relay_app_window.h"
#include "remote/tls_client_stream.h"

namespace
{
constexpr wchar_t SETTINGS_PATH[] = L"Software\\RemoteDesktopCourseProject\\Desktop";
constexpr wchar_t RELAY_SETTING[] = L"Relay";
constexpr wchar_t RELAY_PIN_ENVIRONMENT[] = L"RDS_RELAY_CERT_SHA256";
constexpr UINT_PTR UI_TIMER = 1;
constexpr UINT UI_TIMER_INTERVAL_MS = 1000;
constexpr ULONGLONG TEMPORARY_LIFETIME_MS = 5 * 60 * 1000;
constexpr UINT MAX_ADDRESS_LENGTH = 253;
constexpr UINT MAX_DEVICE_ENTRY_LENGTH = 64;
constexpr UINT MAX_RELAY_PIN_LENGTH = 128;
constexpr COLORREF DESKTOP_BACKGROUND = RGB(241, 246, 247);
constexpr COLORREF DESKTOP_TEXT = RGB(26, 39, 51);
constexpr COLORREF DESKTOP_SECONDARY_TEXT = RGB(74, 90, 105);
constexpr COLORREF DESKTOP_BORDER = RGB(207, 222, 224);
constexpr COLORREF DESKTOP_ACTION = RGB(15, 100, 105);
constexpr COLORREF DESKTOP_ACTION_PRESSED = RGB(9, 76, 81);
constexpr COLORREF DESKTOP_ONLINE = RGB(13, 102, 76);
constexpr ULONGLONG CLIPBOARD_FEEDBACK_MS = 2000;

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

HFONT CreateDesktopFont(int points, int dpi, int weight)
{
	return CreateFontW(-MulDiv(points, dpi, 72), 0, 0, 0, weight,
		FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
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
			return;
		}
	}

	settings->address = RDS_DEFAULT_RELAY_ADDRESS;
	settings->port = RDS_DEFAULT_RELAY_PORT;
	settings->pin = RDS_DEFAULT_RELAY_PIN;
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
	void changeMode();
	void changePassword();
	void copyAccessDetails();
	void togglePasswordVisibility();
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
	bool m_receiveEnabled;
	bool m_relayPinApplied;
	bool m_hostStartFailed;
	HBRUSH m_canvasBrush;
	HFONT m_headingFont;
	HFONT m_sectionFont;
	HFONT m_codeFont;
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
	, m_receiveEnabled(true)
	, m_relayPinApplied(false)
	, m_hostStartFailed(false)
	, m_canvasBrush(nullptr)
	, m_headingFont(nullptr)
	, m_sectionFont(nullptr)
	, m_codeFont(nullptr)
	, m_highContrast(false)
	, m_localOnline(false)
	, m_accessCopiedUntil(0)
{
}

RDSDesktopWindow::~RDSDesktopWindow()
{
	ClearSecret(&m_localPassword);
	for (HFONT font : {m_headingFont, m_sectionFont, m_codeFont})
	{
		if (font != nullptr)
			DeleteObject(font);
	}
	if (m_canvasBrush != nullptr)
		DeleteObject(m_canvasBrush);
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
		handleCommand(LOWORD(word), HIWORD(word));
		return TRUE;
	}
	if (message == WM_TIMER && word == UI_TIMER)
	{
		updateControls();
		return TRUE;
	}
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(word) == IDCANCEL))
	{
		KillTimer(m_dialog, UI_TIMER);
		if (clientOpen())
			m_client->window.close();
		updateDeviceActivity();
		stopHost();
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
	CheckRadioButton(m_dialog, IDC_MODE_DESKTOP, IDC_MODE_FILES, IDC_MODE_DESKTOP);
	if (remote::LoadLocalDeviceCode(&m_localCode) != ERROR_SUCCESS)
		m_localCode.clear();
	else
		m_localCode = NormalizeDeviceCode(m_localCode);
	if (remote::GenerateDeviceAccessPassword(false, &m_localPassword) != ERROR_SUCCESS)
		ClearSecret(&m_localPassword);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_CODE, FormatDeviceCode(m_localCode).c_str());
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
	setText(IDC_TARGET_STATUS, IDS_TARGET_IDLE);
	startHost();
	updateControls();
	SetTimer(m_dialog, UI_TIMER, UI_TIMER_INTERVAL_MS, nullptr);
}

void RDSDesktopWindow::initializeAppearance()
{
	m_canvasBrush = CreateSolidBrush(DESKTOP_BACKGROUND);
	updateSystemAppearance();
	const HDC context = GetDC(m_dialog);
	if (context == nullptr)
		return;
	const int dpi = GetDeviceCaps(context, LOGPIXELSY);
	ReleaseDC(m_dialog, context);
	m_headingFont = CreateDesktopFont(17, dpi, FW_SEMIBOLD);
	m_sectionFont = CreateDesktopFont(14, dpi, FW_SEMIBOLD);
	m_codeFont = CreateDesktopFont(14, dpi, FW_NORMAL);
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
	const HGDIOBJ previousBrush = SelectObject(context, GetStockObject(WHITE_BRUSH));
	const HGDIOBJ previousPen = SelectObject(context, GetStockObject(DC_PEN));
	SetDCPenColor(context, DESKTOP_BORDER);
	// Card bounds are in the same dialog units as the controls in the resource.
	std::array<RECT, 2> cards{{{16, 43, 247, 236}, {260, 43, 492, 236}}};
	RECT corners{0, 0, 8, 8};
	MapDialogRect(m_dialog, &corners);
	for (RECT &card : cards)
	{
		MapDialogRect(m_dialog, &card);
		RoundRect(context, card.left, card.top, card.right, card.bottom, corners.right, corners.bottom);
	}
	SelectObject(context, previousPen);
	SelectObject(context, previousBrush);
}

INT_PTR RDSDesktopWindow::colorLabel(HDC context, HWND control) const
{
	const int id = GetDlgCtrlID(control);
	const bool onCanvas = id == IDC_DESKTOP_HEADING || id == IDC_RELAY_STATUS || id == IDC_LOCAL_STATUS;
	const bool heading = id == IDC_DESKTOP_HEADING || id == IDC_LOCAL_HEADING || id == IDC_TARGET_HEADING;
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
	const bool primary = item.CtlID == IDC_CONNECT_REMOTE || item.CtlID == IDC_COPY_ACCESS;
	const bool onCanvas = item.CtlID == IDC_RELAY_SETTINGS || item.CtlID == IDC_RECEIVE_REMOTE
		|| item.CtlID == IDC_OPEN_HOST || item.CtlID == IDC_REVOKE_CONTROL;
	COLORREF background = disabled || pressed ? DESKTOP_BACKGROUND : RGB(255, 255, 255);
	COLORREF ink = disabled ? RGB(97, 112, 122) : DESKTOP_TEXT;
	COLORREF border = DESKTOP_BORDER;
	if (primary)
	{
		background = disabled ? RGB(224, 234, 235) : (pressed ? DESKTOP_ACTION_PRESSED : DESKTOP_ACTION);
		ink = disabled ? DESKTOP_SECONDARY_TEXT : RGB(255, 255, 255);
		border = background;
	}
	if (m_highContrast)
	{
		background = GetSysColor(pressed ? COLOR_HIGHLIGHT : COLOR_BTNFACE);
		ink = GetSysColor(disabled ? COLOR_GRAYTEXT : (pressed ? COLOR_HIGHLIGHTTEXT : COLOR_BTNTEXT));
		border = GetSysColor(COLOR_BTNTEXT);
	}

	const HDC context = item.hDC;
	const int saved = SaveDC(context);
	const RECT &bounds = item.rcItem;
	HBRUSH backgroundBrush = GetSysColorBrush(COLOR_BTNFACE);
	if (!m_highContrast)
		backgroundBrush = onCanvas ? m_canvasBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
	if (backgroundBrush != nullptr)
		FillRect(context, &bounds, backgroundBrush);
	SelectObject(context, GetStockObject(DC_BRUSH));
	SelectObject(context, GetStockObject(DC_PEN));
	SetDCBrushColor(context, background);
	SetDCPenColor(context, border);
	RECT corners{0, 0, 5, 5};
	MapDialogRect(m_dialog, &corners);
	RoundRect(context, bounds.left, bounds.top, bounds.right, bounds.bottom, corners.right, corners.bottom);

	std::array<wchar_t, 128> label{};
	GetWindowTextW(item.hwndItem, label.data(), static_cast<int>(label.size()));
	const auto font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
	if (font != nullptr)
		SelectObject(context, font);
	SetBkMode(context, TRANSPARENT);
	SetTextColor(context, ink);
	RECT textBounds = bounds;
	DrawTextW(context, label.data(), -1, &textBounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
	if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0)
	{
		InflateRect(&textBounds, -4, -4);
		DrawFocusRect(context, &textBounds);
	}
	if (saved != 0)
		RestoreDC(context, saved);
}

void RDSDesktopWindow::handleCommand(WORD control, WORD notification)
{
	switch (control)
	{
	case IDC_RELAY_SETTINGS:
		editSettings();
		break;
	case IDC_DESKTOP_ACTIVITY:
		editDeviceActivity();
		break;
	case IDC_LINUX_ACCESS:
		remote::ShowLinuxAccessDialog(m_dialog, m_instance);
		break;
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
		m_receiveEnabled = !hostOpen() || !m_host->window.isConnectionActive();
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
	const bool hostIsOpen = hostOpen();
	const bool hostActive = hostIsOpen && m_host->window.isConnectionActive();
	const bool registered = hostIsOpen && m_host->window.isRegistered();
	const bool consumed = hostIsOpen && m_host->window.isTemporaryAccessConsumed();
	const bool expired = temporaryExpired();
	const bool clientIsOpen = clientOpen();
	const bool clientActive = clientIsOpen && m_client->window.isConnectionActive();
	const bool credentialsAvailable = !m_localCode.empty() && !m_localPassword.empty();
	const bool passwordAvailable = localPasswordAvailable();
	if (m_localOnline != passwordAvailable)
	{
		m_localOnline = passwordAvailable;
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
	else if (!hostIsOpen)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_OFFLINE);
	else if (consumed)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_CONSUMED);
	else if (expired)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_EXPIRED);
	else if (!hostActive)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_ENDED);
	else if (!registered)
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_REGISTERING);
	else
		setText(IDC_LOCAL_STATUS, m_persistent ? IDS_LOCAL_ACTIVE : IDS_TEMPORARY_ONLINE);
	setText(IDC_TARGET_STATUS, clientActive ? IDS_TARGET_STARTED
		: (clientIsOpen ? IDS_TARGET_ENDED : IDS_TARGET_IDLE));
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

void RDSDesktopWindow::editSettings()
{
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
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
	startHost();
}

void RDSDesktopWindow::changePassword()
{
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
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
	startHost();
}

void RDSDesktopWindow::togglePasswordVisibility()
{
	m_passwordVisible = !m_passwordVisible;
	const HWND password = GetDlgItem(m_dialog, IDC_LOCAL_PASSWORD);
	SendMessageW(password, EM_SETPASSWORDCHAR, m_passwordVisible ? 0 : L'*', 0);
	InvalidateRect(password, nullptr, TRUE);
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
		SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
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
	const bool fileOnly = IsDlgButtonChecked(m_dialog, IDC_MODE_FILES) == BST_CHECKED;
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
	const remote::RDSRecentTarget candidate{NormalizeDeviceCode(ReadControl(m_dialog, IDC_TARGET_CODE)),
		IsDlgButtonChecked(m_dialog, IDC_MODE_FILES) == BST_CHECKED};
	remote::RDSRecentTarget selected{};
	if (m_activity.pickTarget(m_dialog, m_instance, candidate, &selected))
	{
		SetDlgItemTextW(m_dialog, IDC_TARGET_CODE, FormatDeviceCode(selected.code).c_str());
		SetDlgItemTextW(m_dialog, IDC_TARGET_PASSWORD, L"");
		CheckRadioButton(m_dialog, IDC_MODE_DESKTOP, IDC_MODE_FILES, selected.files ? IDC_MODE_FILES : IDC_MODE_DESKTOP);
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
	return !m_persistent && m_temporaryIssueTime != 0 && GetTickCount64() - m_temporaryIssueTime >= TEMPORARY_LIFETIME_MS;
}

bool RDSDesktopWindow::localPasswordAvailable() const
{
	return hostOpen() && m_host->window.isRegistered()
		&& !m_localPassword.empty() && !temporaryExpired() && !m_host->window.isTemporaryAccessConsumed();
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
	SetProcessDPIAware();
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
		return static_cast<int>(apartment.result());
	RDSDesktopWindow application(instance);
	return application.run();
}
