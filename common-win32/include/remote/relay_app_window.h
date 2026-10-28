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

#include <cstdint>
#include <string>

#include "remote/relay_connection.h"

namespace remote
{
class RDSRelayAppWindow : public IRDSRelayConnectionObserver
{
public:
	explicit RDSRelayAppWindow(RDSRelayRole role);
	virtual ~RDSRelayAppWindow() override;

	int init(HINSTANCE instance, int showCommand);
	int run();
	virtual void onRelayEvent(const RDSRelayEvent &event) override;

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
	void layoutControls(int width, int height);
	void toggleConnection();
	void connectToRelay();
	void disconnectFromRelay();
	void handleRelayEvent(const RDSRelayEvent &event);
	void appendLog(const std::wstring &message);
	void setConnectionControlsEnabled(bool enabled);
	void setStatus(const std::wstring &status);
	int scaled(int value) const;

	RDSRelayRole m_role;
	HINSTANCE m_instance;
	HWND m_window;
	HWND m_addressLabel;
	HWND m_addressEdit;
	HWND m_portLabel;
	HWND m_portEdit;
	HWND m_keyLabel;
	HWND m_keyEdit;
	HWND m_connectButton;
	HWND m_statusLabel;
	HWND m_logEdit;
	int m_dpi;
	RDSRelayConnection m_connection;
};

int RunRelayApplication(
	HINSTANCE instance,
	int showCommand,
	RDSRelayRole role);
}

#endif // REMOTE_RELAY_APP_WINDOW_H_

