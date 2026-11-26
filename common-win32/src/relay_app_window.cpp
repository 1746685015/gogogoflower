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
#include <commdlg.h>
#include <objbase.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "remote/com_apartment.h"
#include "remote/connection_details.h"
#include "remote/connection_details_ids.h"
#include "remote/device_access.h"
#include "remote/loopback_bridge.h"
#include "remote/pairing_token.h"
#include "remote/persistent_config.h"
#include "remote/process_privilege.h"
#include "remote/session_ui_text.h"
#include "remote/trusted_device_store.h"

namespace
{
constexpr wchar_t WINDOW_CLASS_NAME[] = L"RDSRelayApplicationWindow";
constexpr UINT RELAY_EVENT_MESSAGE = WM_APP + 1U;
constexpr UINT RELAY_INVITATION_MESSAGE = WM_APP + 2U;
constexpr UINT RELAY_CONTROL_MESSAGE = WM_APP + 3U;
constexpr UINT RELAY_TASK_MESSAGE = WM_APP + 4U;
constexpr UINT RELAY_DATA_OFFER_MESSAGE = WM_APP + 5U;
constexpr UINT_PTR CONTROL_LEASE_TIMER_ID = 1U;
constexpr UINT CONTROL_LEASE_TIMER_INTERVAL_MILLISECONDS = 1000U;
constexpr UINT_PTR REGISTRATION_RETRY_TIMER_ID = 2U;
constexpr UINT_PTR DEVICE_ACCESS_RENEWAL_TIMER_ID = 3U;
constexpr UINT DEVICE_ACCESS_RENEWAL_MILLISECONDS = 60U * 1000U;
constexpr auto TEMPORARY_DEVICE_ACCESS_LIFETIME = std::chrono::minutes(5);
constexpr UINT REGISTRATION_RETRY_BASE_DELAY_MILLISECONDS = 2000U;
constexpr unsigned int MAXIMUM_REGISTRATION_RETRIES = 3U;
constexpr int CONNECT_CONTROL_ID = 1001;
constexpr int CONTROL_PERMISSION_ID = 1002;
constexpr int SUBMIT_COMMAND_ID = 1003;
constexpr int COMMAND_EDIT_ID = 1004;
constexpr int FULLSCREEN_CONTROL_ID = 1005;
constexpr int CONNECTION_DETAILS_CONTROL_ID = 1006;
constexpr int WHITEBOARD_CONTROL_ID = 1007;
constexpr int CLEAR_WHITEBOARD_CONTROL_ID = 1008;
constexpr int FULLSCREEN_SHORTCUT_ID = 1;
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
constexpr wchar_t PERSISTED_ONE_TIME_TOKEN_MARKER[] = L"ONE_TIME_TOKEN";

struct RDSRdpBackendMenuItem
{
	UINT id;
	const wchar_t *label;
	remote::RDSRdpBackendPolicy policy;
};

constexpr RDSRdpBackendMenuItem RDP_BACKEND_MENU_ITEMS[] = {
	{RDP_BACKEND_AUTO_MENU_ID, L"RDP backend: Automatic", remote::RDSRdpBackendPolicy::AutomaticRdpBackendPolicy},
	{RDP_BACKEND_DIRECT_MENU_ID, L"RDP backend: Direct COM", remote::RDSRdpBackendPolicy::DirectOnlyRdpBackendPolicy},
	{RDP_BACKEND_LOOPBACK_MENU_ID, L"RDP backend: Loopback", remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy},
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

void ApplyDefaultFont(HWND window)
{
	SendMessageW(
		window,
		WM_SETFONT,
		reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),
		TRUE);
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

bool ChooseFolder(HWND owner, std::wstring *path)
{
	if (path == nullptr)
		return false;
	IFileOpenDialog *dialog = nullptr;
	HRESULT result = CoCreateInstance(
		CLSID_FileOpenDialog,
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(&dialog));
	if (FAILED(result))
		return false;
	FILEOPENDIALOGOPTIONS options = {};
	result = dialog->GetOptions(&options);
	if (SUCCEEDED(result))
		result = dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
	if (SUCCEEDED(result))
		result = dialog->Show(owner);
	IShellItem *item = nullptr;
	if (SUCCEEDED(result))
		result = dialog->GetResult(&item);
	PWSTR selectedPath = nullptr;
	if (SUCCEEDED(result))
		result = item->GetDisplayName(SIGDN_FILESYSPATH, &selectedPath);
	if (SUCCEEDED(result) && selectedPath != nullptr)
		*path = selectedPath;
	CoTaskMemFree(selectedPath);
	if (item != nullptr)
		item->Release();
	dialog->Release();
	return SUCCEEDED(result) && !path->empty();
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
	, m_recordingActive(false)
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
	return m_temporaryAccessConsumed;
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
	const std::wstring &bindingKey, const std::wstring &expectedId, bool persistent, bool fileOnly)
{
	const bool server = m_role == RDSRelayRole::ServerRelayRole;
	RDSSha256Digest binding{};
	if (isOpen() || m_controller == nullptr || address.empty() || port == 0
		|| !IsValidPairingToken(relayToken) || (!server && expectedId.empty())
		|| (persistent && !server) || (fileOnly && server)
		|| !DecodeDeviceAccessBinding(bindingKey, &binding) || binding == RDSSha256Digest{})
	{
		SecureZeroMemory(binding.data(), binding.size());
		return ERROR_INVALID_PARAMETER;
	}
	SecureZeroMemory(m_deviceAccessToken.data(), m_deviceAccessToken.size() * sizeof(wchar_t));
	m_deviceAccessToken = relayToken;
	m_fileQueueKey = fileOnly ? address + L"\n" + std::to_wstring(port) + L"\n" + expectedId : L"";
	m_filePeerCode = fileOnly ? expectedId : L"";
	m_registeredRelayAddress = address;
	m_registeredRelayPort = port;
	m_deviceAccessPersistent = persistent;
	m_fileOnly = fileOnly;
	m_didAuthenticateSession = false;
	m_temporaryAccessConsumed = false;
	m_deviceAccessEnabledAt = std::chrono::steady_clock::now();
	m_registrationRecoveryEnabled = server;
	m_controller->setDeviceAccess(binding, expectedId);
	SecureZeroMemory(binding.data(), binding.size());
	return ERROR_SUCCESS;
}

int RDSRelayAppWindow::init(HINSTANCE instance, int showCommand)
{
	if (instance == nullptr || !LoadRdpBackendPolicy(&m_backendPolicy))
		return ERROR_INVALID_PARAMETER;
	m_instance = instance;

	WNDCLASSEXW windowClass = {};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.style = CS_HREDRAW | CS_VREDRAW;
	windowClass.lpfnWndProc = &RDSRelayAppWindow::windowProcedure;
	windowClass.hInstance = instance;
	windowClass.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	windowClass.lpszClassName = WINDOW_CLASS_NAME;
	windowClass.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
	if (RegisterClassExW(&windowClass) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return static_cast<int>(GetLastError());

	const wchar_t *title = m_fileOnly ? L"远程文件" : m_role == RDSRelayRole::ServerRelayRole
		? L"Remote Desktop Server"
		: L"Remote Desktop Client";
	m_window = CreateWindowExW(
		0,
		WINDOW_CLASS_NAME,
		title,
		WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT,
		CW_USEDEFAULT,
		900,
		620,
		m_ownerWindow,
		nullptr,
		instance,
		this);
	if (m_window == nullptr)
		return static_cast<int>(GetLastError());
	m_privilegeStatusKnown = QueryProcessElevation(&m_isElevated) == ERROR_SUCCESS;

	HDC deviceContext = GetDC(m_window);
	if (deviceContext != nullptr)
	{
		m_dpi = GetDeviceCaps(deviceContext, LOGPIXELSX);
		ReleaseDC(m_window, deviceContext);
	}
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
	const std::wstring privilegeLabel = !m_privilegeStatusKnown ? L"Privilege status unknown"
		: m_isElevated ? L"Administrator" : L"Standard privileges";
	if (!m_fileOnly)
		SetWindowTextW(m_window, (std::wstring(title) + L" [" + privilegeLabel + L"]").c_str());
	appendLog(L"Current process privilege level: " + privilegeLabel + L".");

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
			toggleControlPermission();
		else if (command == SUBMIT_COMMAND_ID)
			submitCommand();
		else if (command == FULLSCREEN_CONTROL_ID)
			toggleFullscreen();
		else if (command == CONNECTION_DETAILS_CONTROL_ID)
			showConnectionDetails();
		else if (command == WHITEBOARD_CONTROL_ID || command == CLEAR_WHITEBOARD_CONTROL_ID)
		{
			performApplicationAction(command == WHITEBOARD_CONTROL_ID
				? RDSApplicationAction::ToggleWhiteboardApplicationAction : RDSApplicationAction::ClearWhiteboardApplicationAction);
			updateWhiteboardControls();
		}
		else if (command == SEND_FILE_MENU_ID)
			offerFile();
		else if (command == REQUEST_DIAGNOSTICS_MENU_ID)
		{
			performApplicationAction(
				RDSApplicationAction::RequestDiagnosticsApplicationAction);
		}
		else if (command == CYCLE_DISPLAY_MENU_ID)
		{
			performApplicationAction(
				RDSApplicationAction::CycleSharedDisplayApplicationAction);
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
		else if (command == BROWSE_REMOTE_FILES_MENU_ID)
		{
			performApplicationAction(
				RDSApplicationAction::BrowseRemoteFilesApplicationAction);
		}
		else if (command == DOWNLOAD_REMOTE_FILE_MENU_ID)
		{
			performApplicationAction(
				RDSApplicationAction::DownloadRemoteFileApplicationAction,
				WindowText(m_commandEdit));
		}
		else if (command == DISCONNECT_MENU_ID)
			disconnectFromRelay();
		else if (command == EXIT_MENU_ID)
			DestroyWindow(m_window);
		else if (command == ABOUT_MENU_ID)
		{
			MessageBoxW(
				m_window,
				L"Native Win32 shell for the Remote Desktop course project.",
				L"About",
				MB_OK | MB_ICONINFORMATION);
		}
		return 0;
	}
	case WM_SIZE:
		layoutControls(LOWORD(longParameter), HIWORD(longParameter));
		if (wordParameter != SIZE_MINIMIZED && m_enterFullscreenOnRestore)
		{
			m_enterFullscreenOnRestore = false;
			setFullscreen(true);
		}
		return 0;
	case WM_ACTIVATE:
		updateFullscreenShortcut(LOWORD(wordParameter) != WA_INACTIVE && HIWORD(wordParameter) == 0);
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	case WM_HOTKEY:
		if (wordParameter == FULLSCREEN_SHORTCUT_ID)
			toggleFullscreen();
		return 0;
	case WM_CTLCOLORSTATIC:
		if (m_viewerStreaming && reinterpret_cast<HWND>(longParameter) == m_sessionHost)
		{
			HDC deviceContext = reinterpret_cast<HDC>(wordParameter);
			SetBkColor(deviceContext, RGB(0, 0, 0));
			return reinterpret_cast<LRESULT>(GetStockObject(BLACK_BRUSH));
		}
		return DefWindowProcW(m_window, message, wordParameter, longParameter);
	case WM_DISPLAYCHANGE:
		if (m_fullscreen)
			resizeFullscreenToMonitor();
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
			handleRelayEvent(*event);
		return 0;
	}
	case RELAY_DATA_OFFER_MESSAGE:
	{
		std::unique_ptr<RDSRelayDataOfferEvent> offerEvent(
			reinterpret_cast<RDSRelayDataOfferEvent *>(longParameter));
		if (offerEvent && m_connectionActive)
			handleDataOffer(offerEvent->sessionId, offerEvent->offer);
		return 0;
	}
	case RELAY_INVITATION_MESSAGE:
	{
		std::unique_ptr<RDSRelayInvitationEvent> invitation(
			reinterpret_cast<RDSRelayInvitationEvent *>(longParameter));
		if (invitation && m_connectionActive)
			handleInvitation(invitation->sessionId, &invitation->invitation);
		else if (invitation && !invitation->invitation.empty())
			SecureZeroMemory(invitation->invitation.data(), invitation->invitation.size());
		return 0;
	}
	case RELAY_CONTROL_MESSAGE:
	{
		std::unique_ptr<RDSRelayControlEvent> controlEvent(
			reinterpret_cast<RDSRelayControlEvent *>(longParameter));
		if (controlEvent && m_connectionActive)
			handleControlMessage(
				controlEvent->messageType,
				controlEvent->sessionId);
		return 0;
	}
	case RELAY_TASK_MESSAGE:
	{
		std::unique_ptr<RDSRelayTaskEvent> taskEvent(
			reinterpret_cast<RDSRelayTaskEvent *>(longParameter));
		if (taskEvent && m_connectionActive)
		{
			handleTaskMessage(
				taskEvent->messageType,
				taskEvent->requestId,
				taskEvent->sessionId,
				taskEvent->payload);
		}
		return 0;
	}
	case WHITEBOARD_STATE_CHANGED_MESSAGE:
		updateWhiteboardControls();
		return 0;
	case WM_DROPFILES:
		if (!m_remoteFiles)
			return DefWindowProcW(m_window, message, wordParameter, longParameter);
		m_remoteFiles->handleShellDrop(m_window, reinterpret_cast<HDROP>(wordParameter));
		return 0;
	case WM_CLOSE:
		if (m_ownerWindow != nullptr && m_role == RDSRelayRole::ServerRelayRole
			&& !m_deviceAccessToken.empty())
			ShowWindow(m_window, SW_HIDE);
		else
			DestroyWindow(m_window);
		return 0;
	case WM_DESTROY:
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
		0, L"STATIC", L"Relay address", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_addressEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"127.0.0.1",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_portLabel = CreateWindowExW(
		0, L"STATIC", L"Port", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_portEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"39090",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_keyLabel = CreateWindowExW(
		0, L"STATIC", L"One-time token", WS_CHILD | WS_VISIBLE,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_keyEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_connectButton = CreateWindowExW(
		0, L"BUTTON",
		m_role == RDSRelayRole::ServerRelayRole ? L"Register" : L"Connect",
		WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONNECT_CONTROL_ID)),
		m_instance,
		nullptr);
	m_controlButton = CreateWindowExW(
		0,
		L"BUTTON",
		nullptr,
		WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONTROL_PERMISSION_ID)),
		m_instance,
		nullptr);
	setControlButtonLabel(m_role == RDSRelayRole::ServerRelayRole ? L"Approve request" : L"Request control");
	m_commandLabel = CreateWindowExW(
		0, L"STATIC", L"Approved command", WS_CHILD,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_commandEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"ver",
		WS_CHILD | WS_TABSTOP | ES_AUTOHSCROLL,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(COMMAND_EDIT_ID)),
		m_instance,
		nullptr);
	m_commandButton = CreateWindowExW(
		0, L"BUTTON", L"Submit / cancel",
		WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
		0, 0, 0, 0, m_window,
		reinterpret_cast<HMENU>(static_cast<INT_PTR>(SUBMIT_COMMAND_ID)),
		m_instance,
		nullptr);
	m_statusLabel = CreateWindowExW(
		0, L"STATIC", L"Disconnected", WS_CHILD | WS_VISIBLE | SS_LEFT,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_sessionHost = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"STATIC", L"Waiting for a remote desktop session...",
		WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | SS_CENTER,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	m_logEdit = CreateWindowExW(
		WS_EX_CLIENTEDGE, L"EDIT", L"",
		WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE
			| ES_AUTOVSCROLL | ES_READONLY,
		0, 0, 0, 0, m_window, nullptr, m_instance, nullptr);
	if (isManagedViewer())
	{
		m_fullscreenButton = CreateWindowExW(
			0, L"BUTTON", SessionUiText(m_instance, IDS_SESSION_ENTER_FULLSCREEN, L"Full screen").c_str(),
			WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
			0, 0, 0, 0, m_window,
			reinterpret_cast<HMENU>(static_cast<INT_PTR>(FULLSCREEN_CONTROL_ID)), m_instance, nullptr);
		if (m_fullscreenButton == nullptr)
			return false;
		ApplyDefaultFont(m_fullscreenButton);
		m_whiteboardButton = CreateWindowExW(0, L"BUTTON",
			SessionUiText(m_instance, IDS_SESSION_WHITEBOARD, L"Whiteboard").c_str(), WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(WHITEBOARD_CONTROL_ID)), m_instance, nullptr);
		m_clearWhiteboardButton = CreateWindowExW(0, L"BUTTON",
			SessionUiText(m_instance, IDS_SESSION_WHITEBOARD_CLEAR, L"Clear whiteboard").c_str(),
			WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(CLEAR_WHITEBOARD_CONTROL_ID)), m_instance, nullptr);
		if (m_whiteboardButton == nullptr || m_clearWhiteboardButton == nullptr)
			return false;
		ApplyDefaultFont(m_whiteboardButton);
		ApplyDefaultFont(m_clearWhiteboardButton);
	}
	if (m_ownerWindow != nullptr && !m_fileOnly)
	{
		std::array<wchar_t, 128> label{};
		LoadStringW(m_instance, IDS_METRICS_OPEN, label.data(), static_cast<int>(label.size()));
		m_detailsButton = CreateWindowExW(0, L"BUTTON", label.data(), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
			0, 0, 0, 0, m_window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(CONNECTION_DETAILS_CONTROL_ID)),
			m_instance, nullptr);
		if (m_detailsButton == nullptr)
			return false;
		ApplyDefaultFont(m_detailsButton);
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
		ApplyDefaultFont(control);
	if (m_controller != nullptr && m_controller->supportsControlToggle())
		ShowWindow(m_controlButton, SW_SHOW);
	if (m_controller != nullptr && m_controller->supportsCommandSubmission())
	{
		ShowWindow(m_commandLabel, SW_SHOW);
		ShowWindow(m_commandEdit, SW_SHOW);
		ShowWindow(m_commandButton, SW_SHOW);
	}
	SendMessageW(m_addressEdit, EM_SETLIMITTEXT, 255, 0);
	SendMessageW(m_portEdit, EM_SETLIMITTEXT, 5, 0);
	SendMessageW(m_keyEdit, EM_SETLIMITTEXT, 64, 0);
	SendMessageW(m_commandEdit, EM_SETLIMITTEXT, 4096, 0);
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

	AppendMenuW(fileMenu, MF_STRING, EXIT_MENU_ID, L"E&xit");
	InsertMenuW(fileMenu, 0, MF_BYPOSITION | MF_STRING, SEND_FILE_MENU_ID, L"&Send file...");
	InsertMenuW(fileMenu, 1, MF_BYPOSITION | MF_STRING, CANCEL_FILE_TASKS_MENU_ID, L"&Cancel transfer / backup");
	InsertMenuW(
		fileMenu,
		1,
		MF_BYPOSITION
			| (m_controller != nullptr && m_controller->supportsApplicationAction(
				RDSApplicationAction::OfferBackupApplicationAction) ? MF_STRING : MF_GRAYED),
		OFFER_BACKUP_MENU_ID,
		L"Create and send &backup...");
	AppendMenuW(sessionMenu, MF_STRING, CONNECT_MENU_ID, L"&Connect / Register");
	AppendMenuW(sessionMenu, MF_STRING, DISCONNECT_MENU_ID, L"&Disconnect");
	if (m_role == RDSRelayRole::ServerRelayRole)
		AppendMenuW(sessionMenu, MF_STRING, REGISTRATION_RECOVERY_MENU_ID, L"Retry registration after Relay loss");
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
		m_role == RDSRelayRole::ServerRelayRole && m_privilegeStatusKnown && !m_isElevated
			? MF_STRING : MF_STRING | MF_GRAYED,
		RESTART_ELEVATED_MENU_ID,
		L"Restart Server as &administrator...");
	AppendMenuW(toolsMenu, MF_SEPARATOR, 0, nullptr);
	if (m_controller != nullptr
		&& m_controller->supportsApplicationAction(RDSApplicationAction::CancelExecutionApplicationAction))
	{
		AppendMenuW(toolsMenu, MF_STRING, CANCEL_EXECUTION_MENU_ID, L"Stop active command / terminal");
	}
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::RequestDiagnosticsApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		REQUEST_DIAGNOSTICS_MENU_ID,
		L"Request &diagnostics...");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::CycleSharedDisplayApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		CYCLE_DISPLAY_MENU_ID,
		L"Next shared &display");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::ToggleRecordingApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		TOGGLE_RECORDING_MENU_ID,
		L"Start / stop &recording...");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::ToggleTerminalApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		TOGGLE_TERMINAL_MENU_ID,
		L"Open / close interactive &terminal");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::BrowseRemoteFilesApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		BROWSE_REMOTE_FILES_MENU_ID,
		L"Browse approved remote &folder");
	AppendMenuW(
		toolsMenu,
		m_controller != nullptr && m_controller->supportsApplicationAction(
			RDSApplicationAction::DownloadRemoteFileApplicationAction)
			? MF_STRING : MF_STRING | MF_GRAYED,
		DOWNLOAD_REMOTE_FILE_MENU_ID,
		L"Download remote path in command box");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		GENERATE_PAIRING_TOKEN_MENU_ID,
		L"&Generate / rotate one-time token");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		COPY_PAIRING_TOKEN_MENU_ID,
		L"&Copy one-time token");
	AppendMenuW(pairingMenu, MF_STRING, SAVE_PAIRING_MENU_ID, L"&Save Relay endpoint securely...");
	AppendMenuW(pairingMenu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(pairingMenu, MF_STRING, VIEW_TRUSTED_DEVICES_MENU_ID, L"&View trusted devices...");
	AppendMenuW(pairingMenu, MF_STRING, REVOKE_TRUSTED_DEVICES_MENU_ID, L"&Revoke all trusted devices...");
	AppendMenuW(pairingMenu, MF_SEPARATOR, 0, nullptr);
	AppendMenuW(pairingMenu, MF_STRING, FORGET_PAIRING_MENU_ID, L"&Forget and revoke pairing");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		ENABLE_STARTUP_MENU_ID,
		L"Enable visible &startup");
	AppendMenuW(
		pairingMenu,
		m_role == RDSRelayRole::ServerRelayRole ? MF_STRING : MF_STRING | MF_GRAYED,
		DISABLE_STARTUP_MENU_ID,
		L"Disable startup");
	AppendMenuW(helpMenu, MF_STRING, ABOUT_MENU_ID, L"&About");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(fileMenu),
		L"&File");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(sessionMenu),
		L"&Session");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(toolsMenu),
		L"&Tools");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(pairingMenu),
		L"&Pairing");
	AppendMenuW(
		applicationMenu,
		MF_POPUP,
		reinterpret_cast<UINT_PTR>(helpMenu),
		L"&Help");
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
	return m_remoteFiles->init(m_sessionHost, m_fileQueueKey, m_filePeerCode, std::move(actions));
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
}

