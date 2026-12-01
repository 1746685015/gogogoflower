/*
 * File: visual_studio_debugger.h
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Launch the Visual Studio Remote Debugger from the local Windows desktop.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_VISUAL_STUDIO_DEBUGGER_H_
#define REMOTE_VISUAL_STUDIO_DEBUGGER_H_

#include <windows.h>

namespace remote
{
constexpr HRESULT VS_DEBUGGER_REQUIRES_STANDARD_PRIVILEGES = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x0201);

HRESULT StartVisualStudioRemoteDebugger(HWND owner);
}

#endif // REMOTE_VISUAL_STUDIO_DEBUGGER_H_
