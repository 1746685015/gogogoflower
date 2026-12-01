/*
 * File: relay_app_controller.cpp
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Provide the shared Relay application controller interface destructor.
 * SPDX-License-Identifier: MIT
 */

#include "remote/relay_app_controller.h"

namespace remote
{
IRDSRelayApplicationController::~IRDSRelayApplicationController() = default;

bool IRDSRelayApplicationController::canRevokeControl() const
{
	return false;
}

bool IRDSRelayApplicationController::supportsManagedFiles() const
{
	return false;
}

HRESULT IRDSRelayApplicationController::beginFileJob(const RDSFileJob &, std::uint64_t *, std::wstring *)
{
	return E_NOTIMPL;
}

RDSFileProgress IRDSRelayApplicationController::fileProgress() const
{
	return {};
}

RDSConnectionCounters IRDSRelayApplicationController::kcpCounters() const
{
	return {};
}

HWND IRDSRelayApplicationController::viewerSurface() const
{
	return nullptr;
}

bool IRDSRelayApplicationController::isWhiteboardOpening() const
{
	return false;
}

long IRDSRelayApplicationController::viewerColorDepth() const
{
	return 16;
}

bool IRDSRelayApplicationController::isRemoteWallpaperHidden() const
{
	return false;
}

RDSViewerCursorMode IRDSRelayApplicationController::cursorMode() const
{
	return RDSViewerCursorMode::StandardCursorMode;
}

bool IRDSRelayApplicationController::isDotCursorEnabled() const
{
	return cursorMode() != RDSViewerCursorMode::StandardCursorMode;
}

void IRDSRelayApplicationController::setDeviceAccessPolicy(
	bool, std::chrono::steady_clock::time_point)
{
}

unsigned int IRDSRelayApplicationController::authLockoutRemainingSeconds() const
{
	return 0;
}

bool IRDSRelayApplicationController::hasAuthenticatedDeviceSession() const
{
	return false;
}

bool IRDSRelayApplicationController::isTemporaryAccessConsumed() const
{
	return false;
}
}
