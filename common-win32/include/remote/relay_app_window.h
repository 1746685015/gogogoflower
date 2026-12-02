/*
 * File: relay_app_window.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Define the native Win32 Relay connection window.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RELAY_APP_WINDOW_H_
#define REMOTE_RELAY_APP_WINDOW_H_

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "remote/relay_app_controller.h"
#include "remote/relay_connection.h"

namespace remote
{
class RDSRemoteFilesPanel;
class RDSConnectionDetails;
class RDSRelayAppWindow
	: public IRDSRelayConnectionObserver
	, public IRDSRelayDataOfferObserver
	, public IRDSRelayInvitationObserver
	, public IRDSRelayControlObserver
	, public IRDSRelayTaskObserver
{
public:
	RDSRelayAppWindow(
		RDSRelayRole role,
		IRDSRelayApplicationController *controller,
		bool autoConnect);
	virtual ~RDSRelayAppWindow() override;

	int init(HINSTANCE instance, int showCommand);
	int run();
	void setOwnerWindow(HWND ownerWindow);
	void show();
	void close();
	bool isOpen() const;
	bool isRegistered() const;
	bool isConnectionActive() const;
	bool hasAuthenticatedSession() const;
	bool didAuthenticateSession() const;
	bool isTemporaryAccessConsumed() const;
	bool isTemporaryAccessExpired() const;
	bool isDispatching() const;
	unsigned int authLockoutRemainingSeconds() const;
	bool canRevokeControl() const;
	void revokeControl();
	std::wstring status() const;
	const std::wstring &connectionIssue() const { return m_connectionIssue; }
	int configureDeviceAccess(
		const std::wstring &address, std::uint16_t port, const std::wstring &relayToken,
		const std::wstring &bindingKey, const std::wstring &expectedId, bool persistent, bool fileOnly = false);
	virtual void onRelayEvent(const RDSRelayEvent &event) override;
	virtual void onRelayDataOffer(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer) override;
	virtual void onRelayInvitation(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) override;
	virtual void onRelayControlMessage(
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId) override;
	virtual void onRelayTaskMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) override;

private:
	RDSRelayAppWindow(const RDSRelayAppWindow &) = delete;
	RDSRelayAppWindow &operator=(const RDSRelayAppWindow &) = delete;

	static LRESULT CALLBACK windowProcedure(
		HWND window,
		UINT message,
		WPARAM wordParameter,
		LPARAM longParameter);
	LRESULT handleMessage(
		UINT message,
		WPARAM wordParameter,
		LPARAM longParameter);
	bool createControls();
	bool createApplicationMenu();
	bool createRemoteFilesPanel();
	void showConnectionDetails();
	void layoutControls(int width, int height);
	int layoutViewerToolbar(int width);
	void layoutFullscreen(int width, int height);
	void updateWhiteboardControls();
	void updateViewerOptionControls();
	void setControlButtonLabel(const wchar_t *label);
	void toggleFullscreen();
	void setFullscreen(bool fullscreen);
	void toggleDrawer(bool forceExpand = false);
	void updateDrawerVisibility();
	void resizeFullscreenToMonitor();
	void updateFullscreenShortcut(bool active);
	void stopViewerPresentation();
	bool isManagedViewer() const;
	bool isTemporaryAccessAvailable() const;
	void toggleConnection();
	void connectToRelay();
	void disconnectFromRelay();
	void chooseRdpBackend(UINT command);
	void stopRelaySession();
	void toggleRegistrationRecovery();
	void scheduleRegistrationRetry();
	void retryRegistration();
	void renewDeviceAccess();
	void restartWithElevation();
	void handleRelayEvent(const RDSRelayEvent &event);
	void handleDataOffer(
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer);
	void handleInvitation(
		const RDSRelaySessionId &sessionId,
		std::vector<std::uint8_t> *invitation);
	void handleControlMessage(
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId);
	void handleTaskMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload);
	void handleControlLeaseTimer();
	void toggleControlPermission();
	void submitCommand();
	void offerFile();
	void toggleRecording();
	void offerBackup();
	void generatePairingToken();
	void copyPairingToken();
	void viewTrustedDevices();
	void revokeTrustedDevices();
	void savePersistentConnection();
	void forgetPersistentConnection();
	void setStartupEnabled(bool enabled);
	void performApplicationAction(RDSApplicationAction action);
	void performApplicationAction(
		RDSApplicationAction action,
		const std::wstring &argument);
	void appendLog(const std::wstring &message);
	void setConnectionControlsEnabled(bool enabled);
	void setStatus(const std::wstring &status);
	void restoreViewerFocus();
	int scaled(int value) const;

	RDSRelayRole m_role;
	HINSTANCE m_instance;
	HWND m_window;
	HWND m_ownerWindow;
	HWND m_addressLabel;
	HWND m_addressEdit;
	HWND m_portLabel;
	HWND m_portEdit;
	HWND m_keyLabel;
	HWND m_keyEdit;
	HWND m_connectButton;
	HWND m_controlButton;
	HWND m_commandLabel;
	HWND m_commandEdit;
	HWND m_commandButton;
	HWND m_statusLabel;
	HWND m_sessionHost;
	HWND m_logEdit;
	HWND m_fullscreenButton;
	HWND m_whiteboardButton = nullptr;
	HWND m_clearWhiteboardButton = nullptr;
	HWND m_detailsButton = nullptr;
	HWND m_quickFileButton = nullptr;
	HWND m_quickDisplayButton = nullptr;
	HWND m_quickTerminalButton = nullptr;
	HWND m_qualityButton = nullptr;
	HWND m_wallpaperButton = nullptr;
	HWND m_cursorButton = nullptr;
	HWND m_drawerButton = nullptr;
	bool m_drawerExpanded = false;
	HMENU m_sessionMenu;
	HMENU m_windowedMenu;
	WINDOWPLACEMENT m_windowedPlacement;
	LONG_PTR m_windowedStyle;
	LONG_PTR m_sessionHostStyle;
	HFONT m_uiFont = nullptr;
	int m_dpi;
	RDSRelayConnection m_connection;
	IRDSRelayApplicationController *m_controller;
	bool m_autoConnect;
	RDSRdpBackendPolicy m_backendPolicy;
	bool m_isElevated;
	bool m_privilegeStatusKnown;
	bool m_elevationPending;
	bool m_stoppingSession;
	bool m_connectionActive;
	std::wstring m_connectionIssue;
	bool m_authenticatedSession = false;
	bool m_didAuthenticateSession = false;
	bool m_registered;
	bool m_registrationAttempted;
	bool m_registrationRecoveryEnabled;
	bool m_viewerStreaming;
	bool m_fullscreen;
	bool m_enterFullscreenOnRestore;
	bool m_fullscreenShortcutRegistered;
	unsigned int m_registrationRetry;
	std::wstring m_registeredRelayAddress;
	std::uint16_t m_registeredRelayPort;
	std::wstring m_deviceAccessToken;
	std::wstring m_fileQueueKey;
	std::wstring m_filePeerCode;
	bool m_deviceAccessPersistent;
	bool m_fileOnly;
	bool m_temporaryAccessConsumed;
	unsigned int m_dispatchDepth = 0;
	std::chrono::steady_clock::time_point m_deviceAccessEnabledAt;
	std::unique_ptr<RDSRemoteFilesPanel> m_remoteFiles;
	std::unique_ptr<RDSConnectionDetails> m_connectionDetails;
};

int RunRelayApplication(
	HINSTANCE instance,
	int showCommand,
	RDSRelayRole role,
	IRDSRelayApplicationController *controller,
	bool autoConnect = false);
}

#endif // REMOTE_RELAY_APP_WINDOW_H_

