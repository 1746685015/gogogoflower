/*
 * File: ui_main.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Start the native Client application window.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include "app/client_session_controller.h"
#include "remote/relay_app_window.h"

int WINAPI wWinMain(
	HINSTANCE instance,
	HINSTANCE,
	PWSTR,
	int showCommand)
{
	remote::RDSClientSessionController controller;
	return remote::RunRelayApplication(
		instance,
		showCommand,
		remote::RDSRelayRole::ClientRelayRole,
		&controller);
}

