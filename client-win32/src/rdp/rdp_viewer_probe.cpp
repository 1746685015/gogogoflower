/*
 * File: rdp_viewer_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Viewer feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_probe.h"

#include <windows.h>
#include <commctrl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "remote/scoped_bstr.h"

namespace remote
{
struct RDSViewerCursorSharedState
{
	std::atomic<int> refCount{1};
	std::atomic<bool> alive{true};
	std::atomic<int> mode{static_cast<int>(RDSViewerCursorMode::HiddenLocalCursorMode)};
	std::atomic<HWND> hostWindow{nullptr};
	std::atomic<HCURSOR> dotCursor{nullptr};
	std::atomic<HCURSOR> hiddenCursor{nullptr};
	std::atomic<int> hostCursorKind{static_cast<int>(RDSHostCursorKind::UnknownHostCursorKind)};
	std::atomic<bool> hostCursorHidden{false};
	// 0 = unknown, 1 = opaque arrow, 2 = non-arrow (I-beam/hand/resize/etc.), 3 = null/hidden
	std::atomic<int> observedRemoteKind{0};
	std::atomic<ULONGLONG> lastFocusRestoreTick{0};

	HCURSOR stdArrow = LoadCursorW(nullptr, IDC_ARROW);
	HCURSOR stdAppStarting = LoadCursorW(nullptr, IDC_APPSTARTING);
	HCURSOR stdIBeam = LoadCursorW(nullptr, IDC_IBEAM);
	HCURSOR stdHand = LoadCursorW(nullptr, IDC_HAND);
	HCURSOR stdSizeWE = LoadCursorW(nullptr, IDC_SIZEWE);
	HCURSOR stdSizeNS = LoadCursorW(nullptr, IDC_SIZENS);
	HCURSOR stdSizeNWSE = LoadCursorW(nullptr, IDC_SIZENWSE);
	HCURSOR stdSizeNESW = LoadCursorW(nullptr, IDC_SIZENESW);
	HCURSOR stdWait = LoadCursorW(nullptr, IDC_WAIT);
	HCURSOR stdSizeAll = LoadCursorW(nullptr, IDC_SIZEALL);
	HCURSOR stdCross = LoadCursorW(nullptr, IDC_CROSS);

	void addRef()
	{
		refCount.fetch_add(1, std::memory_order_relaxed);
	}

	void release()
	{
		if (refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
			delete this;
	}
};
}

namespace
{
using RDSAtlAxWinInitFunction = BOOL (WINAPI *)();
using RDSAtlAxGetControlFunction = HRESULT (WINAPI *)(HWND, IUnknown **);
constexpr UINT_PTR VIEWER_HOST_SUBCLASS_ID = 1U;
constexpr UINT_PTR VIEWER_CURSOR_SUBCLASS_ID = 2U;
constexpr UINT VIEWER_RESTORE_FOCUS_MESSAGE = WM_APP + 0x61U;
constexpr int OBSERVED_CURSOR_UNKNOWN = 0;
constexpr int OBSERVED_CURSOR_OPAQUE_ARROW = 1;
constexpr int OBSERVED_CURSOR_NON_ARROW = 2;
constexpr int OBSERVED_CURSOR_NULL = 3;

std::mutex g_bootstrapMutex;
std::atomic<HWND> g_bootstrapTarget{nullptr};
std::atomic<remote::RDSViewerCursorSharedState *> g_bootstrapState{nullptr};
std::atomic<bool> g_bootstrapInstalled{false};

int ClassifyCursorHandle(const remote::RDSViewerCursorSharedState *state, HCURSOR cursor)
{
	if (cursor == nullptr)
		return OBSERVED_CURSOR_NULL;
	if (state != nullptr)
	{
		if (cursor == state->stdArrow || cursor == state->stdAppStarting)
			return OBSERVED_CURSOR_OPAQUE_ARROW;
		if (cursor == state->stdIBeam || cursor == state->stdHand
			|| cursor == state->stdSizeWE || cursor == state->stdSizeNS
			|| cursor == state->stdSizeNWSE || cursor == state->stdSizeNESW
			|| cursor == state->stdWait || cursor == state->stdSizeAll
			|| cursor == state->stdCross)
		{
			return OBSERVED_CURSOR_NON_ARROW;
		}
	}
	ICONINFO iconInfo{};
	if (!GetIconInfo(cursor, &iconInfo))
		return OBSERVED_CURSOR_NON_ARROW;
	bool isOpaqueArrow = false;
	if (iconInfo.hbmColor != nullptr)
	{
		BITMAP bitmap{};
		if (GetObjectW(iconInfo.hbmColor, sizeof(bitmap), &bitmap) == sizeof(bitmap)
			&& bitmap.bmWidth > 0 && bitmap.bmHeight > 0)
		{
			const DWORD margin = (std::max)(4UL, static_cast<DWORD>(bitmap.bmWidth / 6));
			isOpaqueArrow = iconInfo.xHotspot <= margin && iconInfo.yHotspot <= margin;
		}
	}
	if (iconInfo.hbmMask != nullptr)
		DeleteObject(iconInfo.hbmMask);
	if (iconInfo.hbmColor != nullptr)
		DeleteObject(iconInfo.hbmColor);
	return isOpaqueArrow ? OBSERVED_CURSOR_OPAQUE_ARROW : OBSERVED_CURSOR_NON_ARROW;
}

HCURSOR ResolveDesiredCursor(const remote::RDSViewerCursorSharedState *state, bool *letNativeHandle)
{
	*letNativeHandle = true;
	if (state == nullptr || !state->alive.load(std::memory_order_acquire))
		return nullptr;

	const auto mode = static_cast<remote::RDSViewerCursorMode>(state->mode.load(std::memory_order_acquire));
	if (mode == remote::RDSViewerCursorMode::StandardCursorMode)
		return nullptr;

	const HCURSOR dot = state->dotCursor.load(std::memory_order_acquire);
	const HCURSOR hidden = state->hiddenCursor.load(std::memory_order_acquire);
	if (mode == remote::RDSViewerCursorMode::DotCursorMode)
	{
		if (dot != nullptr)
		{
			*letNativeHandle = false;
			return dot;
		}
		return nullptr;
	}

	// Smooth Single-Cursor Mode (HiddenLocalCursorMode):
	// - When the host confirms its system cursors are hidden ("1H1"), render the exact matching
	//   native 144Hz local cursor (Arrow/IBeam/Hand/Resize/Wait/Cross, or Dot for custom cursors)
	//   for 0ms zero-lag smoothness with ZERO duplicate trailing host arrow.
	// - When connected to an older host without "1H1" support, fall back to hiding the local arrow
	//   on the desktop while preserving crisp native I-beam/Hand/Resize cursors inside apps.
	const bool hostHidden = state->hostCursorHidden.load(std::memory_order_acquire);
	const auto hostKind = static_cast<remote::RDSHostCursorKind>(
		state->hostCursorKind.load(std::memory_order_acquire));
	if (hostKind != remote::RDSHostCursorKind::UnknownHostCursorKind || hostHidden)
	{
		switch (hostKind)
		{
		case remote::RDSHostCursorKind::UnknownHostCursorKind:
		case remote::RDSHostCursorKind::ArrowHostCursorKind:
		{
			const HCURSOR arrowOrHidden = hostHidden ? state->stdArrow : hidden;
			if (arrowOrHidden != nullptr)
			{
				*letNativeHandle = false;
				return arrowOrHidden;
			}
			return nullptr;
		}
		case remote::RDSHostCursorKind::IBeamHostCursorKind:
			if (state->stdIBeam != nullptr)
			{
				*letNativeHandle = false;
				return state->stdIBeam;
			}
			return nullptr;
		case remote::RDSHostCursorKind::HandHostCursorKind:
			if (state->stdHand != nullptr)
			{
				*letNativeHandle = false;
				return state->stdHand;
			}
			return nullptr;
		case remote::RDSHostCursorKind::SizeWEHostCursorKind:
			if (state->stdSizeWE != nullptr)
			{
				*letNativeHandle = false;
				return state->stdSizeWE;
			}
			return nullptr;
		case remote::RDSHostCursorKind::SizeNSHostCursorKind:
			if (state->stdSizeNS != nullptr)
			{
				*letNativeHandle = false;
				return state->stdSizeNS;
			}
			return nullptr;
		case remote::RDSHostCursorKind::SizeNWSEHostCursorKind:
			if (state->stdSizeNWSE != nullptr)
			{
				*letNativeHandle = false;
				return state->stdSizeNWSE;
			}
			return nullptr;
		case remote::RDSHostCursorKind::SizeNESWHostCursorKind:
			if (state->stdSizeNESW != nullptr)
			{
				*letNativeHandle = false;
				return state->stdSizeNESW;
			}
			return nullptr;
		case remote::RDSHostCursorKind::WaitHostCursorKind:
			if (state->stdWait != nullptr)
			{
				*letNativeHandle = false;
				return state->stdWait;
			}
			return nullptr;
		case remote::RDSHostCursorKind::SizeAllHostCursorKind:
			if (state->stdSizeAll != nullptr)
			{
				*letNativeHandle = false;
				return state->stdSizeAll;
			}
			return nullptr;
		case remote::RDSHostCursorKind::CrossHostCursorKind:
			if (state->stdCross != nullptr)
			{
				*letNativeHandle = false;
				return state->stdCross;
			}
			return nullptr;
		case remote::RDSHostCursorKind::OtherHostCursorKind:
		default:
			if (dot != nullptr)
			{
				*letNativeHandle = false;
				return dot;
			}
			return nullptr;
		}
	}

	// Client-side fallback when connected to an older host without RDSOpt cursor sync.
	const int observed = state->observedRemoteKind.load(std::memory_order_acquire);
	if (observed == OBSERVED_CURSOR_NON_ARROW)
	{
		*letNativeHandle = true;
		return nullptr;
	}
	if (observed == OBSERVED_CURSOR_NULL && dot != nullptr)
	{
		*letNativeHandle = false;
		return dot;
	}
	if (hidden != nullptr)
	{
		*letNativeHandle = false;
		return hidden;
	}
	return nullptr;
}

bool IsPointerOverViewerSurface(HWND window, HWND hostWindow)
{
	if (hostWindow == nullptr)
		return false;
	if (GetCapture() == window)
		return true;
	POINT point{};
	if (!GetCursorPos(&point))
		return false;
	const HWND target = WindowFromPoint(point);
	return target != nullptr && (target == hostWindow || IsChild(hostWindow, target));
}

LRESULT CALLBACK RemoteChildSubclassProc(
	HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
	UINT_PTR subclassId, DWORD_PTR referenceData)
{
	auto *state = reinterpret_cast<remote::RDSViewerCursorSharedState *>(referenceData);
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &RemoteChildSubclassProc, subclassId);
		const LRESULT result = DefSubclassProc(window, message, wordParameter, longParameter);
		if (state != nullptr)
			state->release();
		return result;
	}
	if (state == nullptr || !state->alive.load(std::memory_order_acquire))
		return DefSubclassProc(window, message, wordParameter, longParameter);

	if (message == WM_SETCURSOR)
	{
		if (LOWORD(longParameter) != HTCLIENT)
			return DefSubclassProc(window, message, wordParameter, longParameter);

		bool letNativeHandle = true;
		const HCURSOR desired = ResolveDesiredCursor(state, &letNativeHandle);
		if (!letNativeHandle && desired != nullptr)
		{
			// Swallow WM_SETCURSOR before IHWindowClass / OPWindowClass runs SetCursor(bigArrow).
			SetCursor(desired);
			return TRUE;
		}

		const LRESULT result = DefSubclassProc(window, message, wordParameter, longParameter);
		if (static_cast<remote::RDSViewerCursorMode>(state->mode.load(std::memory_order_acquire))
				== remote::RDSViewerCursorMode::HiddenLocalCursorMode
			&& state->hostCursorKind.load(std::memory_order_acquire)
				== static_cast<int>(remote::RDSHostCursorKind::UnknownHostCursorKind))
		{
			const HCURSOR after = GetCursor();
			const HCURSOR dot = state->dotCursor.load(std::memory_order_acquire);
			const HCURSOR hidden = state->hiddenCursor.load(std::memory_order_acquire);
			if (after != dot && after != hidden)
			{
				const int kind = ClassifyCursorHandle(state, after);
				state->observedRemoteKind.store(kind, std::memory_order_release);
				if (kind == OBSERVED_CURSOR_OPAQUE_ARROW && hidden != nullptr)
					SetCursor(hidden);
				else if (kind == OBSERVED_CURSOR_NULL && dot != nullptr)
					SetCursor(dot);
			}
		}
		return result;
	}

	if (message == WM_MOUSEMOVE)
	{
		// Automatically return input focus to RDPViewer when the mouse re-enters from a toolbar button,
		// so IHWindowClass resumes remote mouse tracking immediately without requiring an extra click.
		const HWND hostWindow = state->hostWindow.load(std::memory_order_acquire);
		if (hostWindow != nullptr)
		{
			const HWND root = GetAncestor(hostWindow, GA_ROOT);
			if (root != nullptr && GetForegroundWindow() == root)
			{
				const HWND focused = GetFocus();
				const bool viewerHasFocus = focused != nullptr
					&& (focused == window || focused == hostWindow || IsChild(hostWindow, focused));
				if (!viewerHasFocus)
				{
					bool allowAutoFocus = (focused == nullptr);
					if (!allowAutoFocus)
					{
						wchar_t focusClass[32] = {};
						if (GetClassNameW(focused, focusClass, static_cast<int>(std::size(focusClass))) > 0)
						{
							allowAutoFocus = _wcsicmp(focusClass, L"Edit") != 0
								&& _wcsicmp(focusClass, L"ComboBox") != 0
								&& _wcsicmp(focusClass, L"RichEdit20W") != 0
								&& _wcsicmp(focusClass, L"SysListView32") != 0;
						}
					}
					if (allowAutoFocus)
					{
						const ULONGLONG now = GetTickCount64();
						ULONGLONG previous = state->lastFocusRestoreTick.load(std::memory_order_relaxed);
						if (now - previous >= 100U
							&& state->lastFocusRestoreTick.compare_exchange_strong(previous, now))
						{
							PostMessageW(hostWindow, VIEWER_RESTORE_FOCUS_MESSAGE, 0, 0);
						}
					}
				}
			}
		}
	}

	const auto mode = static_cast<remote::RDSViewerCursorMode>(state->mode.load(std::memory_order_acquire));
	if (mode == remote::RDSViewerCursorMode::StandardCursorMode)
		return DefSubclassProc(window, message, wordParameter, longParameter);

	const HCURSOR before = GetCursor();
	const LRESULT result = DefSubclassProc(window, message, wordParameter, longParameter);
	const HCURSOR after = GetCursor();
	const HCURSOR dot = state->dotCursor.load(std::memory_order_acquire);
	const HCURSOR hidden = state->hiddenCursor.load(std::memory_order_acquire);

	if (after != before && after != dot && after != hidden)
	{
		// mstscax just applied a remote pointer-shape PDU (e.g. via queued PostMessage WM_USER+X).
		state->observedRemoteKind.store(ClassifyCursorHandle(state, after), std::memory_order_release);
	}

	bool letNativeHandle = true;
	const HCURSOR desired = ResolveDesiredCursor(state, &letNativeHandle);
	if (!letNativeHandle && desired != nullptr && after != desired
		&& (after != before || message == WM_MOUSEMOVE))
	{
		if (IsPointerOverViewerSurface(window, state->hostWindow.load(std::memory_order_acquire)))
			SetCursor(desired);
	}
	return result;
}

bool InstallSubclassOnCurrentThread(HWND child, remote::RDSViewerCursorSharedState *state)
{
	if (child == nullptr || state == nullptr)
		return false;
	DWORD_PTR existingRef = 0;
	if (GetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID, &existingRef))
	{
		if (existingRef == reinterpret_cast<DWORD_PTR>(state))
			return true;
		// Replace an older state reference from a prior lifecycle cleanly on the owning thread.
		state->addRef();
		if (SetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID,
			reinterpret_cast<DWORD_PTR>(state)))
		{
			if (existingRef != 0)
				reinterpret_cast<remote::RDSViewerCursorSharedState *>(existingRef)->release();
			return true;
		}
		state->release();
		return false;
	}
	state->addRef();
	if (SetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(state)))
	{
		return true;
	}
	state->release();
	return false;
}

LRESULT CALLBACK BootstrapSubclassHookProc(int code, WPARAM wordParameter, LPARAM longParameter)
{
	if (code == HC_ACTION && longParameter != 0)
	{
		const auto *call = reinterpret_cast<const CWPSTRUCT *>(longParameter);
		const HWND target = g_bootstrapTarget.load(std::memory_order_acquire);
		auto *state = g_bootstrapState.load(std::memory_order_acquire);
		if (target != nullptr && state != nullptr && call->hwnd == target
			&& !g_bootstrapInstalled.load(std::memory_order_acquire))
		{
			if (InstallSubclassOnCurrentThread(target, state))
				g_bootstrapInstalled.store(true, std::memory_order_release);
		}
	}
	return CallNextHookEx(nullptr, code, wordParameter, longParameter);
}

bool BootstrapCrossThreadSubclass(HWND child, DWORD childThread, remote::RDSViewerCursorSharedState *state)
{
	if (child == nullptr || childThread == 0 || state == nullptr)
		return false;
	std::lock_guard<std::mutex> lock(g_bootstrapMutex);
	g_bootstrapInstalled.store(false, std::memory_order_release);
	g_bootstrapTarget.store(child, std::memory_order_release);
	g_bootstrapState.store(state, std::memory_order_release);
	const HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, &BootstrapSubclassHookProc, nullptr, childThread);
	if (hook != nullptr)
	{
		SendMessageTimeoutW(child, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 100, nullptr);
		UnhookWindowsHookEx(hook);
	}
	const bool installed = g_bootstrapInstalled.load(std::memory_order_acquire);
	g_bootstrapTarget.store(nullptr, std::memory_order_release);
	g_bootstrapState.store(nullptr, std::memory_order_release);
	return installed;
}

int QueryNativeCursorSize(HWND referenceWindow)
{
	UINT dpi = 96U;
	if (const HMODULE user32 = GetModuleHandleW(L"user32.dll"); user32 != nullptr)
	{
		using GetDpiForWindowFn = UINT (WINAPI *)(HWND);
		using GetSystemMetricsForDpiFn = int (WINAPI *)(int, UINT);
		const auto getDpi = reinterpret_cast<GetDpiForWindowFn>(
			GetProcAddress(user32, "GetDpiForWindow"));
		if (getDpi != nullptr && referenceWindow != nullptr)
		{
			const UINT windowDpi = getDpi(referenceWindow);
			if (windowDpi >= 96U)
				dpi = windowDpi;
		}
		const auto getMetricForDpi = reinterpret_cast<GetSystemMetricsForDpiFn>(
			GetProcAddress(user32, "GetSystemMetricsForDpi"));
		if (getMetricForDpi != nullptr)
		{
			const int size = getMetricForDpi(SM_CXCURSOR, dpi);
			if (size >= 32 && size <= 128)
				return size;
		}
	}
	const int fallback = GetSystemMetrics(SM_CXCURSOR);
	return (fallback >= 32 && fallback <= 128) ? fallback : 32;
}

HCURSOR CreateTransparentCursor(int size)
{
	size = (std::max)(32, (std::min)(size, 128));
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = size;
	info.bmiHeader.biHeight = -size;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;

	void *bits = nullptr;
	const HDC screen = GetDC(nullptr);
	const HBITMAP colorBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (screen != nullptr)
		ReleaseDC(nullptr, screen);
	if (colorBitmap == nullptr || bits == nullptr)
	{
		if (colorBitmap != nullptr)
			DeleteObject(colorBitmap);
		return nullptr;
	}
	std::memset(bits, 0, static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4U);

	const int maskStride = ((size + 15) / 16) * 2;
	std::vector<std::uint8_t> maskBytes(static_cast<std::size_t>(maskStride * size), 0xFFU);
	const HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, maskBytes.data());
	HCURSOR cursor = nullptr;
	if (maskBitmap != nullptr)
	{
		ICONINFO iconInfo{};
		iconInfo.fIcon = FALSE;
		iconInfo.xHotspot = 0;
		iconInfo.yHotspot = 0;
		iconInfo.hbmMask = maskBitmap;
		iconInfo.hbmColor = colorBitmap;
		cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
		DeleteObject(maskBitmap);
	}
	DeleteObject(colorBitmap);
	return cursor;
}

HCURSOR CreateMinimalDotCursor(int size)
{
	size = (std::max)(32, (std::min)(size, 128));
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = size;
	info.bmiHeader.biHeight = -size;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;

	void *bits = nullptr;
	const HDC screen = GetDC(nullptr);
	const HBITMAP colorBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (screen != nullptr)
		ReleaseDC(nullptr, screen);
	if (colorBitmap == nullptr || bits == nullptr)
	{
		if (colorBitmap != nullptr)
			DeleteObject(colorBitmap);
		return nullptr;
	}

	auto *pixels = static_cast<std::uint32_t *>(bits);
	// Build at the OS native cursor size (32/40/48/64) so Windows never stretches or blurs the dot.
	const int maskStride = ((size + 15) / 16) * 2;
	std::vector<std::uint8_t> maskBytes(static_cast<std::size_t>(maskStride * size), 0xFFU);
	const int hot = size / 2;
	const double scale = static_cast<double>(size) / 32.0;
	const double innerRadiusSq = (2.2 * scale) * (2.2 * scale);
	const double outerRadiusSq = (3.5 * scale) * (3.5 * scale);
	for (int y = 0; y < size; ++y)
	{
		for (int x = 0; x < size; ++x)
		{
			const double dx = static_cast<double>(x - hot);
			const double dy = static_cast<double>(y - hot);
			const double distSq = dx * dx + dy * dy;
			const std::size_t idx = static_cast<std::size_t>(y * size + x);
			if (distSq <= innerRadiusSq)
			{
				// High-contrast dark center (BGRA) for bright pages like WPS / Word.
				pixels[idx] = 0xFF0F172AU;
				maskBytes[static_cast<std::size_t>(y * maskStride + (x / 8))] &=
					static_cast<std::uint8_t>(~(0x80U >> (x % 8)));
			}
			else if (distSq <= outerRadiusSq)
			{
				// Crisp white halo so the dot stays sharp on dark or solid-black desktops.
				pixels[idx] = 0xFFFFFFFFU;
				maskBytes[static_cast<std::size_t>(y * maskStride + (x / 8))] &=
					static_cast<std::uint8_t>(~(0x80U >> (x % 8)));
			}
			else
			{
				pixels[idx] = 0x00000000U;
			}
		}
	}

	const HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, maskBytes.data());
	HCURSOR cursor = nullptr;
	if (maskBitmap != nullptr)
	{
		ICONINFO iconInfo{};
		iconInfo.fIcon = FALSE;
		iconInfo.xHotspot = static_cast<DWORD>(hot);
		iconInfo.yHotspot = static_cast<DWORD>(hot);
		iconInfo.hbmMask = maskBitmap;
		iconInfo.hbmColor = colorBitmap;
		cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
		DeleteObject(maskBitmap);
	}
	DeleteObject(colorBitmap);
	return cursor;
}

HMODULE LoadSystemAtl()
{
	std::array<wchar_t, MAX_PATH> systemDirectory = {};
	const UINT length = GetSystemDirectoryW(
		systemDirectory.data(),
		static_cast<UINT>(systemDirectory.size()));
	if (length == 0 || length >= systemDirectory.size())
		return nullptr;

	std::wstring atlPath(systemDirectory.data(), length);
	atlPath += L"\\atl.dll";
	return LoadLibraryW(atlPath.c_str());
}
}

namespace remote
{
RECT FitViewerToViewport(const SIZE &viewport, const SIZE &desktop)
{
	if (viewport.cx <= 0 || viewport.cy <= 0)
		return RECT{};
	if (desktop.cx <= 0 || desktop.cy <= 0)
		return RECT{0, 0, viewport.cx, viewport.cy};

	const std::int64_t widthTimesDesktopHeight = static_cast<std::int64_t>(viewport.cx) * desktop.cy;
	const std::int64_t heightTimesDesktopWidth = static_cast<std::int64_t>(viewport.cy) * desktop.cx;
	SIZE fitted = viewport;
	if (widthTimesDesktopHeight <= heightTimesDesktopWidth)
		fitted.cy = (std::max)(1L, static_cast<LONG>(widthTimesDesktopHeight / desktop.cx));
	else
		fitted.cx = (std::max)(1L, static_cast<LONG>(heightTimesDesktopWidth / desktop.cy));
	const LONG left = (viewport.cx - fitted.cx) / 2;
	const LONG top = (viewport.cy - fitted.cy) / 2;
	return RECT{left, top, left + fitted.cx, top + fitted.cy};
}

RDSViewerProbe::RDSViewerProbe()
	: m_viewer()
	, m_connectionPoint()
	, m_events()
	, m_eventCookie(0)
	, m_atlModule(nullptr)
	, m_hostWindow(nullptr)
	, m_isConnected(false)
	, m_smartSizingEnabled(true)
	, m_colorDepth(16)
	, m_cursorMode(RDSViewerCursorMode::HiddenLocalCursorMode)
	, m_hostCursorKind(RDSHostCursorKind::UnknownHostCursorKind)
	, m_hostCursorHidden(false)
	, m_cursorPixelSize(0)
	, m_dotCursor(nullptr)
	, m_hiddenCursor(nullptr)
	, m_retiredCursors()
	, m_subclassedChildren()
	, m_cursorState(nullptr)
{
}

RDSViewerProbe::~RDSViewerProbe()
{
	disconnect();
	if (m_dotCursor != nullptr)
	{
		DestroyIcon(m_dotCursor);
		m_dotCursor = nullptr;
	}
	if (m_hiddenCursor != nullptr)
	{
		DestroyIcon(m_hiddenCursor);
		m_hiddenCursor = nullptr;
	}
	for (HCURSOR retired : m_retiredCursors)
	{
		if (retired != nullptr)
			DestroyIcon(retired);
	}
	m_retiredCursors.clear();
}

HRESULT RDSViewerProbe::init()
{
	if (m_viewer)
		return S_OK;

	HRESULT result = CoCreateInstance(
		__uuidof(RDPViewer),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(m_viewer.ReleaseAndGetAddressOf()));
	if (SUCCEEDED(result))
		result = configureViewer();
	if (FAILED(result))
		disconnect();
	return result;
}

HRESULT RDSViewerProbe::initHosted(HWND parentWindow)
{
	if (parentWindow == nullptr)
		return E_INVALIDARG;
	if (m_viewer)
		return S_OK;

	m_atlModule = LoadSystemAtl();
	if (m_atlModule == nullptr)
		return HRESULT_FROM_WIN32(GetLastError());

	const FARPROC initAddress = GetProcAddress(m_atlModule, "AtlAxWinInit");
	const FARPROC getControlAddress = GetProcAddress(m_atlModule, "AtlAxGetControl");
	if (initAddress == nullptr || getControlAddress == nullptr)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
		return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
	}
	const RDSAtlAxWinInitFunction initFunction =
		reinterpret_cast<RDSAtlAxWinInitFunction>(initAddress);
	const RDSAtlAxGetControlFunction getControlFunction =
		reinterpret_cast<RDSAtlAxGetControlFunction>(getControlAddress);
	if (initFunction() == FALSE)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
		return E_FAIL;
	}

	std::array<wchar_t, 64> classIdentifier = {};
	if (StringFromGUID2(
		__uuidof(RDPViewer),
		classIdentifier.data(),
		static_cast<int>(classIdentifier.size())) <= 0)
	{
		disconnect();
		return E_UNEXPECTED;
	}

	RECT clientArea = {};
	if (GetClientRect(parentWindow, &clientArea) == FALSE)
	{
		const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
		disconnect();
		return result;
	}
	m_hostWindow = CreateWindowExW(
		0,
		L"AtlAxWin",
		classIdentifier.data(),
		WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
		0,
		0,
		clientArea.right,
		clientArea.bottom,
		parentWindow,
		nullptr,
		GetModuleHandleW(nullptr),
		nullptr);
	if (m_hostWindow == nullptr)
	{
		const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
		disconnect();
		return result;
	}

	Microsoft::WRL::ComPtr<IUnknown> control;
	HRESULT result = getControlFunction(m_hostWindow, control.GetAddressOf());
	if (SUCCEEDED(result))
		result = control.As(&m_viewer);
	if (SUCCEEDED(result))
		result = configureViewer();
	if (FAILED(result))
		disconnect();
	return result;
}

HRESULT RDSViewerProbe::configureViewer()
{
	HRESULT result = m_viewer->put_SmartSizing(VARIANT_TRUE);
	if (FAILED(result))
		return result;
	m_smartSizingEnabled = true;
	m_colorDepth = 32;
	{
		Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
		if (SUCCEEDED(m_viewer->get_Properties(properties.GetAddressOf())) && properties)
		{
			auto setBool = [&](const wchar_t *name, bool enabled)
			{
				RDSScopedBStr propertyName(name);
				if (!propertyName.isValid())
					return;
				VARIANT value{};
				value.vt = VT_BOOL;
				value.boolVal = enabled ? VARIANT_TRUE : VARIANT_FALSE;
				(void)properties->put_Property(propertyName.value(), value);
			};
			auto setInt = [&](const wchar_t *name, long propertyValue)
			{
				RDSScopedBStr propertyName(name);
				if (!propertyName.isValid())
					return;
				VARIANT value{};
				value.vt = VT_I4;
				value.lVal = propertyValue;
				(void)properties->put_Property(propertyName.value(), value);
			};
			setBool(L"EnableAvcCodecFullScreenMode", true);
			setBool(L"ForceScaleOptimization", true);
			setBool(L"DisableDWMConfiguration", true);
			setInt(L"MaxCompressionLevel", 3);
		}
	}
	resetCursorState();
	m_cursorState = new RDSViewerCursorSharedState();
	m_cursorState->mode.store(static_cast<int>(m_cursorMode), std::memory_order_release);
	m_cursorState->hostWindow.store(m_hostWindow, std::memory_order_release);
	m_cursorState->hostCursorKind.store(static_cast<int>(m_hostCursorKind), std::memory_order_release);
	m_cursorState->hostCursorHidden.store(m_hostCursorHidden, std::memory_order_release);
	ensureCustomCursors();
	if (m_hostWindow != nullptr
		&& !SetWindowSubclass(m_hostWindow, &RDSViewerProbe::viewerHostProcedure, VIEWER_HOST_SUBCLASS_ID,
			reinterpret_cast<DWORD_PTR>(this)))
	{
		return E_FAIL;
	}

	Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
	result = m_viewer.As(&container);
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), m_connectionPoint.GetAddressOf());
	if (FAILED(result))
		return result;
	m_events = Microsoft::WRL::Make<RDSViewerEvents>(m_hostWindow);
	if (!m_events)
		return E_OUTOFMEMORY;
	return m_connectionPoint->Advise(m_events.Get(), &m_eventCookie);
}

HRESULT RDSViewerProbe::connect(const std::wstring &connectionString)
{
	return connect(connectionString, L"M0Viewer");
}

HRESULT RDSViewerProbe::connect(const std::wstring &connectionString, const std::wstring &viewerNameText)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	if (connectionString.empty() || viewerNameText.empty())
		return E_INVALIDARG;

	RDSScopedBStr invitation(connectionString.c_str());
	RDSScopedBStr viewerName(viewerNameText.c_str());
	RDSScopedBStr password(L"");
	if (!invitation.isValid() || !viewerName.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	m_events->beginConnection();
	HRESULT result = m_viewer->Connect(
		invitation.value(),
		viewerName.value(),
		password.value());
	if (SUCCEEDED(result))
		m_isConnected = true;
	return result;
}

HRESULT RDSViewerProbe::setTransportStream(IRDPSRAPITransportStream *stream)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	if (stream == nullptr)
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	HRESULT result = m_viewer->get_Properties(properties.GetAddressOf());
	if (FAILED(result))
		return result;

	RDSScopedBStr propertyName(L"SetNetworkStream");
	if (!propertyName.isValid())
		return E_OUTOFMEMORY;

	VARIANT propertyValue;
	VariantInit(&propertyValue);
	propertyValue.vt = VT_UNKNOWN;
	propertyValue.punkVal = stream;
	stream->AddRef();
	result = properties->put_Property(propertyName.value(), propertyValue);
	VariantClear(&propertyValue);
	return result;
}

HRESULT RDSViewerProbe::connectUsingTransportStream(
	IRDPSRAPITransportStream *stream,
	const std::wstring &connectionString,
	const std::wstring &viewerName)
{
	if (connectionString.empty() || viewerName.empty())
		return E_INVALIDARG;

	HRESULT result = setTransportStream(stream);
	if (FAILED(result))
		return result;

	RDSScopedBStr ignoredConnectionString(connectionString.c_str());
	RDSScopedBStr name(viewerName.c_str());
	RDSScopedBStr password(L"");
	if (!ignoredConnectionString.isValid() || !name.isValid() || !password.isValid())
		return E_OUTOFMEMORY;
	m_events->beginConnection();
	result = m_viewer->Connect(
		ignoredConnectionString.value(),
		name.value(),
		password.value());
	if (SUCCEEDED(result))
		m_isConnected = true;
	return result;
}

void RDSViewerProbe::resize(int, int)
{
	layoutViewer();
}

void RDSViewerProbe::layoutViewer()
{
	if (m_hostWindow == nullptr)
		return;
	RECT viewport = {};
	if (!GetClientRect(GetParent(m_hostWindow), &viewport))
		return;
	const SIZE desktop = m_events ? m_events->desktopSize() : SIZE{};
	const RECT bounds = FitViewerToViewport(SIZE{viewport.right, viewport.bottom}, desktop);
	const LONG width = bounds.right - bounds.left;
	const LONG height = bounds.bottom - bounds.top;
	// Disable SmartSizing when viewport matches the remote desktop 1:1 to avoid unnecessary GDI stretching.
	const bool needsScaling = desktop.cx <= 0 || desktop.cy <= 0
		|| width != desktop.cx || height != desktop.cy;
	if (m_viewer && needsScaling != m_smartSizingEnabled)
	{
		if (SUCCEEDED(m_viewer->put_SmartSizing(needsScaling ? VARIANT_TRUE : VARIANT_FALSE)))
			m_smartSizingEnabled = needsScaling;
	}
	SetWindowPos(
		m_hostWindow,
		nullptr,
		bounds.left,
		bounds.top,
		width,
		height,
		SWP_NOACTIVATE | SWP_NOZORDER);
	attachCursorSubclassToChildren();
}

void RDSViewerProbe::ensureCustomCursors()
{
	const int desiredSize = QueryNativeCursorSize(m_hostWindow);
	if (desiredSize != m_cursorPixelSize || m_dotCursor == nullptr || m_hiddenCursor == nullptr)
	{
		HCURSOR newDot = CreateMinimalDotCursor(desiredSize);
		HCURSOR newHidden = CreateTransparentCursor(desiredSize);
		if (newDot != nullptr)
		{
			if (m_dotCursor != nullptr)
				m_retiredCursors.push_back(m_dotCursor);
			m_dotCursor = newDot;
		}
		if (newHidden != nullptr)
		{
			if (m_hiddenCursor != nullptr)
				m_retiredCursors.push_back(m_hiddenCursor);
			m_hiddenCursor = newHidden;
		}
		m_cursorPixelSize = desiredSize;
	}
	if (m_cursorState != nullptr)
	{
		m_cursorState->dotCursor.store(m_dotCursor, std::memory_order_release);
		m_cursorState->hiddenCursor.store(m_hiddenCursor, std::memory_order_release);
		m_cursorState->hostWindow.store(m_hostWindow, std::memory_order_release);
		m_cursorState->mode.store(static_cast<int>(m_cursorMode), std::memory_order_release);
		m_cursorState->hostCursorKind.store(static_cast<int>(m_hostCursorKind), std::memory_order_release);
		m_cursorState->hostCursorHidden.store(m_hostCursorHidden, std::memory_order_release);
	}
}

BOOL CALLBACK RDSViewerProbe::attachCursorChildCallback(HWND child, LPARAM parameter)
{
	auto *viewer = reinterpret_cast<RDSViewerProbe *>(parameter);
	if (child == nullptr || viewer == nullptr || viewer->m_cursorState == nullptr)
		return TRUE;
	if (std::find(viewer->m_subclassedChildren.begin(), viewer->m_subclassedChildren.end(), child)
		!= viewer->m_subclassedChildren.end())
	{
		return TRUE;
	}
	const DWORD childThread = GetWindowThreadProcessId(child, nullptr);
	bool installed = false;
	if (childThread == GetCurrentThreadId())
	{
		installed = InstallSubclassOnCurrentThread(child, viewer->m_cursorState);
	}
	else if (childThread != 0)
	{
		// RDPViewer's IHWindowClass, OPContainerClass, and OPWindowClass run on dedicated mstscax
		// worker threads. Bootstrap a true on-thread SetWindowSubclass via a one-shot WH_CALLWNDPROC
		// so WM_SETCURSOR is swallowed BEFORE IHWindowClass can flash a scaled arrow, and queued
		// PostMessage pointer-shape updates (WM_USER+X) are intercepted on the same thread.
		installed = BootstrapCrossThreadSubclass(child, childThread, viewer->m_cursorState);
	}
	if (installed)
		viewer->m_subclassedChildren.push_back(child);
	return TRUE;
}

void RDSViewerProbe::attachCursorSubclassToChildren()
{
	if (m_cursorState == nullptr)
		return;
	ensureCustomCursors();
	m_subclassedChildren.erase(
		std::remove_if(m_subclassedChildren.begin(), m_subclassedChildren.end(),
			[](HWND child) { return child == nullptr || !IsWindow(child); }),
		m_subclassedChildren.end());
	if (m_hostWindow != nullptr)
		EnumChildWindows(m_hostWindow, &RDSViewerProbe::attachCursorChildCallback, reinterpret_cast<LPARAM>(this));
}

void RDSViewerProbe::resetCursorState()
{
	if (m_cursorState != nullptr)
	{
		m_cursorState->alive.store(false, std::memory_order_release);
		m_cursorState->mode.store(static_cast<int>(RDSViewerCursorMode::StandardCursorMode), std::memory_order_release);
		m_cursorState->hostWindow.store(nullptr, std::memory_order_release);
		m_cursorState->dotCursor.store(nullptr, std::memory_order_release);
		m_cursorState->hiddenCursor.store(nullptr, std::memory_order_release);
		m_cursorState->hostCursorKind.store(
			static_cast<int>(RDSHostCursorKind::UnknownHostCursorKind), std::memory_order_release);
		m_cursorState->hostCursorHidden.store(false, std::memory_order_release);
		m_cursorState->observedRemoteKind.store(OBSERVED_CURSOR_UNKNOWN, std::memory_order_release);
		m_cursorState->release();
		m_cursorState = nullptr;
	}
	m_subclassedChildren.clear();
}

void RDSViewerProbe::notifyChildCursorRefresh()
{
	if (m_hostWindow == nullptr)
		return;
	POINT point{};
	if (!GetCursorPos(&point))
		return;
	const HWND target = WindowFromPoint(point);
	if (target != nullptr && (target == m_hostWindow || IsChild(m_hostWindow, target)))
		PostMessageW(target, WM_SETCURSOR, reinterpret_cast<WPARAM>(target), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

LRESULT CALLBACK RDSViewerProbe::viewerHostProcedure(
	HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
	UINT_PTR subclassId, DWORD_PTR referenceData)
{
	auto *viewer = reinterpret_cast<RDSViewerProbe *>(referenceData);
	if (message == VIEWER_DESKTOP_SIZE_MESSAGE)
	{
		viewer->layoutViewer();
		return 0;
	}
	if (message == VIEWER_RESTORE_FOCUS_MESSAGE && viewer != nullptr)
	{
		const HWND root = GetAncestor(window, GA_ROOT);
		if (root != nullptr && GetForegroundWindow() == root && IsWindowVisible(window))
		{
			SetFocus(window);
			viewer->notifyChildCursorRefresh();
		}
		return 0;
	}
	if (message == WM_SETCURSOR && LOWORD(longParameter) == HTCLIENT && viewer != nullptr)
	{
		if (viewer->m_cursorMode != RDSViewerCursorMode::StandardCursorMode)
			viewer->attachCursorSubclassToChildren();
		bool letNativeHandle = true;
		const HCURSOR desired = ResolveDesiredCursor(viewer->m_cursorState, &letNativeHandle);
		if (!letNativeHandle && desired != nullptr)
		{
			SetCursor(desired);
			return TRUE;
		}
	}
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &RDSViewerProbe::viewerHostProcedure, subclassId);
		viewer->m_hostWindow = nullptr;
	}
	return DefSubclassProc(window, message, wordParameter, longParameter);
}

void RDSViewerProbe::disconnect()
{
	m_whiteboardChannel.close();
	m_displayOptionsChannel.close();
	resetCursorState();
	const bool wasConnected = m_isConnected;
	m_isConnected = false;
	m_smartSizingEnabled = true;
	m_colorDepth = 32;
	m_cursorMode = RDSViewerCursorMode::HiddenLocalCursorMode;
	m_hostCursorKind = RDSHostCursorKind::UnknownHostCursorKind;
	m_hostCursorHidden = false;
	if (wasConnected && m_viewer)
		m_viewer->Disconnect();
	if (m_connectionPoint && m_eventCookie != 0)
		m_connectionPoint->Unadvise(m_eventCookie);
	m_eventCookie = 0;
	m_connectionPoint.Reset();
	m_events.Reset();
	m_viewer.Reset();
	if (m_hostWindow != nullptr)
	{
		DestroyWindow(m_hostWindow);
		m_hostWindow = nullptr;
	}
	if (m_atlModule != nullptr)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
	}
}

bool RDSViewerProbe::isConnected() const
{
	return m_isConnected;
}

RDSViewerConnectionState RDSViewerProbe::connectionState() const
{
	return m_events ? m_events->state() : RDSViewerConnectionState::IdleViewerConnectionState;
}

HWND RDSViewerProbe::surfaceWindow() const
{
	return m_hostWindow;
}

HRESULT RDSViewerProbe::enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_viewer->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result) ? m_whiteboardChannel.open(m_viewer.Get(), manager.Get(), std::move(receive)) : result;
}

HRESULT RDSViewerProbe::sendWhiteboard(const RDSWhiteboardMessage &message)
{
	return m_whiteboardChannel.send(CONST_ATTENDEE_ID_HOST, message);
}

HRESULT RDSViewerProbe::enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
	RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_viewer->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_displayOptionsChannel.open(m_viewer.Get(), manager.Get(), std::move(receive), std::move(receiveBatch))
		: result;
}

HRESULT RDSViewerProbe::sendDisplayOption(RDSDisplayOptionOperation operation)
{
	return m_displayOptionsChannel.send(CONST_ATTENDEE_ID_HOST, operation);
}

HRESULT RDSViewerProbe::sendBatch(const RDSRdpBatchMessage &message)
{
	return m_displayOptionsChannel.sendBatch(CONST_ATTENDEE_ID_HOST, message);
}

HRESULT RDSViewerProbe::requestColorDepth(long bitsPerPixel)
{
	if (!m_viewer || !m_isConnected)
		return CO_E_NOTINITIALIZED;
	if (bitsPerPixel != 8 && bitsPerPixel != 16 && bitsPerPixel != 24 && bitsPerPixel != 32)
		return E_INVALIDARG;
	const HRESULT result = m_viewer->RequestColorDepthChange(bitsPerPixel);
	if (SUCCEEDED(result))
		m_colorDepth = bitsPerPixel;
	return result;
}

long RDSViewerProbe::colorDepth() const
{
	return m_colorDepth;
}

void RDSViewerProbe::setCursorMode(RDSViewerCursorMode mode)
{
	m_cursorMode = mode;
	if (m_cursorState != nullptr)
		m_cursorState->mode.store(static_cast<int>(mode), std::memory_order_release);
	if (mode != RDSViewerCursorMode::StandardCursorMode)
		attachCursorSubclassToChildren();
	notifyChildCursorRefresh();
}

RDSViewerCursorMode RDSViewerProbe::cursorMode() const
{
	return m_cursorMode;
}

void RDSViewerProbe::setHostCursorKind(RDSHostCursorKind kind)
{
	if (m_hostCursorKind == kind)
		return;
	m_hostCursorKind = kind;
	if (m_cursorState != nullptr)
		m_cursorState->hostCursorKind.store(static_cast<int>(kind), std::memory_order_release);
	if (m_cursorMode == RDSViewerCursorMode::HiddenLocalCursorMode)
		notifyChildCursorRefresh();
}

RDSHostCursorKind RDSViewerProbe::hostCursorKind() const
{
	return m_hostCursorKind;
}

void RDSViewerProbe::setHostCursorHidden(bool hidden)
{
	if (m_hostCursorHidden == hidden)
		return;
	m_hostCursorHidden = hidden;
	if (m_cursorState != nullptr)
		m_cursorState->hostCursorHidden.store(hidden, std::memory_order_release);
	notifyChildCursorRefresh();
}

bool RDSViewerProbe::isHostCursorHidden() const
{
	return m_hostCursorHidden;
}

void RDSViewerProbe::focusViewer()
{
	if (m_hostWindow != nullptr && IsWindowVisible(m_hostWindow))
		SetFocus(m_hostWindow);
}

void RDSViewerProbe::setDotCursorEnabled(bool enabled)
{
	setCursorMode(enabled ? RDSViewerCursorMode::DotCursorMode : RDSViewerCursorMode::StandardCursorMode);
}

bool RDSViewerProbe::isDotCursorEnabled() const
{
	return m_cursorMode != RDSViewerCursorMode::StandardCursorMode;
}

void RDSViewerProbe::refreshCursorHooks()
{
	attachCursorSubclassToChildren();
}

HRESULT RDSViewerProbe::lastConnectionError() const
{
	return m_events ? m_events->lastError() : S_OK;
}
}