void RDSRelayAppWindow::layoutControls(int width, int height)
{
	if (m_remoteFiles)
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

void RDSRelayAppWindow::layoutFullscreen(int width, int height)
{
	const int stripHeight = scaled(32);
	const int exitWidth = scaled(160);
	MoveWindow(m_fullscreenButton, (std::max)(0, width - exitWidth - scaled(8)), scaled(3),
		exitWidth, scaled(25), TRUE);
	if (m_detailsButton != nullptr)
	{
		MoveWindow(m_detailsButton, (std::max)(0, width - exitWidth - scaled(122)), scaled(3),
			scaled(106), scaled(25), TRUE);
	}
	MoveWindow(m_whiteboardButton, (std::max)(0, width - exitWidth - scaled(292)), scaled(3), scaled(76), scaled(25), TRUE);
	MoveWindow(m_clearWhiteboardButton, (std::max)(0, width - exitWidth - scaled(210)), scaled(3), scaled(82), scaled(25), TRUE);
	const int sessionHeight = (std::max)(0, height - stripHeight);
	MoveWindow(m_sessionHost, 0, stripHeight, width, sessionHeight, TRUE);
	if (m_controller != nullptr)
		m_controller->resize(width, sessionHeight);
}

void RDSRelayAppWindow::updateWhiteboardControls()
{
	if (m_whiteboardButton == nullptr || m_controller == nullptr)
		return;
	const bool available = m_viewerStreaming
		&& m_controller->supportsApplicationAction(RDSApplicationAction::ToggleWhiteboardApplicationAction);
	const bool drawing = available
		&& m_controller->supportsApplicationAction(RDSApplicationAction::ClearWhiteboardApplicationAction);
	const bool opening = available && m_controller->isWhiteboardOpening();
	ShowWindow(m_whiteboardButton, m_viewerStreaming ? SW_SHOWNA : SW_HIDE);
	ShowWindow(m_clearWhiteboardButton, drawing ? SW_SHOWNA : SW_HIDE);
	EnableWindow(m_whiteboardButton, available && !opening);
	const auto label = opening ? SessionUiText(m_instance, IDS_SESSION_WHITEBOARD_OPENING, L"Opening...")
		: SessionUiText(m_instance, drawing ? IDS_SESSION_WHITEBOARD_CLOSE : IDS_SESSION_WHITEBOARD,
			drawing ? L"End whiteboard" : L"Whiteboard");
	SetWindowTextW(m_whiteboardButton, label.c_str());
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
			return;
		}
	}
	SetWindowTextW(m_controlButton, label);
}

