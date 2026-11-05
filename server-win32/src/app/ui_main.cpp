/*
 * File: ui_main.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Start the native Server application window.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <string>

#include "app/server_session_controller.h"
#include "remote/relay_app_window.h"

int WINAPI wWinMain(
	HINSTANCE instance,
	HINSTANCE,
	PWSTR commandLine,
	int showCommand)
{
	remote::RDSServerSessionController controller;
	const bool autoConnect = commandLine != nullptr
		&& std::wstring(commandLine) == L"--startup";
	return remote::RunRelayApplication(
		instance,
		showCommand,
		remote::RDSRelayRole::ServerRelayRole,
		&controller,
		autoConnect);
}

