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
