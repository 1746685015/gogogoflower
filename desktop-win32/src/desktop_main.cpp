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
	for (std::size_t index = 0; index < code.size(); ++index)
	{
		if (index != 0 && index % 4 == 0)
			formatted += L'-';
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
	INT_PTR handleMessage(UINT message, WPARAM word);
	void initializeControls();
	void handleCommand(WORD control, WORD notification);
	void updateControls();
	void setText(int control, UINT resource) const;
	void showError(UINT resource) const;
	bool confirm(UINT resource) const;
	void editSettings();
	void changeMode();
	void toggleUnattended();
	void changePassword();
	void togglePasswordVisibility();
	void stopHost();
	void startHost();
	void connectToDevice();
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
	std::wstring m_localCode;
	std::wstring m_localPassword;
	ULONGLONG m_temporaryIssueTime;
	bool m_persistent;
	bool m_passwordVisible;
};

RDSDesktopWindow::RDSDesktopWindow(HINSTANCE instance)
	: m_instance(instance)
	, m_dialog(nullptr)
	, m_settings()
	, m_host()
	, m_client()
	, m_localCode()
	, m_localPassword()
	, m_temporaryIssueTime(0)
	, m_persistent(false)
	, m_passwordVisible(false)
{
}

RDSDesktopWindow::~RDSDesktopWindow()
{
	ClearSecret(&m_localPassword);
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
		return TRUE;
	}
	auto *window = reinterpret_cast<RDSDesktopWindow *>(GetWindowLongPtrW(dialog, DWLP_USER));
	return window == nullptr ? FALSE : window->handleMessage(message, word);
}

INT_PTR RDSDesktopWindow::handleMessage(UINT message, WPARAM word)
{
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
		stopHost();
		EndDialog(m_dialog, IDCANCEL);
		return TRUE;
	}
	return FALSE;
}

void RDSDesktopWindow::initializeControls()
{
	LoadRelaySettings(&m_settings);
	if (!ApplyRelayPin(m_settings.pin))
		showError(IDS_RELAY_PIN_FAILED);
	const std::wstring temporary = LoadText(m_instance, IDS_TEMPORARY);
	const std::wstring persistent = LoadText(m_instance, IDS_PERSISTENT);
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(temporary.c_str()));
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(persistent.c_str()));
	SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_SETCURSEL, 0, 0);
	SendDlgItemMessageW(m_dialog, IDC_TARGET_CODE, EM_SETLIMITTEXT, MAX_DEVICE_ENTRY_LENGTH, 0);
	SendDlgItemMessageW(m_dialog, IDC_TARGET_PASSWORD, EM_SETLIMITTEXT, MAX_DEVICE_ENTRY_LENGTH, 0);
	if (remote::LoadLocalDeviceCode(&m_localCode) != ERROR_SUCCESS)
		m_localCode.clear();
	else
		m_localCode = NormalizeDeviceCode(m_localCode);
	if (remote::GenerateDeviceAccessPassword(false, &m_localPassword) != ERROR_SUCCESS)
		ClearSecret(&m_localPassword);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_CODE, FormatDeviceCode(m_localCode).c_str());
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
	setText(IDC_TARGET_STATUS, IDS_TARGET_IDLE);
	updateControls();
	SetTimer(m_dialog, UI_TIMER, UI_TIMER_INTERVAL_MS, nullptr);
}