bool RDSRelayAppWindow::isManagedViewer() const
{
	return m_ownerWindow != nullptr && m_role == RDSRelayRole::ClientRelayRole && !m_deviceAccessToken.empty() && !m_fileOnly;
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
			m_commandEdit, m_commandButton, m_logEdit})
		{
			ShowWindow(control, SW_HIDE);
		}
		ShowWindow(m_fullscreenButton, SW_SHOW);
		SetWindowTextW(m_fullscreenButton, SessionUiText(m_instance, IDS_SESSION_EXIT_FULLSCREEN, L"Exit full screen").c_str());
		SetWindowLongPtrW(m_window, GWL_STYLE,
			(m_windowedStyle & ~(static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW) | WS_MAXIMIZE)) | WS_POPUP);
		SetWindowLongPtrW(m_sessionHost, GWL_EXSTYLE, m_sessionHostStyle & ~WS_EX_CLIENTEDGE);
		resizeFullscreenToMonitor();
		MarkFullscreenWindow(m_window, true);
	}
	else
	{
		m_fullscreen = false;
		MarkFullscreenWindow(m_window, false);
		SetWindowLongPtrW(m_window, GWL_STYLE, m_windowedStyle);
		SetWindowLongPtrW(m_sessionHost, GWL_EXSTYLE, m_sessionHostStyle);
		SetMenu(m_window, m_windowedMenu);
		m_windowedMenu = nullptr;
		for (HWND control : {m_connectButton, m_statusLabel, m_logEdit})
			ShowWindow(control, SW_SHOW);
		if (m_controller != nullptr && m_controller->supportsControlToggle())
			ShowWindow(m_controlButton, SW_SHOW);
		if (m_controller != nullptr && m_controller->supportsCommandSubmission())
		{
			ShowWindow(m_commandLabel, SW_SHOW);
			ShowWindow(m_commandEdit, SW_SHOW);
			ShowWindow(m_commandButton, SW_SHOW);
		}
		SetWindowTextW(m_fullscreenButton, SessionUiText(m_instance, IDS_SESSION_ENTER_FULLSCREEN, L"Full screen").c_str());
		SetWindowPlacement(m_window, &m_windowedPlacement);
		SetWindowPos(m_window, nullptr, 0, 0, 0, 0,
			SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
	}
	SetWindowPos(m_sessionHost, nullptr, 0, 0, 0, 0,
		SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
	RECT clientArea = {};
	if (GetClientRect(m_window, &clientArea))
		layoutControls(clientArea.right, clientArea.bottom);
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
	updateFullscreenShortcut(false);
	setFullscreen(false);
	ShowWindow(m_fullscreenButton, SW_HIDE);
	updateWhiteboardControls();
	SetWindowTextW(m_sessionHost, L"Waiting for a remote desktop session...");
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
	RDSRdpBackendPolicy backendPolicy = m_backendPolicy;
	if (!IsWindows10OrGreater())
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

	if (m_fileOnly)
		backendPolicy = RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy;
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
	SetWindowTextW(m_connectButton, L"Disconnect");
	appendLog(L"Background connection task started.");
}

void RDSRelayAppWindow::disconnectFromRelay()
{
	KillTimer(m_window, REGISTRATION_RETRY_TIMER_ID);
	m_registrationRetry = 0;
	stopRelaySession();
	setStatus(L"Disconnected");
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
	if (m_remoteFiles)
		m_remoteFiles->setReady(false, false);
	if (m_window != nullptr)
		KillTimer(m_window, DEVICE_ACCESS_RENEWAL_TIMER_ID);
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
	m_recordingActive = false;
	setConnectionControlsEnabled(true);
	const bool server = m_role == RDSRelayRole::ServerRelayRole;
	SetWindowTextW(m_connectButton, server ? L"Register" : L"Connect");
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
	UINT delay = REGISTRATION_RETRY_BASE_DELAY_MILLISECONDS
		<< (std::min)(m_registrationRetry, MAXIMUM_REGISTRATION_RETRIES);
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
	return !m_temporaryAccessConsumed
		&& std::chrono::steady_clock::now() - m_deviceAccessEnabledAt < TEMPORARY_DEVICE_ACCESS_LIFETIME;
}

void RDSRelayAppWindow::renewDeviceAccess()
{
	if (!m_deviceAccessPersistent || !m_registered || !m_connectionActive)
		return;
	const int result = m_connection.rotatePairingToken(m_deviceAccessToken);
	if (result != ERROR_SUCCESS)
		appendLog(HresultMessage(L"Device registration renewal", HRESULT_FROM_WIN32(result)));
}

void RDSRelayAppWindow::restartWithElevation()
{
	if (m_role != RDSRelayRole::ServerRelayRole || !m_privilegeStatusKnown || m_isElevated)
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
	if (m_fileOnly && event.errorCode == WSAEPROTONOSUPPORT)
		setStatus(L"中继或对方客户端需要更新后才能使用远程文件。");
	else if (!m_fileOnly || (event.stage != RDSRelayConnectionStage::ClosingRelayConnectionStage
		&& event.stage != RDSRelayConnectionStage::ClosedRelayConnectionStage))
		setStatus(event.message);
	if (event.type == RDSRelayEventType::RegisteredRelayEventType)
	{
		m_registered = true;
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
			m_temporaryAccessConsumed = true;
		}
		renewDeviceAccess();
		const HRESULT result = m_controller->onPaired(
			&m_connection,
			event.sessionId,
			event.rdpBackend);
		if (FAILED(result))
		{
			appendLog(HresultMessage(L"RDP session setup", result));
			setStatus(result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
				? L"Direct RDP is unavailable. Disconnect, choose Loopback in Session, and pair again."
				: L"RDP session setup failed.");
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
		const std::wstring status = result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)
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
		if (m_remoteFiles && messageType == RDSRelayMessageType::FileListResultRelayMessageType)
			m_remoteFiles->requestFailed(error);
		return;
	}
	const bool fileListResult = m_remoteFiles && messageType == RDSRelayMessageType::FileListResultRelayMessageType;
	const bool fileListError = m_remoteFiles && (messageType == RDSRelayMessageType::TaskErrorRelayMessageType
		|| messageType == RDSRelayMessageType::FileCancelRelayMessageType)
		&& requestId != m_controller->fileProgress().requestId;
	if (!status.empty())
	{
		appendLog(status);
		// The file pane owns its status while a listing refresh is pending.
		if (fileListResult || fileListError)
			SetWindowTextW(m_statusLabel, status.c_str());
		else
			setStatus(status);
	}
	if (result == S_OK && messageType == RDSRelayMessageType::StreamingRelayMessageType
		&& m_role == RDSRelayRole::ClientRelayRole)
	{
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
	if (result == S_OK && messageType == RDSRelayMessageType::StreamingRelayMessageType
		&& isManagedViewer() && !m_viewerStreaming)
	{
		m_viewerStreaming = true;
		SetWindowTextW(m_sessionHost, L"");
		InvalidateRect(m_sessionHost, nullptr, TRUE);
		ShowWindow(m_fullscreenButton, SW_SHOW);
		m_enterFullscreenOnRestore = IsIconic(m_window) != FALSE;
		if (!m_enterFullscreenOnRestore)
			setFullscreen(true);
		updateFullscreenShortcut(GetActiveWindow() == m_window && !IsIconic(m_window));
		updateWhiteboardControls();
	}
}

void RDSRelayAppWindow::handleControlLeaseTimer()
{
	if (m_controller == nullptr || m_stoppingSession)
		return;

	std::wstring status;
	std::wstring nextButtonLabel;
	const HRESULT result = m_controller->updateControlLease(
		&status,
		&nextButtonLabel);
	updateWhiteboardControls();
	if (m_remoteFiles)
		m_remoteFiles->tick();
	if (result == S_FALSE)
		return;
	if (status.empty() && FAILED(result))
		status = HresultMessage(L"Session background task", result);
	appendLog(status);
	setStatus(status);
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
	std::wstring status;
	const HRESULT result = m_controller->submitCommand(WindowText(m_commandEdit), &status);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Command submission", result));
		return;
	}
	appendLog(status);
	setStatus(status);
}

