/*
 * File: scoped_display_dpi.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Keep presentation geometry in physical pixels across monitor scales.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SCOPED_DISPLAY_DPI_H_
#define REMOTE_SCOPED_DISPLAY_DPI_H_

#include <windows.h>

namespace remote
{
inline int DisplayDpiForWindow(HWND window)
{
	// Windows 10 1607+ / Windows 11
	using RDSGetDpi = UINT (WINAPI *)(HWND);
	static const auto getDpi = reinterpret_cast<RDSGetDpi>(
		GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
	const UINT dpi = getDpi != nullptr ? getDpi(window) : 0;
	if (dpi != 0)
		return static_cast<int>(dpi);
	// Windows 8.1 dynamic Shcore fallback (zero static dependency so Win7/Win8 load cleanly)
	using RDSGetDpiForMonitor = HRESULT (WINAPI *)(HMONITOR, int, UINT *, UINT *);
	static const auto getDpiForMonitor = []() -> RDSGetDpiForMonitor
	{
		const HMODULE shcore = LoadLibraryW(L"Shcore.dll");
		return shcore != nullptr
			? reinterpret_cast<RDSGetDpiForMonitor>(GetProcAddress(shcore, "GetDpiForMonitor"))
			: nullptr;
	}();
	if (getDpiForMonitor != nullptr && window != nullptr)
	{
		const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
		UINT dpiX = 0;
		UINT dpiY = 0;
		if (monitor != nullptr && SUCCEEDED(getDpiForMonitor(monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiY != 0)
			return static_cast<int>(dpiY);
	}
	// Windows 7 / Windows 8 fallback
	const HDC context = GetDC(window);
	if (context == nullptr)
		return 96;
	const int fallback = GetDeviceCaps(context, LOGPIXELSY);
	ReleaseDC(window, context);
	return fallback > 0 ? fallback : 96;
}

class RDSScopedDisplayDpi
{
public:
	RDSScopedDisplayDpi()
	{
		if (const auto setContext = setter())
		{
			m_previous = setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
			if (m_previous == nullptr)
				m_previous = setContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
		}
	}

	~RDSScopedDisplayDpi()
	{
		if (m_previous != nullptr)
			setter()(m_previous);
	}

private:
	RDSScopedDisplayDpi(const RDSScopedDisplayDpi &) = delete;
	RDSScopedDisplayDpi &operator=(const RDSScopedDisplayDpi &) = delete;

	static decltype(&SetThreadDpiAwarenessContext) setter()
	{
		static const auto setContext = reinterpret_cast<decltype(&SetThreadDpiAwarenessContext)>(
			GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
		return setContext;
	}

	DPI_AWARENESS_CONTEXT m_previous = nullptr;
};
}

#endif // REMOTE_SCOPED_DISPLAY_DPI_H_
