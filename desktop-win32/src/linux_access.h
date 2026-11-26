/*
 * File: linux_access.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Open a direct OpenSSH session for a Linux target.
 * SPDX-License-Identifier: MIT
 */

#ifndef DESKTOP_WIN32_LINUX_ACCESS_H_
#define DESKTOP_WIN32_LINUX_ACCESS_H_

#include <windows.h>

namespace remote
{
void ShowLinuxAccessDialog(HWND owner, HINSTANCE instance);
}

#endif // DESKTOP_WIN32_LINUX_ACCESS_H_