void RDSRelayAppWindow::offerFile()
{
	if (m_controller == nullptr)
		return;
	std::vector<wchar_t> path(32768, L'\0');
	OPENFILENAMEW dialog = {};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = m_window;
	dialog.lpstrFile = path.data();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.lpstrFilter = L"All files\0*.*\0\0";
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	if (!GetOpenFileNameW(&dialog))
		return;
	std::wstring status;
	const HRESULT result = m_controller->offerFile(path.data(), &status);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"File offer", result));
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
	std::wstring sourceDirectory;
	if (!ChooseFolder(m_window, &sourceDirectory))
		return;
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
		return;
	std::wstring status;
	const HRESULT result = m_controller->performApplicationAction(
		RDSApplicationAction::OfferBackupApplicationAction,
		sourceDirectory + L"\n" + archivePath.data(),
		&status);
	if (FAILED(result))
	{
		appendLog(HresultMessage(L"Backup upload", result));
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
		appendLog(HresultMessage(L"Application action", result));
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
	if (!m_recordingActive)
	{
		std::vector<wchar_t> buffer(32768, L'\0');
		OPENFILENAMEW dialog = {};
		dialog.lStructSize = sizeof(dialog);
		dialog.hwndOwner = m_window;
		dialog.lpstrFile = buffer.data();
		dialog.nMaxFile = static_cast<DWORD>(buffer.size());
		dialog.lpstrFilter = L"AVI recording\0*.avi\0\0";
		dialog.lpstrDefExt = L"avi";
		dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT;
		if (!GetSaveFileNameW(&dialog))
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
		appendLog(HresultMessage(L"Session recording", result));
		return;
	}
	m_recordingActive = !m_recordingActive;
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
		startupResult = SetServerStartupEnabled(false);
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
	const HRESULT result = SetServerStartupEnabled(enabled);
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
	const std::wstring line = message + L"\r\n";
	SendMessageW(m_logEdit, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
	SendMessageW(
		m_logEdit,
		EM_REPLACESEL,
		FALSE,
		reinterpret_cast<LPARAM>(line.c_str()));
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
	SetWindowTextW(m_statusLabel, status.c_str());
	if (m_remoteFiles)
		m_remoteFiles->setStatus(status);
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
