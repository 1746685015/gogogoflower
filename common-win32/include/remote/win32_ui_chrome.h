/*
 * File: win32_ui_chrome.h
 * Purpose: Native Win32 vertically centered rounded Edit controls and hover-tracked owner-draw buttons (Win7+).
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_WIN32_UI_CHROME_H_
#define REMOTE_WIN32_UI_CHROME_H_

#include <windows.h>

namespace remote
{
struct RDSModernEditColors
{
	COLORREF outerBackground = RGB(255, 255, 255);
	COLORREF fill = RGB(255, 255, 255);
	COLORREF border = RGB(203, 213, 225);
	COLORREF hoverBorder = RGB(148, 163, 184);
	COLORREF focusBorder = RGB(37, 99, 235);
	int cornerRadiusDip = 6;
	int horizontalPaddingDip = 10;
	bool readOnlyStyle = false;
};

// Subclasses a single-line Win32 EDIT control (including ES_PASSWORD and ES_READONLY)
// so its text and caret are vertically centered via WM_NCCALCSIZE and framed with a
// crisp DPI-scaled rounded border with hover/focus highlights.
bool InstallModernEditStyle(HWND editControl, const RDSModernEditColors &colors = RDSModernEditColors{});

// Refreshes vertical centering metrics after font or DPI changes on a styled EDIT control.
void RefreshModernEditMetrics(HWND editControl);

// Adds lightweight TrackMouseEvent hover state tracking for owner-drawn buttons.
bool InstallButtonHoverTracking(HWND buttonControl);
bool IsControlHovered(HWND control);
}

#endif // REMOTE_WIN32_UI_CHROME_H_