void RDSDesktopWindow::handleCommand(WORD control, WORD notification)
{
	switch (control)
	{
	case IDC_RELAY_SETTINGS:
		editSettings();
		break;
	case IDC_PASSWORD_MODE:
		if (notification == CBN_SELCHANGE)
			changeMode();
		break;
	case IDC_UNATTENDED:
		toggleUnattended();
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
	case IDC_RECEIVE_REMOTE:
	{
		const bool stopReceiving = hostOpen() && m_host->window.isConnectionActive();
		if (hostOpen())
			stopHost();
		if (!stopReceiving)
			startHost();
		break;
	}
	case IDC_OPEN_HOST:
		if (hostOpen())
			m_host->window.show();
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
	const bool hostIsOpen = hostOpen();
	const bool hostActive = hostIsOpen && m_host->window.isConnectionActive();
	const bool registered = hostIsOpen && m_host->window.isRegistered();
	const bool consumed = hostIsOpen && m_host->window.isTemporaryAccessConsumed();
	const bool expired = temporaryExpired();
	const bool clientIsOpen = clientOpen();
	const bool clientActive = clientIsOpen && m_client->window.isConnectionActive();
	const bool credentialsAvailable = !m_localCode.empty() && !m_localPassword.empty();
	const bool passwordAvailable = localPasswordAvailable();
	EnableWindow(GetDlgItem(m_dialog, IDC_OPEN_HOST), hostIsOpen);
	EnableWindow(GetDlgItem(m_dialog, IDC_UNATTENDED), m_persistent && !hostActive);
	EnableWindow(GetDlgItem(m_dialog, IDC_RECEIVE_REMOTE), hostIsOpen || credentialsAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_SHOW_PASSWORD), passwordAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_COPY_PASSWORD), passwordAvailable);
	EnableWindow(GetDlgItem(m_dialog, IDC_COPY_CODE), !m_localCode.empty());
	EnableWindow(GetDlgItem(m_dialog, IDC_OPEN_CLIENT), clientIsOpen);

	if (!passwordAvailable && m_passwordVisible)
		togglePasswordVisibility();
	setText(IDC_RELAY_STATUS, m_settings.address.empty() ? IDS_RELAY_UNSET : IDS_RELAY_CONFIGURED);
	setText(IDC_RECEIVE_REMOTE, hostActive ? IDS_RECEIVE_STOP
		: (hostIsOpen ? IDS_RECEIVE_RESTART : IDS_RECEIVE_START));
	setText(IDC_SHOW_PASSWORD, m_passwordVisible ? IDS_HIDE_PASSWORD : IDS_SHOW_PASSWORD);
	setText(IDC_CONNECT_REMOTE, clientIsOpen ? IDS_RECONNECT_REMOTE : IDS_CONNECT_REMOTE);
	if (m_localCode.empty())
		setText(IDC_LOCAL_STATUS, IDS_LOCAL_CODE_FAILED);
	else if (m_localPassword.empty())
		setText(IDC_LOCAL_STATUS, IDS_LOAD_PASSWORD_FAILED);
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
	if ((hostOpen() || clientOpen()) && !confirm(IDS_SETTINGS_CLOSE_SESSIONS))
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
	if (!ApplyRelayPin(m_settings.pin))
		showError(IDS_RELAY_PIN_FAILED);
}

void RDSDesktopWindow::changeMode()
{
	const bool persistent = SendDlgItemMessageW(m_dialog, IDC_PASSWORD_MODE, CB_GETCURSEL, 0, 0) == 1;
	if (persistent == m_persistent)
		return;
	if (hostOpen() && !confirm(IDS_REPLACE_CREDENTIAL))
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
	CheckDlgButton(m_dialog, IDC_UNATTENDED, BST_UNCHECKED);
	if (m_passwordVisible)
		togglePasswordVisibility();
	ClearSecret(&m_localPassword);
	m_localPassword = std::move(password);
	SetDlgItemTextW(m_dialog, IDC_LOCAL_PASSWORD, m_localPassword.c_str());
}

void RDSDesktopWindow::toggleUnattended()
{
	if (IsDlgButtonChecked(m_dialog, IDC_UNATTENDED) == BST_CHECKED && !confirm(IDS_CONFIRM_UNATTENDED))
		CheckDlgButton(m_dialog, IDC_UNATTENDED, BST_UNCHECKED);
}

void RDSDesktopWindow::changePassword()
{
	const bool reopen = hostOpen();
	if (reopen && !confirm(IDS_REPLACE_CREDENTIAL))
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
	if (reopen)
		startHost();
}

void RDSDesktopWindow::togglePasswordVisibility()
{
	m_passwordVisible = !m_passwordVisible;
	const HWND password = GetDlgItem(m_dialog, IDC_LOCAL_PASSWORD);
	SendMessageW(password, EM_SETPASSWORDCHAR, m_passwordVisible ? 0 : L'*', 0);
	InvalidateRect(password, nullptr, TRUE);
}

void RDSDesktopWindow::stopHost()
{
	if (hostOpen())
		m_host->window.close();
}

void RDSDesktopWindow::startHost()
{
	if (!ensureRelay())
		return;
	if (m_localCode.empty() || m_localPassword.empty())
	{
		showError(m_localCode.empty() ? IDS_LOCAL_CODE_FAILED : IDS_LOAD_PASSWORD_FAILED);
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
			showError(IDS_LOAD_PASSWORD_FAILED);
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
		const bool unattended = m_persistent && IsDlgButtonChecked(m_dialog, IDC_UNATTENDED) == BST_CHECKED;
		result = m_host->window.configureDeviceAccess(m_settings.address, m_settings.port,
			relayToken, bindingKey, L"", unattended, m_persistent);
		if (result == ERROR_SUCCESS)
			result = m_host->window.init(m_instance, unattended ? SW_HIDE : SW_SHOWNOACTIVATE);
	}
	ClearSecret(&relayToken);
	ClearSecret(&bindingKey);
	if (result != ERROR_SUCCESS)
	{
		stopHost();
		showError(IDS_LOCAL_WINDOW_FAILED);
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
	m_client = std::make_unique<RDSClientWindow>(remote::RDSRelayRole::ClientRelayRole);
	m_client->window.setOwnerWindow(m_dialog);
	int result = m_client->window.configureDeviceAccess(m_settings.address, m_settings.port,
		relayToken, bindingKey, targetCode, false, false);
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

bool RDSDesktopWindow::ensureRelay()
{
	if (m_settings.address.empty())
		editSettings();
	return !m_settings.address.empty();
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
