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
HRESULT StartVisualStudioRemoteDebugger(HWND owner);
}

#endif // REMOTE_VISUAL_STUDIO_DEBUGGER_H_
