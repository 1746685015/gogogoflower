/*
 * File: rdp_sharing_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Sharing host feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_sharing_probe.h"

#include <windows.h>
#include <VersionHelpers.h>
#include <rdpencomapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <oaidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "remote/scoped_bstr.h"
#include "remote/scoped_display_dpi.h"

namespace remote
{
namespace
{
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

constexpr long DEFAULT_CAPTURE_INTERVAL_MS = 8;
constexpr long WIN8_CAPTURE_INTERVAL_MS = 16;
constexpr long LEGACY_CAPTURE_INTERVAL_MS = 33;
constexpr long LEGACY_VIEWER_BASE_INTERVAL_MS = 20;
constexpr long DEFAULT_HOST_COLOR_DEPTH = 32;
constexpr long LEGACY_HOST_COLOR_DEPTH = 16;
constexpr long LEGACY_OPT_IN_24BPP_COLOR_DEPTH = 24;
constexpr long LEGACY_OPT_IN_32BPP_COLOR_DEPTH = 32;
constexpr long LEGACY_CRISP_COLOR_DEPTH = 24;

bool IsEnvFlagEnabled(const wchar_t *name)
{
	wchar_t value[16] = {};
	const DWORD length = GetEnvironmentVariableW(
		name, value, static_cast<DWORD>(std::size(value)));
	return length == 1U && value[0] == L'1';
}

struct RDSLegacyTaskbarRefreshContext
{
	DWORD shellPid = 0;
	bool notifyTooltips = false;
	bool redrawStartOrb = false;
};

BOOL CALLBACK EnumLegacyTaskbarWindowProc(HWND hwnd, LPARAM param)
{
	const auto *ctx = reinterpret_cast<const RDSLegacyTaskbarRefreshContext *>(param);
	if (ctx == nullptr || hwnd == nullptr)
		return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid != ctx->shellPid)
		return TRUE;
	wchar_t className[64] = {};
	const int len = GetClassNameW(hwnd, className, static_cast<int>(std::size(className)));
	if (len <= 0)
		return TRUE;
	if (ctx->notifyTooltips && _wcsicmp(className, L"tooltips_class32") == 0)
	{
		(void)PostMessageW(hwnd, WM_SETTINGCHANGE, SPI_SETTOOLTIPANIMATION, 0);
		(void)PostMessageW(hwnd, WM_SETTINGCHANGE, SPI_SETTOOLTIPFADE, 0);
	}
	else if (ctx->redrawStartOrb && _wcsicmp(className, L"Button") == 0 && IsWindowVisible(hwnd) != FALSE)
	{
		// Asynchronously invalidate Win7's top-level Start Orb button after mirror-driver attach
		// switches Aero to Windows 7 Basic, without mutating explorer.exe's WS_EX_LAYERED style.
		(void)RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME);
	}
	return TRUE;
}

void RefreshLegacyTaskbarLayeredElements(bool notifyTooltips, bool redrawStartOrb)
{
	if (!notifyTooltips && !redrawStartOrb)
		return;
	const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
	if (tray == nullptr)
		return;
	DWORD trayPid = 0;
	GetWindowThreadProcessId(tray, &trayPid);
	if (trayPid == 0)
		return;
	RDSLegacyTaskbarRefreshContext ctx{};
	ctx.shellPid = trayPid;
	ctx.notifyTooltips = notifyTooltips;
	ctx.redrawStartOrb = redrawStartOrb;
	(void)EnumWindows(&EnumLegacyTaskbarWindowProc, reinterpret_cast<LPARAM>(&ctx));
	if (redrawStartOrb)
		(void)RedrawWindow(tray, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}
constexpr wchar_t HOST_CURSOR_OVERLAY_CLASS[] = L"RDSHostCursorMirrorClass";
constexpr wchar_t HOST_RAWINPUT_CLASS[] = L"RDSHostRawMouseWatchClass";
constexpr UINT_PTR HOST_CURSOR_OVERLAY_TIMER_ID = 1U;
// Standard Win32 OCR_* cursor IDs (session-memory only; SPI_SETCURSORS restores all from user scheme).
constexpr std::array<DWORD, 14> HOST_SYSTEM_CURSOR_IDS = {
	32512U, // OCR_NORMAL      (IDC_ARROW)
	32513U, // OCR_IBEAM       (IDC_IBEAM)
	32514U, // OCR_WAIT        (IDC_WAIT)
	32515U, // OCR_CROSS       (IDC_CROSS)
	32516U, // OCR_UP          (IDC_UPARROW)
	32642U, // OCR_SIZENWSE    (IDC_SIZENWSE)
	32643U, // OCR_SIZENESW    (IDC_SIZENESW)
	32644U, // OCR_SIZEWE      (IDC_SIZEWE)
	32645U, // OCR_SIZENS      (IDC_SIZENS)
	32646U, // OCR_SIZEALL     (IDC_SIZEALL)
	32648U, // OCR_NO          (IDC_NO)
	32649U, // OCR_HAND        (IDC_HAND)
	32650U, // OCR_APPSTARTING (IDC_APPSTARTING)
	32651U  // OCR_HELP        (IDC_HELP)
};

std::atomic<bool> g_hostSystemCursorsHidden{false};
std::atomic<bool> g_hostCursorRestoreRegistered{false};
LPTOP_LEVEL_EXCEPTION_FILTER g_previousExceptionFilter = nullptr;

void RestoreHostSystemCursorsIfHidden()
{
	if (g_hostSystemCursorsHidden.exchange(false, std::memory_order_acq_rel))
		SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

LONG WINAPI HostCursorCrashRestoreFilter(EXCEPTION_POINTERS *exceptionInfo)
{
	RestoreHostSystemCursorsIfHidden();
	if (g_previousExceptionFilter != nullptr)
		return g_previousExceptionFilter(exceptionInfo);
	return EXCEPTION_CONTINUE_SEARCH;
}

void EnsureHostCursorRestoreHooks()
{
	if (!g_hostCursorRestoreRegistered.exchange(true, std::memory_order_acq_rel))
	{
		std::atexit(&RestoreHostSystemCursorsIfHidden);
		g_previousExceptionFilter = SetUnhandledExceptionFilter(&HostCursorCrashRestoreFilter);
	}
}

HCURSOR CreateHostTransparentCursor(bool modernCapture)
{
	int size = GetSystemMetrics(SM_CXCURSOR);
	if (size < 32 || size > 128)
		size = 32;
	if (modernCapture)
	{
		// On Win10/11 WDDM/DXGI (RDP8), a 1-bpp monochrome cursor with hbmColor == nullptr
		// and an all-0xFF AND mask can serialize as a solid 32x32 black box on some GPU drivers.
		// A 32-bpp ARGB premultiplied DIB with alpha = 0 across all pixels captures as a true
		// transparent color cursor (DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) with zero black box.
		BITMAPINFO bi{};
		bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
		bi.bmiHeader.biWidth = size;
		bi.bmiHeader.biHeight = -size;
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		void *colorBits = nullptr;
		const HDC screen = GetDC(nullptr);
		const HBITMAP colorBitmap = screen != nullptr
			? CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &colorBits, nullptr, 0)
			: nullptr;
		if (screen != nullptr)
			ReleaseDC(nullptr, screen);
		const int maskStride = ((size + 15) / 16) * 2;
		std::vector<std::uint8_t> andMask(static_cast<std::size_t>(maskStride * size), 0xFFU);
		const HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, andMask.data());
		if (colorBitmap != nullptr && colorBits != nullptr && maskBitmap != nullptr)
		{
			std::fill_n(
				static_cast<std::uint32_t *>(colorBits),
				static_cast<std::size_t>(size) * static_cast<std::size_t>(size),
				0x00000000U);
			ICONINFO iconInfo{};
			iconInfo.fIcon = FALSE;
			iconInfo.xHotspot = 0;
			iconInfo.yHotspot = 0;
			iconInfo.hbmMask = maskBitmap;
			iconInfo.hbmColor = colorBitmap;
			const HCURSOR cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
			DeleteObject(maskBitmap);
			DeleteObject(colorBitmap);
			if (cursor != nullptr)
				return cursor;
		}
		else
		{
			if (maskBitmap != nullptr)
				DeleteObject(maskBitmap);
			if (colorBitmap != nullptr)
				DeleteObject(colorBitmap);
		}
	}
	// Pure 1-bpp monochrome transparent cursor (AND = 0xFF, XOR = 0x00, no hbmColor):
	// universally invisible under the Win7 RDPENCDD mirror driver without shadow ghosts.
	const int maskStride = ((size + 15) / 16) * 2;
	std::vector<std::uint8_t> combinedMask(static_cast<std::size_t>(maskStride * size * 2), 0x00U);
	std::fill_n(combinedMask.begin(), static_cast<std::size_t>(maskStride * size), std::uint8_t{0xFFU});
	const HBITMAP maskBitmap = CreateBitmap(size, size * 2, 1, 1, combinedMask.data());
	if (maskBitmap == nullptr)
		return nullptr;
	ICONINFO iconInfo{};
	iconInfo.fIcon = FALSE;
	iconInfo.xHotspot = 0;
	iconInfo.yHotspot = 0;
	iconInfo.hbmMask = maskBitmap;
	iconInfo.hbmColor = nullptr;
	const HCURSOR cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
	DeleteObject(maskBitmap);
	return cursor;
}

struct RDSPremultipliedCursorImage
{
	int width = 0;
	int height = 0;
	int hotX = 0;
	int hotY = 0;
	std::vector<std::uint32_t> pixels;
};

bool CaptureCursorToPremultipliedImage(HCURSOR cursor, RDSPremultipliedCursorImage *out)
{
	if (cursor == nullptr || out == nullptr)
		return false;
	ICONINFO info{};
	if (!GetIconInfo(cursor, &info))
		return false;
	int width = GetSystemMetrics(SM_CXCURSOR);
	int height = GetSystemMetrics(SM_CYCURSOR);
	if (width < 16 || width > 128)
		width = 32;
	if (height < 16 || height > 128)
		height = 32;
	if (info.hbmColor != nullptr)
	{
		BITMAP bmp{};
		if (GetObjectW(info.hbmColor, sizeof(bmp), &bmp) == sizeof(bmp) && bmp.bmWidth > 0 && bmp.bmHeight > 0)
		{
			width = (std::min)(128, static_cast<int>(bmp.bmWidth));
			height = (std::min)(128, static_cast<int>(std::abs(bmp.bmHeight)));
		}
	}
	else if (info.hbmMask != nullptr)
	{
		BITMAP bmp{};
		if (GetObjectW(info.hbmMask, sizeof(bmp), &bmp) == sizeof(bmp) && bmp.bmWidth > 0 && bmp.bmHeight >= 2)
		{
			width = (std::min)(128, static_cast<int>(bmp.bmWidth));
			height = (std::min)(128, static_cast<int>(std::abs(bmp.bmHeight) / 2));
		}
	}
	const int hotX = static_cast<int>(info.xHotspot);
	const int hotY = static_cast<int>(info.yHotspot);
	if (info.hbmMask != nullptr)
		DeleteObject(info.hbmMask);
	if (info.hbmColor != nullptr)
		DeleteObject(info.hbmColor);

	BITMAPINFO bi{};
	bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
	bi.bmiHeader.biWidth = width;
	bi.bmiHeader.biHeight = -height;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;

	const HDC screen = GetDC(nullptr);
	if (screen == nullptr)
		return false;
	void *blackBits = nullptr;
	void *whiteBits = nullptr;
	const HBITMAP blackBmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &blackBits, nullptr, 0);
	const HBITMAP whiteBmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &whiteBits, nullptr, 0);
	const HDC blackDc = CreateCompatibleDC(screen);
	const HDC whiteDc = CreateCompatibleDC(screen);
	ReleaseDC(nullptr, screen);

	bool ok = false;
	if (blackBmp != nullptr && whiteBmp != nullptr && blackBits != nullptr && whiteBits != nullptr
		&& blackDc != nullptr && whiteDc != nullptr)
	{
		const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
		auto *blackPx = static_cast<std::uint32_t *>(blackBits);
		auto *whitePx = static_cast<std::uint32_t *>(whiteBits);
		std::fill_n(blackPx, count, 0x00000000U);
		std::fill_n(whitePx, count, 0x00FFFFFFU);

		const HGDIOBJ oldBlack = SelectObject(blackDc, blackBmp);
		const HGDIOBJ oldWhite = SelectObject(whiteDc, whiteBmp);
		if (DrawIconEx(blackDc, 0, 0, cursor, width, height, 0, nullptr, DI_NORMAL)
			&& DrawIconEx(whiteDc, 0, 0, cursor, width, height, 0, nullptr, DI_NORMAL))
		{
			GdiFlush();
			out->width = width;
			out->height = height;
			out->hotX = hotX;
			out->hotY = hotY;
			out->pixels.resize(count);
			for (std::size_t i = 0; i < count; ++i)
			{
				const std::uint32_t b = blackPx[i];
				const std::uint32_t w = whitePx[i];
				const int br = static_cast<int>((b >> 16) & 0xFFU);
				const int bg = static_cast<int>((b >> 8) & 0xFFU);
				const int bb = static_cast<int>(b & 0xFFU);
				const int wr = static_cast<int>((w >> 16) & 0xFFU);
				const int wg = static_cast<int>((w >> 8) & 0xFFU);
				const int wb = static_cast<int>(w & 0xFFU);
				const int alphaR = (std::max)(0, (std::min)(255, 255 - (wr - br)));
				const int alphaG = (std::max)(0, (std::min)(255, 255 - (wg - bg)));
				const int alphaB = (std::max)(0, (std::min)(255, 255 - (wb - bb)));
				const int alpha = (std::max)(alphaR, (std::max)(alphaG, alphaB));
				if (alpha == 0)
				{
					out->pixels[i] = 0;
				}
				else
				{
					const int pr = (std::min)(br, alpha);
					const int pg = (std::min)(bg, alpha);
					const int pb = (std::min)(bb, alpha);
					out->pixels[i] = (static_cast<std::uint32_t>(alpha) << 24)
						| (static_cast<std::uint32_t>(pr) << 16)
						| (static_cast<std::uint32_t>(pg) << 8)
						| static_cast<std::uint32_t>(pb);
				}
			}
			ok = true;
		}
		SelectObject(blackDc, oldBlack);
		SelectObject(whiteDc, oldWhite);
	}
	if (blackDc != nullptr)
		DeleteDC(blackDc);
	if (whiteDc != nullptr)
		DeleteDC(whiteDc);
	if (blackBmp != nullptr)
		DeleteObject(blackBmp);
	if (whiteBmp != nullptr)
		DeleteObject(whiteBmp);
	return ok;
}

bool ProbeCaptureExcludedOverlaySupport()
{
	if (IsWindows10OrGreater() == FALSE)
		return false;
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = instance;
	wc.lpszClassName = HOST_CURSOR_OVERLAY_CLASS;
	RegisterClassExW(&wc);
	const HWND probe = CreateWindowExW(
		WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
		HOST_CURSOR_OVERLAY_CLASS,
		L"",
		WS_POPUP,
		-32000, -32000, 1, 1,
		nullptr, nullptr, instance, nullptr);
	if (probe == nullptr)
		return false;
	const BOOL supported = SetWindowDisplayAffinity(probe, WDA_EXCLUDEFROMCAPTURE);
	DestroyWindow(probe);
	return supported != FALSE;
}

struct RDSCapturePacingProfile
{
	long baseMs;
	long moderateMs;
	long heavyMs;
	long severeMs;
};

RDSDisplayOptionOperation ClassifyHostCursor(HCURSOR active)
{
	if (active == nullptr)
		return RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
	if (active == LoadCursorW(nullptr, IDC_ARROW)
		|| active == LoadCursorW(nullptr, IDC_APPSTARTING))
	{
		return RDSDisplayOptionOperation::HostCursorArrowDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_IBEAM))
	{
		return RDSDisplayOptionOperation::HostCursorIBeamDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_HAND))
	{
		return RDSDisplayOptionOperation::HostCursorHandDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZEWE))
	{
		return RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENS))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENWSE))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENESW))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_WAIT))
	{
		return RDSDisplayOptionOperation::HostCursorWaitDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZEALL))
	{
		return RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_CROSS))
	{
		return RDSDisplayOptionOperation::HostCursorCrossDisplayOption;
	}

	ICONINFO iconInfo{};
	if (!GetIconInfo(active, &iconInfo))
	{
		return RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
	}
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
	return isOpaqueArrow
		? RDSDisplayOptionOperation::HostCursorArrowDisplayOption
		: RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
}

RDSCapturePacingProfile PacingProfileForMode(RDSDisplayQualityMode mode, bool modernCapture)
{
	if (modernCapture)
	{
		switch (mode)
		{
		case RDSDisplayQualityMode::Fast:
			return {33, 50, 75, 115};
		case RDSDisplayQualityMode::Balanced:
			return {16, 24, 38, 60};
		case RDSDisplayQualityMode::Crisp:
		default:
			// Keep Win10/11 Crisp mode at 8 ms base (~120 Hz cap) and never degrade below
			// 33 ms (~30 fps) under burst load so 200 ms DWM window animations retain intermediate frames.
			return {DEFAULT_CAPTURE_INTERVAL_MS, 12, 20, 33};
		}
	}
	switch (mode)
	{
	case RDSDisplayQualityMode::Fast:
		return {25, 40, 65, 100};
	case RDSDisplayQualityMode::Balanced:
		return {20, 33, 50, 80};
	case RDSDisplayQualityMode::Crisp:
	default:
		return {20, 33, 50, 80};
	}
}

void ApplySessionBoolProperty(
	IRDPSRAPISessionProperties *properties,
	const wchar_t *name,
	bool enabled)
{
	if (properties == nullptr || name == nullptr)
		return;
	RDSScopedBStr propertyName(name);
	if (!propertyName.isValid())
		return;
	VARIANT value{};
	value.vt = VT_BOOL;
	value.boolVal = enabled ? VARIANT_TRUE : VARIANT_FALSE;
	(void)properties->put_Property(propertyName.value(), value);
}

void ApplySessionIntProperty(
	IRDPSRAPISessionProperties *properties,
	const wchar_t *name,
	long propertyValue)
{
	if (properties == nullptr || name == nullptr)
		return;
	RDSScopedBStr propertyName(name);
	if (!propertyName.isValid())
		return;
	VARIANT value{};
	value.vt = VT_I4;
	value.lVal = propertyValue;
	(void)properties->put_Property(propertyName.value(), value);
}

void ConfigureHighRefreshSessionProperties(IRDPSRAPISharingSession *session, bool loopbackOnly)
{
	if (session == nullptr)
		return;
	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	if (FAILED(session->get_Properties(properties.GetAddressOf())) || !properties)
		return;
	// Enable Windows 10/11 RDP8 full-screen AVC/H.264 hardware-accelerated graphics pipeline
	// and preserve native DWM composition for smooth minimize/maximize window animations.
	// Explicitly keep EnableNetworkDetection=false (Microsoft's default): enabling it blasts
	// ~2.5 MB of dummy MS-RDPBCGR BW_PAYLOAD probe bursts right at connect, stalling weak/capped
	// relay links and burning cloud traffic.
	if (loopbackOnly)
	{
		constexpr long RDP_PORT_PROTOCOL_IPV4 = 2; // AF_INET
		ApplySessionIntProperty(properties.Get(), L"PortProtocol", RDP_PORT_PROTOCOL_IPV4);
	}
	ApplySessionBoolProperty(properties.Get(), L"EnableAvcCodecFullScreenMode", true);
	ApplySessionIntProperty(properties.Get(), L"AvcHwEncodeMode", 1);
	ApplySessionBoolProperty(properties.Get(), L"ForceScaleOptimization", true);
	ApplySessionBoolProperty(properties.Get(), L"EnableOcclusionRemoval", true);
	ApplySessionBoolProperty(properties.Get(), L"DisableDWMConfiguration", true);
	ApplySessionBoolProperty(properties.Get(), L"EnableNetworkDetection", false);
	ApplySessionIntProperty(properties.Get(), L"MaxCompressionLevel", 3);
}

void ConfigureLegacySessionProperties(IRDPSRAPISharingSession *session)
{
	if (session == nullptr)
		return;
	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	if (FAILED(session->get_Properties(properties.GetAddressOf())) || !properties)
		return;
	// On Windows 7/8 (RDP 7.0/8.0):
	// 1. PortProtocol = AF_INET (2) binds IPv4 only, skipping slow IPv6/Teredo/UPnP probing on Open().
	// 2. DrvConAttach = false attaches the legacy mirror driver once per session instead of
	//    repeatedly attaching/detaching (and black-flashing the host screen) on attendee changes.
	// 3. NEVER disable DWM / Aero composition (neither EnableDesktopComposition=false nor
	//    DwmEnableComposition(0)): tearing down Win7 Aero flashes the host monitor black,
	//    triggers WM_DWMCOMPOSITIONCHANGED, forces browser/app redraws, and resets video surfaces.
	constexpr long RDP_PORT_PROTOCOL_IPV4 = 2; // AF_INET
	ApplySessionIntProperty(properties.Get(), L"PortProtocol", RDP_PORT_PROTOCOL_IPV4);
	ApplySessionBoolProperty(properties.Get(), L"DrvConAttach", false);
	ApplySessionBoolProperty(properties.Get(), L"ForceScaleOptimization", true);
	ApplySessionBoolProperty(properties.Get(), L"EnableOcclusionRemoval", true);
	ApplySessionBoolProperty(properties.Get(), L"EnableNetworkDetection", false);
	if (IsWindows8OrGreater() != FALSE)
		ApplySessionBoolProperty(properties.Get(), L"EnableHardwareMode", true);
	ApplySessionIntProperty(properties.Get(), L"MaxCompressionLevel", 3);
}

bool IsCapturePacingUnsupportedResult(HRESULT result)
{
	return result == E_NOTIMPL
		|| result == DISP_E_MEMBERNOTFOUND
		|| result == DISP_E_UNKNOWNNAME
		|| result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

HRESULT ApplyFrameCaptureInterval(
	IRDPSRAPISharingSession *session,
	long intervalMs)
{
	if (session == nullptr)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	HRESULT result = session->get_Properties(properties.GetAddressOf());
	if (FAILED(result))
		return result;
	RDSScopedBStr name(L"FrameCaptureIntervalInMs");
	if (!name.isValid())
		return E_OUTOFMEMORY;
	VARIANT value{};
	value.vt = VT_I4;
	value.lVal = intervalMs;
	return properties->put_Property(name.value(), value);
}

struct RDSDisplayInformation
{
	std::wstring device;
	RECT bounds;
	bool primary;
};

BOOL CALLBACK AddDisplay(
	HMONITOR monitor,
	HDC,
	LPRECT,
	LPARAM parameter)
{
	std::vector<RDSDisplayInformation> *displays =
		reinterpret_cast<std::vector<RDSDisplayInformation> *>(parameter);
	MONITORINFOEXW information = {};
	information.cbSize = sizeof(information);
	if (displays == nullptr || !GetMonitorInfoW(monitor, &information))
		return TRUE;
	RDSDisplayInformation display;
	display.device = information.szDevice;
	display.bounds = information.rcMonitor;
	display.primary = (information.dwFlags & MONITORINFOF_PRIMARY) != 0;
	displays->push_back(display);
	return TRUE;
}

std::vector<RDSDisplayInformation> EnumerateDisplays()
{
	const remote::RDSScopedDisplayDpi displayDpi;
	std::vector<RDSDisplayInformation> displays;
	EnumDisplayMonitors(
		nullptr,
		nullptr,
		&AddDisplay,
		reinterpret_cast<LPARAM>(&displays));
	// Deterministic cycle order: primary monitor first, then left-to-right, top-to-bottom.
	std::sort(
		displays.begin(),
		displays.end(),
		[](const RDSDisplayInformation &lhs, const RDSDisplayInformation &rhs)
		{
			if (lhs.primary != rhs.primary)
				return lhs.primary;
			if (lhs.bounds.left != rhs.bounds.left)
				return lhs.bounds.left < rhs.bounds.left;
			if (lhs.bounds.top != rhs.bounds.top)
				return lhs.bounds.top < rhs.bounds.top;
			return lhs.device < rhs.device;
		});
	return displays;
}

std::wstring DisplayDescription(const RDSDisplayInformation &display, std::size_t index, std::size_t total)
{
	std::wostringstream description;
	description << L"显示器 " << (index + 1U);
	if (display.primary)
		description << L"（主屏）";
	description << L" "
		<< (display.bounds.right - display.bounds.left) << L"x"
		<< (display.bounds.bottom - display.bounds.top);
	if (total <= 1U)
		description << L"（仅检测到 1 台显示器）";
	return description.str();
}
}

class RDSHostCursorOverlay final
{
public:
	RDSHostCursorOverlay()
		: m_captureExcludedSupported(ProbeCaptureExcludedOverlaySupport())
	{
	}

	~RDSHostCursorOverlay()
	{
		stop();
	}

	bool supportsCaptureExcluded() const
	{
		return m_captureExcludedSupported;
	}

	bool startMirror(const RDSPremultipliedCursorImage &image)
	{
		stop();
		if (!m_captureExcludedSupported || image.width <= 0 || image.height <= 0 || image.pixels.empty())
			return false;
		m_image = image;
		m_stop.store(false, std::memory_order_release);
		m_ready.store(false, std::memory_order_release);
		m_startedOk.store(false, std::memory_order_release);
		m_physicalMouseTouched.store(false, std::memory_order_release);
		try
		{
			m_worker = std::thread(&RDSHostCursorOverlay::runMirrorThread, this);
		}
		catch (const std::system_error &)
		{
			return false;
		}
		std::unique_lock<std::mutex> lock(m_mutex);
		m_readyCv.wait_for(lock, std::chrono::milliseconds(500), [this]() { return m_ready.load(); });
		if (!m_startedOk.load())
		{
			lock.unlock();
			stop();
			return false;
		}
		return true;
	}

	void startPhysicalMouseWatch()
	{
		stop();
		m_stop.store(false, std::memory_order_release);
		m_ready.store(false, std::memory_order_release);
		m_startedOk.store(false, std::memory_order_release);
		m_physicalMouseTouched.store(false, std::memory_order_release);
		try
		{
			m_worker = std::thread(&RDSHostCursorOverlay::runRawMouseThread, this);
		}
		catch (const std::system_error &)
		{
			return;
		}
		std::unique_lock<std::mutex> lock(m_mutex);
		m_readyCv.wait_for(lock, std::chrono::milliseconds(300), [this]() { return m_ready.load(); });
	}

	void stop()
	{
		m_stop.store(true, std::memory_order_release);
		const DWORD tid = m_threadId.load(std::memory_order_acquire);
		if (tid != 0)
			PostThreadMessageW(tid, WM_QUIT, 0, 0);
		if (m_worker.joinable())
			m_worker.join();
		m_threadId.store(0, std::memory_order_release);
		m_physicalMouseTouched.store(false, std::memory_order_release);
	}

	bool consumePhysicalMouseTouched()
	{
		return m_physicalMouseTouched.exchange(false, std::memory_order_acq_rel);
	}

private:
	static LRESULT CALLBACK rawMouseWndProc(HWND window, UINT message, WPARAM word, LPARAM param)
	{
		if (message == WM_NCCREATE)
		{
			const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(param);
			SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
			return TRUE;
		}
		auto *self = reinterpret_cast<RDSHostCursorOverlay *>(GetWindowLongPtrW(window, GWLP_USERDATA));
		if (message == WM_INPUT && self != nullptr)
		{
			UINT size = sizeof(RAWINPUT);
			RAWINPUT raw{};
			if (GetRawInputData(reinterpret_cast<HRAWINPUT>(param), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1))
			{
				// Physical USB/PS2/touchpad mice always have a non-null hDevice handle;
				// SendInput / rdpencom injected remote pointer events carry hDevice == nullptr.
				// Require >= 4 px motion or a button click so VMware Tools / optical jitter never
				// spuriously restores a double cursor mid-session.
				const long motion = std::abs(raw.data.mouse.lLastX) + std::abs(raw.data.mouse.lLastY);
				if (raw.header.dwType == RIM_TYPEMOUSE && raw.header.hDevice != nullptr
					&& (motion >= 4L || raw.data.mouse.usButtonFlags != 0))
				{
					self->m_physicalMouseTouched.store(true, std::memory_order_release);
				}
			}
			return 0;
		}
		return DefWindowProcW(window, message, word, param);
	}

	void runRawMouseThread()
	{
		m_threadId.store(GetCurrentThreadId(), std::memory_order_release);
		const HINSTANCE instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = &RDSHostCursorOverlay::rawMouseWndProc;
		wc.hInstance = instance;
		wc.lpszClassName = HOST_RAWINPUT_CLASS;
		RegisterClassExW(&wc);

		const HWND window = CreateWindowExW(
			0, HOST_RAWINPUT_CLASS, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
		bool ok = false;
		if (window != nullptr)
		{
			RAWINPUTDEVICE device{};
			device.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
			device.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
			device.dwFlags = RIDEV_INPUTSINK;
			device.hwndTarget = window;
			ok = RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
		}
		m_startedOk.store(ok, std::memory_order_release);
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_ready.store(true, std::memory_order_release);
		}
		m_readyCv.notify_all();
		if (ok)
		{
			MSG msg{};
			while (!m_stop.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0)
			{
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
		}
		if (window != nullptr)
			DestroyWindow(window);
		m_threadId.store(0, std::memory_order_release);
	}

	void runMirrorThread()
	{
		const RDSScopedDisplayDpi displayDpi;
		m_threadId.store(GetCurrentThreadId(), std::memory_order_release);
		const HINSTANCE instance = GetModuleHandleW(nullptr);
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = instance;
		wc.lpszClassName = HOST_CURSOR_OVERLAY_CLASS;
		RegisterClassExW(&wc);

		POINT cursorPos{};
		GetCursorPos(&cursorPos);
		const HWND window = CreateWindowExW(
			WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
			HOST_CURSOR_OVERLAY_CLASS,
			L"",
			WS_POPUP,
			cursorPos.x - m_image.hotX,
			cursorPos.y - m_image.hotY,
			m_image.width,
			m_image.height,
			nullptr, nullptr, instance, nullptr);
		bool ok = false;
		if (window != nullptr && SetWindowDisplayAffinity(window, WDA_EXCLUDEFROMCAPTURE) != FALSE)
		{
			BITMAPINFO bi{};
			bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
			bi.bmiHeader.biWidth = m_image.width;
			bi.bmiHeader.biHeight = -m_image.height;
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			const HDC screen = GetDC(nullptr);
			void *dibBits = nullptr;
			const HBITMAP dib = screen != nullptr
				? CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0) : nullptr;
			const HDC memDc = screen != nullptr ? CreateCompatibleDC(screen) : nullptr;
			if (dib != nullptr && dibBits != nullptr && memDc != nullptr)
			{
				std::memcpy(dibBits, m_image.pixels.data(), m_image.pixels.size() * sizeof(std::uint32_t));
				const HGDIOBJ oldObj = SelectObject(memDc, dib);
				POINT srcPt{0, 0};
				POINT dstPt{cursorPos.x - m_image.hotX, cursorPos.y - m_image.hotY};
				SIZE sz{m_image.width, m_image.height};
				BLENDFUNCTION blend{};
				blend.BlendOp = AC_SRC_OVER;
				blend.SourceConstantAlpha = 255;
				blend.AlphaFormat = AC_SRC_ALPHA;
				if (UpdateLayeredWindow(window, screen, &dstPt, &sz, memDc, &srcPt, 0, &blend, ULW_ALPHA))
				{
					ShowWindow(window, SW_SHOWNOACTIVATE);
					SetTimer(window, HOST_CURSOR_OVERLAY_TIMER_ID, 10U, nullptr);
					ok = true;
				}
				SelectObject(memDc, oldObj);
			}
			if (memDc != nullptr)
				DeleteDC(memDc);
			if (dib != nullptr)
				DeleteObject(dib);
			if (screen != nullptr)
				ReleaseDC(nullptr, screen);
		}
		m_startedOk.store(ok, std::memory_order_release);
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_ready.store(true, std::memory_order_release);
		}
		m_readyCv.notify_all();
		if (ok)
		{
			POINT lastPos = cursorPos;
			MSG msg{};
			while (!m_stop.load(std::memory_order_acquire) && GetMessageW(&msg, nullptr, 0, 0) > 0)
			{
				if (msg.message == WM_TIMER && msg.wParam == HOST_CURSOR_OVERLAY_TIMER_ID)
				{
					POINT pos{};
					if (GetCursorPos(&pos) && (pos.x != lastPos.x || pos.y != lastPos.y))
					{
						lastPos = pos;
						SetWindowPos(window, HWND_TOPMOST, pos.x - m_image.hotX, pos.y - m_image.hotY,
							0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
					}
					continue;
				}
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			KillTimer(window, HOST_CURSOR_OVERLAY_TIMER_ID);
		}
		if (window != nullptr)
			DestroyWindow(window);
		m_threadId.store(0, std::memory_order_release);
	}

	bool m_captureExcludedSupported = false;
	RDSPremultipliedCursorImage m_image;
	std::thread m_worker;
	std::mutex m_mutex;
	std::condition_variable m_readyCv;
	std::atomic<DWORD> m_threadId{0};
	std::atomic<bool> m_stop{false};
	std::atomic<bool> m_ready{false};
	std::atomic<bool> m_startedOk{false};
	std::atomic<bool> m_physicalMouseTouched{false};
};

RDSSharingProbe::RDSSharingProbe()
	: m_session()
	, m_sharedDisplayDevice()
	, m_isOpen(false)
	, m_modernCapture(false)
	, m_qualityMode(RDSDisplayQualityMode::Crisp)
	, m_actualColorDepth(DEFAULT_HOST_COLOR_DEPTH)
	, m_animationsSuppressed(false)
	, m_minimumCaptureIntervalMs(DEFAULT_CAPTURE_INTERVAL_MS)
	, m_captureIntervalMs(DEFAULT_CAPTURE_INTERVAL_MS)
	, m_capturePacingSupported(true)
	, m_lastCapturePressure()
	, m_cursorOverlay(std::make_unique<RDSHostCursorOverlay>())
{
}

RDSSharingProbe::~RDSSharingProbe()
{
	close();
}

HRESULT RDSSharingProbe::init()
{
	if (m_session)
		return S_OK;

	return CoCreateInstance(
		__uuidof(RDPSession),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(m_session.ReleaseAndGetAddressOf()));
}

HRESULT RDSSharingProbe::open(bool preferLegacyColorDepth)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	if (m_isOpen)
		return S_OK;

	const RDSScopedDisplayDpi displayDpi;
	// Windows 10/11 supports 32-bit RDP8 GFX / AVC hardware encoding and FrameCaptureIntervalInMs.
	// However, when a legacy loopback viewer (e.g. Win7 mstscax without RDPGFX/AVC) connects to a
	// Win10/11 host, calling put_ColorDepth(16) AFTER Open() returns S_FALSE and leaves legacy
	// bitmap updates at 32bpp (~800 KB-1.25 MB/frame -> 1-2 fps). Opening pre-Open at 16bpp while
	// keeping EnableAvcCodecFullScreenMode=true lets Win7 negotiate true 16bpp RGB565 bitmaps while
	// Win8/10/11 GFX/AVC viewers still negotiate full 32bpp GPU acceleration automatically.
	// Windows 8/8.1 uses DXGI Desktop Duplication with up to 60 Hz (16 ms) capture; Windows 7 uses
	// the legacy mirror driver where 16-bit RGB565 pre-Open avoids RLE gradient bloat & black flashes.
	const bool modernCapture = IsWindows10OrGreater() != FALSE;
	const bool win8OrGreater = IsWindows8OrGreater() != FALSE;
	m_modernCapture = modernCapture;
	m_minimumCaptureIntervalMs = modernCapture
		? DEFAULT_CAPTURE_INTERVAL_MS
		: (win8OrGreater ? WIN8_CAPTURE_INTERVAL_MS : LEGACY_CAPTURE_INTERVAL_MS);
	m_captureIntervalMs = m_minimumCaptureIntervalMs;
	m_capturePacingSupported = true;
	m_capturePacingLastHr = S_OK;
	m_legacyOpenAudit.clear();
	long appliedLegacyDepth = 0;
	HRESULT result = E_FAIL;
	if (modernCapture)
	{
		const long preOpenDepth = preferLegacyColorDepth
			? LEGACY_HOST_COLOR_DEPTH
			: DEFAULT_HOST_COLOR_DEPTH;
		(void)m_session->put_ColorDepth(preOpenDepth);
		ConfigureHighRefreshSessionProperties(m_session.Get(), preferLegacyColorDepth);
		(void)ApplyFrameCaptureInterval(m_session.Get(), DEFAULT_CAPTURE_INTERVAL_MS);
		result = m_session->Open();
	}
	else
	{
		// On Win7, disable alpha-fade menu/balloon/selection transitions BEFORE Open() attaches
		// the mirror driver so "Windows 7 Basic" tray balloons and Start menu never fade through black.
		if (!win8OrGreater)
			suppressWindowAnimations();
		std::vector<long> candidates;
		if (IsEnvFlagEnabled(L"RDS_LEGACY_24BPP"))
			candidates = {LEGACY_OPT_IN_24BPP_COLOR_DEPTH, LEGACY_HOST_COLOR_DEPTH, 0, -1};
		else if (IsEnvFlagEnabled(L"RDS_LEGACY_32BPP"))
			candidates = {LEGACY_OPT_IN_32BPP_COLOR_DEPTH, LEGACY_OPT_IN_24BPP_COLOR_DEPTH, LEGACY_HOST_COLOR_DEPTH, 0, -1};
		else if (IsEnvFlagEnabled(L"RDS_LEGACY_16BPP"))
			candidates = {LEGACY_HOST_COLOR_DEPTH, 0, -1};
		else
			candidates = {LEGACY_HOST_COLOR_DEPTH, LEGACY_OPT_IN_24BPP_COLOR_DEPTH, 0, -1};

		bool needReinit = false;
		for (const long candidate : candidates)
		{
			if (needReinit)
			{
				m_session.Reset();
				const HRESULT initHr = init();
				if (FAILED(initHr))
				{
					result = initHr;
					wchar_t buf[64] = {};
					swprintf_s(buf, L"d%ld:init=0x%08lX;", candidate, static_cast<unsigned long>(initHr));
					m_legacyOpenAudit += buf;
					break;
				}
			}
			if (candidate > 0)
			{
				const HRESULT putHr = m_session->put_ColorDepth(candidate);
				if (FAILED(putHr))
				{
					wchar_t buf[64] = {};
					swprintf_s(buf, L"d%ld:put=0x%08lX;", candidate, static_cast<unsigned long>(putHr));
					m_legacyOpenAudit += buf;
					needReinit = true;
					continue;
				}
			}
			if (candidate >= 0)
				ConfigureLegacySessionProperties(m_session.Get());
			const HRESULT openHr = m_session->Open();
			{
				wchar_t buf[64] = {};
				swprintf_s(buf, L"d%ld:open=0x%08lX;", candidate, static_cast<unsigned long>(openHr));
				m_legacyOpenAudit += buf;
			}
			result = openHr;
			if (SUCCEEDED(openHr))
			{
				appliedLegacyDepth = candidate > 0 ? candidate : 0;
				break;
			}
			needReinit = true;
		}
		if (FAILED(result))
			restoreWindowAnimations();
	}
	if (SUCCEEDED(result))
	{
		m_isOpen = true;
		if (!m_priorityBoosted)
		{
			const HANDLE self = GetCurrentProcess();
			const DWORD currentClass = GetPriorityClass(self);
			if ((currentClass == NORMAL_PRIORITY_CLASS || currentClass == BELOW_NORMAL_PRIORITY_CLASS)
				&& SetPriorityClass(self, ABOVE_NORMAL_PRIORITY_CLASS) != FALSE)
			{
				m_savedPriorityClass = currentClass;
				m_priorityBoosted = true;
			}
		}
		if (!modernCapture)
		{
			long currentDepth = 0;
			// Never call put_ColorDepth() AFTER Open() on Win7/8: changing color depth post-Open
			// forces a second mirror-driver reset flash right after Open().
			if (SUCCEEDED(m_session->get_ColorDepth(&currentDepth)) && currentDepth > 0)
				m_actualColorDepth = currentDepth;
			else
				m_actualColorDepth = appliedLegacyDepth > 0 ? appliedLegacyDepth : LEGACY_HOST_COLOR_DEPTH;
			// Probe FrameCaptureIntervalInMs once honestly so host telemetry reports OS support truthfully.
			(void)applyCaptureInterval(m_minimumCaptureIntervalMs);
			m_qualityMode = win8OrGreater ? RDSDisplayQualityMode::Balanced : RDSDisplayQualityMode::Fast;
			// On Win7 only, notify Explorer's taskbar tooltip cache and asynchronously repaint the
			// Start Orb once Win7 finishes transitioning into Windows 7 Basic behind the mirror driver.
			if (!win8OrGreater)
				RefreshLegacyTaskbarLayeredElements(true, true);
		}
		else
		{
			long currentDepth = 0;
			const long expectedDepth = preferLegacyColorDepth
				? LEGACY_HOST_COLOR_DEPTH
				: DEFAULT_HOST_COLOR_DEPTH;
			m_actualColorDepth = (SUCCEEDED(m_session->get_ColorDepth(&currentDepth)) && currentDepth > 0)
				? currentDepth : expectedDepth;
			m_qualityMode = RDSDisplayQualityMode::Crisp;
			(void)applyCaptureInterval(DEFAULT_CAPTURE_INTERVAL_MS);
		}
	}
	return result;
}

HRESULT RDSSharingProbe::checkTransportStreamSupport() const
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession2> session2;
	return m_session.As(&session2);
}

HRESULT RDSSharingProbe::createInvitation(std::wstring *connectionString)
{
	return createInvitation(L"M0Probe", connectionString);
}

HRESULT RDSSharingProbe::createInvitation(
	const std::wstring &groupName,
	std::wstring *connectionString)
{
	if (connectionString == nullptr)
		return E_POINTER;
	connectionString->clear();
	if (!m_isOpen)
		return CO_E_NOTINITIALIZED;
	if (groupName.empty())
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitationManager> invitationManager;
	HRESULT result = m_session->get_Invitations(invitationManager.GetAddressOf());
	if (FAILED(result))
		return result;

	const std::wstring authenticationName = L"RemoteDesktop-" + groupName;
	RDSScopedBStr authentication(authenticationName.c_str());
	RDSScopedBStr group(groupName.c_str());
	RDSScopedBStr password(L"");
	if (!authentication.isValid() || !group.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitation> invitation;
	result = invitationManager->CreateInvitation(
		authentication.value(),
		group.value(),
		password.value(),
		1,
		invitation.GetAddressOf());
	if (FAILED(result))
		return result;

	RDSScopedBStr invitationText;
	result = invitation->get_ConnectionString(invitationText.receive());
	if (FAILED(result))
		return result;
	if (!invitationText.isValid())
		return E_UNEXPECTED;

	*connectionString = invitationText.string();
	return S_OK;
}

HRESULT RDSSharingProbe::connectUsingTransportStream(
	IRDPSRAPITransportStream *stream,
	const std::wstring &groupName,
	const std::wstring &attendeeName)
{
	if (stream == nullptr || groupName.empty() || attendeeName.empty())
		return E_INVALIDARG;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;

	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession2> session2;
	HRESULT result = m_session.As(&session2);
	if (FAILED(result))
		return result;

	RDSScopedBStr group(groupName.c_str());
	RDSScopedBStr attendee(attendeeName.c_str());
	if (!group.isValid() || !attendee.isValid())
		return E_OUTOFMEMORY;
	return session2->ConnectUsingTransportStream(
		stream,
		group.value(),
		attendee.value());
}

HRESULT RDSSharingProbe::setAttendeeControlLevel(
	const std::wstring &attendeeName,
	CTRL_LEVEL controlLevel,
	int *changedAttendees)
{
	return setAttendeeControlLevel(attendeeName, controlLevel, true, changedAttendees);
}

HRESULT RDSSharingProbe::setAttendeeInputLevel(const std::wstring &attendeeName, CTRL_LEVEL controlLevel)
{
	int changedAttendees = 0;
	return setAttendeeControlLevel(attendeeName, controlLevel, false, &changedAttendees);
}

void RDSSharingProbe::disconnectAttendee(const std::wstring &attendeeName)
{
	if (!m_isOpen || !m_session || attendeeName.empty())
		return;
	Microsoft::WRL::ComPtr<IRDPSRAPIAttendeeManager> manager;
	if (FAILED(m_session->get_Attendees(manager.GetAddressOf())) || !manager)
		return;
	Microsoft::WRL::ComPtr<IUnknown> unknownEnumerator;
	if (FAILED(manager->get__NewEnum(unknownEnumerator.GetAddressOf())) || !unknownEnumerator)
		return;
	Microsoft::WRL::ComPtr<IEnumVARIANT> enumerator;
	if (FAILED(unknownEnumerator.As(&enumerator)) || !enumerator)
		return;
	while (true)
	{
		VARIANT item;
		VariantInit(&item);
		ULONG fetched = 0;
		const HRESULT nextResult = enumerator->Next(1, &item, &fetched);
		if (nextResult != S_OK || fetched != 1)
		{
			VariantClear(&item);
			break;
		}
		Microsoft::WRL::ComPtr<IRDPSRAPIAttendee> attendee;
		if (item.vt == VT_DISPATCH && item.pdispVal != nullptr)
			item.pdispVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		else if (item.vt == VT_UNKNOWN && item.punkVal != nullptr)
			item.punkVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		if (attendee)
		{
			RDSScopedBStr remoteName;
			if (SUCCEEDED(attendee->get_RemoteName(remoteName.receive()))
				&& remoteName.string() == attendeeName)
			{
				(void)attendee->TerminateConnection();
			}
		}
		VariantClear(&item);
	}
}

HRESULT RDSSharingProbe::setAttendeeControlLevel(
	const std::wstring &attendeeName,
	CTRL_LEVEL controlLevel,
	bool updateChannelAccess,
	int *changedAttendees)
{
	if (changedAttendees == nullptr)
		return E_POINTER;
	*changedAttendees = 0;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const bool validControlLevel = controlLevel == CTRL_LEVEL_VIEW
		|| controlLevel == CTRL_LEVEL_INTERACTIVE;
	if (attendeeName.empty() || !validControlLevel)
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPIAttendeeManager> manager;
	HRESULT result = m_session->get_Attendees(manager.GetAddressOf());
	if (FAILED(result))
		return result;

	Microsoft::WRL::ComPtr<IUnknown> unknownEnumerator;
	result = manager->get__NewEnum(unknownEnumerator.GetAddressOf());
	if (FAILED(result))
		return result;
	Microsoft::WRL::ComPtr<IEnumVARIANT> enumerator;
	result = unknownEnumerator.As(&enumerator);
	if (FAILED(result))
		return result;

	while (true)
	{
		VARIANT item;
		VariantInit(&item);
		ULONG fetched = 0;
		result = enumerator->Next(1, &item, &fetched);
		if (result != S_OK || fetched != 1)
		{
			VariantClear(&item);
			break;
		}

		Microsoft::WRL::ComPtr<IRDPSRAPIAttendee> attendee;
		if (item.vt == VT_DISPATCH && item.pdispVal != nullptr)
			item.pdispVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		else if (item.vt == VT_UNKNOWN && item.punkVal != nullptr)
			item.punkVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		HRESULT controlResult = S_OK;
		if (attendee)
		{
			RDSScopedBStr remoteName;
			if (SUCCEEDED(attendee->get_RemoteName(remoteName.receive()))
				&& remoteName.string() == attendeeName)
			{
				controlResult = attendee->put_ControlLevel(controlLevel);
				if (SUCCEEDED(controlResult))
				{
					++(*changedAttendees);
					long id = CONST_ATTENDEE_ID_HOST;
					if (updateChannelAccess && SUCCEEDED(attendee->get_Id(&id)) && id > CONST_ATTENDEE_ID_HOST)
					{
						if (m_whiteboardChannel.isOpen())
						{
							if (controlLevel == CTRL_LEVEL_INTERACTIVE)
							{
								if (m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST && m_whiteboardAttendee != id)
									m_whiteboardChannel.setAccess(m_whiteboardAttendee, false);
								m_whiteboardAttendee = SUCCEEDED(m_whiteboardChannel.setAccess(id, true)) ? id : CONST_ATTENDEE_ID_HOST;
							}
							else if (controlLevel == CTRL_LEVEL_VIEW && m_whiteboardAttendee == id)
							{
								m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
								m_whiteboardChannel.setAccess(id, false);
							}
						}
						if (m_audioChannel.isOpen())
						{
							if (controlLevel == CTRL_LEVEL_INTERACTIVE || controlLevel == CTRL_LEVEL_VIEW)
								(void)m_audioChannel.setAccess(id, true);
							else if (controlLevel == CTRL_LEVEL_NONE)
								(void)m_audioChannel.setAccess(id, false);
						}
						if (m_displayOptionsChannel.isOpen())
						{
							if (controlLevel == CTRL_LEVEL_INTERACTIVE)
							{
								if (m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST && m_displayOptionsAttendee != id)
									m_displayOptionsChannel.setAccess(m_displayOptionsAttendee, false);
								m_displayOptionsAttendee = SUCCEEDED(m_displayOptionsChannel.setAccess(id, true))
									? id : CONST_ATTENDEE_ID_HOST;
								m_hasSentHostCursor = false;
								if (!m_modernCapture && m_qualityMode != RDSDisplayQualityMode::Crisp && !m_animationsSuppressed)
									suppressWindowAnimations();
							}
							else if (controlLevel == CTRL_LEVEL_VIEW)
							{
								// Keep viewing display options & latency telemetry independent of keyboard/mouse control:
								// - Newly streaming view-only attendees get display-options access if unassigned.
								// - Releasing interactive control preserves quality/wallpaper/animations and only
								//   restores the host physical cursor.
								if (m_displayOptionsAttendee == CONST_ATTENDEE_ID_HOST)
								{
									m_displayOptionsAttendee = SUCCEEDED(m_displayOptionsChannel.setAccess(id, true))
										? id : CONST_ATTENDEE_ID_HOST;
									if (!m_modernCapture && m_qualityMode != RDSDisplayQualityMode::Crisp && !m_animationsSuppressed)
										suppressWindowAnimations();
								}
								if (m_displayOptionsAttendee == id)
								{
									m_hasSentHostCursor = false;
									(void)setHostCursorHidden(false);
								}
							}
						}
					}
				}
			}
		}
		VariantClear(&item);
		if (FAILED(controlResult))
			return controlResult;
	}

	if (*changedAttendees == 0)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	return S_OK;
}

HRESULT RDSSharingProbe::selectNextSharedDisplay(std::wstring *description)
{
	if (description == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const std::vector<RDSDisplayInformation> displays = EnumerateDisplays();
	if (displays.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	if (displays.size() == 1U)
	{
		*description = DisplayDescription(displays.front(), 0U, 1U);
		return setSharedDesktopRect(displays.front().bounds);
	}

	auto current = std::find_if(
		displays.begin(),
		displays.end(),
		[this](const RDSDisplayInformation &display) {
			return display.device == m_sharedDisplayDevice;
		});
	if (m_sharedDisplayDevice.empty())
		m_sharedDisplayDevice = displays.front().device;
	else if (current == displays.end() || ++current == displays.end())
		m_sharedDisplayDevice.clear();
	else
		m_sharedDisplayDevice = current->device;
	return refreshSharedDisplay(description);
}

HRESULT RDSSharingProbe::refreshSharedDisplay(std::wstring *description)
{
	if (description == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const std::vector<RDSDisplayInformation> displays = EnumerateDisplays();
	if (displays.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

	if (!m_sharedDisplayDevice.empty())
	{
		const auto selected = std::find_if(
			displays.begin(),
			displays.end(),
			[this](const RDSDisplayInformation &display) {
				return display.device == m_sharedDisplayDevice;
			});
		if (selected != displays.end())
		{
			const std::size_t index = static_cast<std::size_t>(std::distance(displays.begin(), selected));
			*description = DisplayDescription(*selected, index, displays.size());
			return setSharedDesktopRect(selected->bounds);
		}
		m_sharedDisplayDevice.clear();
	}
	RECT bounds{};
	for (const auto &display : displays)
		UnionRect(&bounds, &bounds, &display.bounds);
	*description = displays.size() > 1U
		? (L"全部显示器（共 " + std::to_wstring(displays.size()) + L" 台）"
			+ std::to_wstring(bounds.right - bounds.left) + L"x"
			+ std::to_wstring(bounds.bottom - bounds.top))
		: DisplayDescription(displays.front(), 0U, 1U);
	return setSharedDesktopRect(bounds);
}

HRESULT RDSSharingProbe::setSharedDesktopRect(const RECT &bounds)
{
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	if (IsRectEmpty(&bounds))
		return E_INVALIDARG;
	const RDSScopedDisplayDpi displayDpi;
	return m_session->SetDesktopSharedRect(bounds.left, bounds.top, bounds.right, bounds.bottom);
}

HRESULT RDSSharingProbe::getSharedDesktopRect(RECT *bounds) const
{
	if (bounds == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const RDSScopedDisplayDpi displayDpi;
	return m_session->GetDesktopSharedRect(
		&bounds->left,
		&bounds->top,
		&bounds->right,
		&bounds->bottom);
}

HRESULT RDSSharingProbe::enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_session->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result) ? m_whiteboardChannel.open(m_session.Get(), manager.Get(), std::move(receive)) : result;
}

HRESULT RDSSharingProbe::sendWhiteboard(const RDSWhiteboardMessage &message)
{
	return m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST
		? m_whiteboardChannel.send(m_whiteboardAttendee, message) : E_ACCESSDENIED;
}

bool RDSSharingProbe::isWhiteboardAttendee(long attendee) const
{
	return attendee > CONST_ATTENDEE_ID_HOST && attendee == m_whiteboardAttendee;
}

void RDSSharingProbe::resetWhiteboardAttendee()
{
	if (m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST && m_whiteboardChannel.isOpen())
		m_whiteboardChannel.setAccess(m_whiteboardAttendee, false);
	m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
}

HRESULT RDSSharingProbe::enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
	RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch,
	RDSRdpDisplayOptionsChannel::ReceiveTelemetry receiveTelemetry)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_session->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_displayOptionsChannel.open(m_session.Get(), manager.Get(),
			std::move(receive), std::move(receiveBatch), std::move(receiveTelemetry))
		: result;
}

HRESULT RDSSharingProbe::sendDisplayOption(RDSDisplayOptionOperation operation)
{
	return m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST
		? m_displayOptionsChannel.send(m_displayOptionsAttendee, operation)
		: E_ACCESSDENIED;
}

HRESULT RDSSharingProbe::sendDisplayTelemetry(const RDSDisplayTelemetryMessage &message)
{
	return m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST
		? m_displayOptionsChannel.sendTelemetry(m_displayOptionsAttendee, message)
		: E_ACCESSDENIED;
}

HRESULT RDSSharingProbe::sendBatchGrant(std::uint64_t controlGeneration)
{
	return m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST
		? m_displayOptionsChannel.sendBatch(m_displayOptionsAttendee,
			{RDSRdpBatchOperation::GrantRdpBatchOperation, controlGeneration, 0, {}})
		: E_ACCESSDENIED;
}

bool RDSSharingProbe::isDisplayOptionsAttendee(long attendee) const
{
	return attendee > CONST_ATTENDEE_ID_HOST && attendee == m_displayOptionsAttendee;
}

HRESULT RDSSharingProbe::enableAudio(RDSRdpAudioChannel::Receive receive)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_session->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_audioChannel.open(m_session.Get(), manager.Get(), std::move(receive))
		: result;
}

HRESULT RDSSharingProbe::sendAudioControl(long attendee, RDSAudioChannelMessageKind kind, std::wstring_view errorCode)
{
	return attendee > CONST_ATTENDEE_ID_HOST
		? m_audioChannel.sendControl(attendee, kind, errorCode)
		: E_INVALIDARG;
}

HRESULT RDSSharingProbe::sendAudioData(long attendee, const std::uint8_t *data, std::size_t length)
{
	return attendee > CONST_ATTENDEE_ID_HOST
		? m_audioChannel.sendData(attendee, data, length)
		: E_INVALIDARG;
}

bool RDSSharingProbe::isAudioChannelOpen() const
{
	return m_audioChannel.isOpen();
}

void RDSSharingProbe::disableAudio()
{
	m_audioChannel.close();
}

void RDSSharingProbe::onControlEnded()
{
	// Releasing/revoking keyboard-mouse control must NEVER reset the viewer's chosen quality mode,
	// wallpaper setting, or Win7 animation suppression; only restore the host physical cursor.
	m_hasSentHostCursor = false;
	(void)setHostCursorHidden(false);
}

void RDSSharingProbe::resetDisplayOptionsAttendee(bool resetSessionDisplay)
{
	if (m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST && m_displayOptionsChannel.isOpen())
		m_displayOptionsChannel.setAccess(m_displayOptionsAttendee, false);
	m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	m_hasSentHostCursor = false;
	(void)setHostCursorHidden(false);
	if (!resetSessionDisplay)
		return;
	(void)setWallpaperHidden(false);
	if (m_modernCapture)
	{
		m_legacyViewerMode = false;
		applyModernColorDepth(DEFAULT_HOST_COLOR_DEPTH);
		if (setDisplayQualityMode(RDSDisplayQualityMode::Crisp) != S_OK)
			restoreWindowAnimations();
	}
	else
	{
		// Keep legacy sharing session warm without toggling SystemParametersInfoW mid-cooldown;
		// restoreWindowAnimations() runs cleanly once when close() actually tears down the session.
		m_qualityMode = RDSDisplayQualityMode::Fast;
	}
}

void RDSSharingProbe::suppressWindowAnimations()
{
	// Update session memory only (flags=0, zero WM_SETTINGCHANGE broadcast and zero DWM
	// composition teardown) so Win7/8/10/11 hosts never black-flash or force browser redraws.
	if (!m_savedAnimationValid)
	{
		ANIMATIONINFO info{};
		info.cbSize = sizeof(info);
		if (SystemParametersInfoW(SPI_GETANIMATION, info.cbSize, &info, 0) && info.iMinAnimate != 0)
		{
			ANIMATIONINFO disabled = info;
			disabled.iMinAnimate = 0;
			if (SystemParametersInfoW(SPI_SETANIMATION, disabled.cbSize, &disabled, 0))
			{
				m_savedAnimation = info;
				m_savedAnimationValid = true;
			}
		}
	}
	// Disable client-area control animations (including Win7 UxTheme Start Orb / taskbar hover
	// cross-fades that premultiply onto black under the 16bpp mirror driver) in session memory
	// only (flags=0). On legacy Win7/8, still skip SPI_SETDROPSHADOW / combo animation flags so
	// we avoid triggering Explorer/browser frame repaints.
	if (!m_savedClientAreaAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, nullptr, 0))
			{
				m_savedClientAreaAnimation = enabled;
				m_savedClientAreaAnimationValid = true;
			}
		}
	}
	if (!m_savedDragFullWindowsValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETDRAGFULLWINDOWS, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETDRAGFULLWINDOWS, FALSE, nullptr, 0))
			{
				m_savedDragFullWindows = enabled;
				m_savedDragFullWindowsValid = true;
			}
		}
	}
	if (!m_savedMenuAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETMENUANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETMENUANIMATION, 0, nullptr, 0))
			{
				m_savedMenuAnimation = enabled;
				m_savedMenuAnimationValid = true;
			}
		}
	}
	// On Win7 16-bit RdpEncom mirror driver, WS_EX_LAYERED alpha-fade animations premultiply onto
	// a black backing buffer, causing the Start menu, right-click "刷新" selection, and the
	// "Windows 7 Basic" tray balloon to slowly turn solid black for several seconds before vanishing.
	if (!m_savedMenuFadeValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETMENUFADE, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETMENUFADE, 0, nullptr, 0))
			{
				m_savedMenuFade = enabled;
				m_savedMenuFadeValid = true;
			}
		}
	}
	if (!m_savedSelectionFadeValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETSELECTIONFADE, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETSELECTIONFADE, 0, nullptr, 0))
			{
				m_savedSelectionFade = enabled;
				m_savedSelectionFadeValid = true;
			}
		}
	}
	if (m_modernCapture && !m_savedDropShadowValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETDROPSHADOW, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETDROPSHADOW, 0, nullptr, 0))
			{
				m_savedDropShadow = enabled;
				m_savedDropShadowValid = true;
			}
		}
	}
	if (!m_savedSmoothScrollingValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETLISTBOXSMOOTHSCROLLING, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETLISTBOXSMOOTHSCROLLING, 0, nullptr, 0))
			{
				m_savedSmoothScrolling = enabled;
				m_savedSmoothScrollingValid = true;
			}
		}
	}
	if (m_modernCapture && !m_savedComboAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETCOMBOBOXANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETCOMBOBOXANIMATION, 0, nullptr, 0))
			{
				m_savedComboAnimation = enabled;
				m_savedComboAnimationValid = true;
			}
		}
	}
	bool tooltipSettingChanged = false;
	if (!m_savedTooltipAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETTOOLTIPANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETTOOLTIPANIMATION, 0, nullptr, 0))
			{
				m_savedTooltipAnimation = enabled;
				m_savedTooltipAnimationValid = true;
				tooltipSettingChanged = true;
			}
		}
	}
	if (!m_savedTooltipFadeValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETTOOLTIPFADE, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETTOOLTIPFADE, 0, nullptr, 0))
			{
				m_savedTooltipFade = enabled;
				m_savedTooltipFadeValid = true;
				tooltipSettingChanged = true;
			}
		}
	}
	if (!m_modernCapture && tooltipSettingChanged)
		RefreshLegacyTaskbarLayeredElements(true, false);
	m_animationsSuppressed = true;
}

HRESULT RDSSharingProbe::setWallpaperHidden(bool hidden)
{
	if (hidden == m_wallpaperHidden)
		return S_OK;
	if (hidden)
	{
		// Prefer IDesktopWallpaper::Enable(FALSE) on Windows 8/10/11: works cleanly with
		// Windows Spotlight, slideshows, and multi-monitor setups without touching registry paths.
		if (IsWindows8OrGreater() != FALSE)
		{
			Microsoft::WRL::ComPtr<IDesktopWallpaper> desktopWallpaper;
			if (SUCCEEDED(CoCreateInstance(
				CLSID_DesktopWallpaper,
				nullptr,
				CLSCTX_LOCAL_SERVER,
				IID_PPV_ARGS(desktopWallpaper.GetAddressOf())))
				&& SUCCEEDED(desktopWallpaper->Enable(FALSE)))
			{
				m_wallpaperUsedCom = true;
				m_wallpaperHidden = true;
				return S_OK;
			}
		}
		m_wallpaperUsedCom = false;
		std::array<wchar_t, 4096> currentWallpaper{};
		if (!SystemParametersInfoW(
			SPI_GETDESKWALLPAPER,
			static_cast<UINT>(currentWallpaper.size()),
			currentWallpaper.data(),
			0))
		{
			return HRESULT_FROM_WIN32(GetLastError());
		}
		m_savedWallpaper.assign(currentWallpaper.data());
		m_savedWallpaperWasSolid = m_savedWallpaper.empty();
		if (!m_savedWallpaperWasSolid)
		{
			wchar_t emptyPath[] = L"";
			// Broadcast repaint without SPIF_UPDATEINIFILE so the original wallpaper path remains in registry.
			if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, emptyPath, SPIF_SENDCHANGE))
			{
				const DWORD error = GetLastError();
				m_savedWallpaper.clear();
				return HRESULT_FROM_WIN32(error);
			}
		}
		m_wallpaperHidden = true;
		return S_OK;
	}
	m_wallpaperHidden = false;
	HRESULT result = S_OK;
	if (m_wallpaperUsedCom)
	{
		m_wallpaperUsedCom = false;
		Microsoft::WRL::ComPtr<IDesktopWallpaper> desktopWallpaper;
		result = CoCreateInstance(
			CLSID_DesktopWallpaper,
			nullptr,
			CLSCTX_LOCAL_SERVER,
			IID_PPV_ARGS(desktopWallpaper.GetAddressOf()));
		if (SUCCEEDED(result))
			result = desktopWallpaper->Enable(TRUE);
		return result;
	}
	if (!m_savedWallpaperWasSolid && !m_savedWallpaper.empty())
	{
		if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, m_savedWallpaper.data(), SPIF_SENDCHANGE))
			result = HRESULT_FROM_WIN32(GetLastError());
	}
	m_savedWallpaper.clear();
	m_savedWallpaperWasSolid = false;
	return result;
}

bool RDSSharingProbe::isWallpaperHidden() const
{
	return m_wallpaperHidden;
}

HRESULT RDSSharingProbe::setHostCursorHidden(bool hidden)
{
	if (hidden == m_hostCursorHidden)
		return S_OK;
	if (hidden)
	{
		EnsureHostCursorRestoreHooks();
		// Capture the real system arrow BEFORE SetSystemCursor replaces system cursors so
		// Win10 2004+/Win11 can display a capture-excluded local mirror cursor on the physical screen.
		RDSPremultipliedCursorImage arrowImage;
		bool mirrorStarted = false;
		if (m_cursorOverlay && m_cursorOverlay->supportsCaptureExcluded()
			&& CaptureCursorToPremultipliedImage(LoadCursorW(nullptr, IDC_ARROW), &arrowImage))
		{
			mirrorStarted = m_cursorOverlay->startMirror(arrowImage);
		}
		const HCURSOR baseBlank = CreateHostTransparentCursor(m_modernCapture);
		if (baseBlank == nullptr)
		{
			if (m_cursorOverlay)
				m_cursorOverlay->stop();
			return HRESULT_FROM_WIN32(GetLastError());
		}
		bool anyReplaced = false;
		for (const DWORD cursorId : HOST_SYSTEM_CURSOR_IDS)
		{
			const HCURSOR copy = reinterpret_cast<HCURSOR>(CopyIcon(baseBlank));
			if (copy == nullptr)
				continue;
			if (SetSystemCursor(copy, cursorId))
				anyReplaced = true;
			else
				DestroyIcon(copy);
		}
		DestroyIcon(baseBlank);
		if (!anyReplaced)
		{
			if (m_cursorOverlay)
				m_cursorOverlay->stop();
			SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
			return HRESULT_FROM_WIN32(GetLastError());
		}
		if (!mirrorStarted && m_cursorOverlay)
		{
			// On Win7/legacy hosts without WDA_EXCLUDEFROMCAPTURE, watch raw physical mouse input
			// so touching the host's physical mouse immediately restores the real cursor.
			m_cursorOverlay->startPhysicalMouseWatch();
		}
		m_hostCursorHidden = true;
		g_hostSystemCursorsHidden.store(true, std::memory_order_release);
		return S_OK;
	}
	if (m_cursorOverlay)
		m_cursorOverlay->stop();
	m_hostCursorHidden = false;
	g_hostSystemCursorsHidden.store(false, std::memory_order_release);
	return SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0)
		? S_OK
		: HRESULT_FROM_WIN32(GetLastError());
}

bool RDSSharingProbe::isHostCursorHidden() const
{
	return m_hostCursorHidden;
}

bool RDSSharingProbe::supportsCaptureExcludedCursor() const
{
	return m_cursorOverlay && m_cursorOverlay->supportsCaptureExcluded();
}

HRESULT RDSSharingProbe::applyCaptureInterval(long intervalMs)
{
	if (!m_capturePacingSupported)
		return S_FALSE;
	const HRESULT result = ApplyFrameCaptureInterval(m_session.Get(), intervalMs);
	m_capturePacingLastHr = result;
	if (result == S_OK)
		m_captureIntervalMs = intervalMs;
	else if (!m_modernCapture || result == S_FALSE
		|| IsCapturePacingUnsupportedResult(result) || result == E_ACCESSDENIED)
		m_capturePacingSupported = false;
	return result;
}

void RDSSharingProbe::applyModernColorDepth(long bitsPerPixel)
{
	if (!m_modernCapture || !m_isOpen || !m_session)
		return;
	if (m_actualColorDepth == bitsPerPixel)
		return;
	// On Win10/11 RDPSession, put_ColorDepth() returns S_FALSE (0x1, SUCCEEDED) and applies
	// cleanly post-Open without triggering a legacy mirror-driver black flash.
	if (SUCCEEDED(m_session->put_ColorDepth(bitsPerPixel)))
	{
		long currentDepth = 0;
		if (SUCCEEDED(m_session->get_ColorDepth(&currentDepth)) && currentDepth > 0)
			m_actualColorDepth = currentDepth;
		else
			m_actualColorDepth = bitsPerPixel;
	}
}

void RDSSharingProbe::setLegacyViewerMode(bool legacy)
{
	if (!m_modernCapture || m_legacyViewerMode == legacy)
		return;
	m_legacyViewerMode = legacy;
	if (m_isOpen && m_session)
	{
		if (legacy)
		{
			(void)setDisplayQualityMode(RDSDisplayQualityMode::Fast);
		}
		else
		{
			applyModernColorDepth(DEFAULT_HOST_COLOR_DEPTH);
			if (setDisplayQualityMode(RDSDisplayQualityMode::Crisp) != S_OK)
				restoreWindowAnimations();
		}
	}
}

bool RDSSharingProbe::isLegacyViewerMode() const
{
	return m_legacyViewerMode;
}

HRESULT RDSSharingProbe::setDisplayQualityMode(RDSDisplayQualityMode mode)
{
	if (m_isOpen && m_session)
	{
		if (m_modernCapture)
		{
			const long targetDepth = (m_legacyViewerMode && mode != RDSDisplayQualityMode::Crisp)
				? LEGACY_HOST_COLOR_DEPTH
				: DEFAULT_HOST_COLOR_DEPTH;
			applyModernColorDepth(targetDepth);
			const long baseIntervalMs = (m_legacyViewerMode && mode == RDSDisplayQualityMode::Fast)
				? LEGACY_VIEWER_BASE_INTERVAL_MS
				: PacingProfileForMode(mode, true).baseMs;
			const long intervalMs = (std::max)(m_minimumCaptureIntervalMs, baseIntervalMs);
			if (intervalMs != m_captureIntervalMs)
			{
				const HRESULT result = applyCaptureInterval(intervalMs);
				if (result != S_OK)
					return result;
			}
			if (mode == RDSDisplayQualityMode::Fast
				|| (m_legacyViewerMode && mode == RDSDisplayQualityMode::Balanced))
			{
				suppressWindowAnimations();
			}
			else
			{
				restoreWindowAnimations();
			}
		}
		else
		{
			// On legacy Win7/8, NEVER call put_ColorDepth() after Open(). On Win7, keep
			// lightweight animation suppression fixed once to avoid Aero/Basic flicker; on Win8/8.1
			// (always-on DWM), toggle animations cleanly per mode while adjusting capture pacing.
			if (IsWindows8OrGreater() != FALSE)
			{
				if (mode == RDSDisplayQualityMode::Fast)
					suppressWindowAnimations();
				else
					restoreWindowAnimations();
			}
			else if (!m_animationsSuppressed)
			{
				suppressWindowAnimations();
			}
			if (m_capturePacingSupported)
			{
				const long baseMs = (IsWindows8OrGreater() != FALSE && mode != RDSDisplayQualityMode::Fast)
					? WIN8_CAPTURE_INTERVAL_MS
					: PacingProfileForMode(mode, false).baseMs;
				const long intervalMs = (std::max)(m_minimumCaptureIntervalMs, baseMs);
				if (intervalMs != m_captureIntervalMs)
					(void)applyCaptureInterval(intervalMs);
			}
		}
	}
	m_qualityMode = mode;
	m_capturePressureStreak = 0;
	m_lastCapturePressure = {};
	return S_OK;
}

RDSDisplayQualityMode RDSSharingProbe::displayQualityMode() const
{
	return m_qualityMode;
}

RDSDisplayTelemetryMessage RDSSharingProbe::buildHostDisplayStatus() const
{
	RDSDisplayTelemetryMessage status;
	status.operation = RDSDisplayTelemetryOperation::HostStatusDisplayTelemetry;
	status.modernCapture = m_modernCapture;
	status.pacingSupported = m_capturePacingSupported;
	status.colorDepth = m_actualColorDepth;
	status.animationsSuppressed = m_animationsSuppressed;
	status.qualityMode = static_cast<long>(m_qualityMode);
	status.mirrorCursorSupported = supportsCaptureExcludedCursor();
	return status;
}

HRESULT RDSSharingProbe::lastCapturePacingResult() const
{
	return m_capturePacingLastHr;
}

void RDSSharingProbe::restoreWindowAnimations()
{
	const bool restoreLegacyTooltips = !m_modernCapture
		&& (m_savedTooltipFadeValid || m_savedTooltipAnimationValid);
	if (m_savedTooltipFadeValid)
	{
		SystemParametersInfoW(
			SPI_SETTOOLTIPFADE,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedTooltipFade != FALSE ? 1U : 0U)),
			0);
		m_savedTooltipFadeValid = false;
		m_savedTooltipFade = FALSE;
	}
	if (m_savedTooltipAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETTOOLTIPANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedTooltipAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedTooltipAnimationValid = false;
		m_savedTooltipAnimation = FALSE;
	}
	if (m_savedComboAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETCOMBOBOXANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedComboAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedComboAnimationValid = false;
		m_savedComboAnimation = FALSE;
	}
	if (m_savedSmoothScrollingValid)
	{
		SystemParametersInfoW(
			SPI_SETLISTBOXSMOOTHSCROLLING,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedSmoothScrolling != FALSE ? 1U : 0U)),
			0);
		m_savedSmoothScrollingValid = false;
		m_savedSmoothScrolling = FALSE;
	}
	if (m_savedDropShadowValid)
	{
		SystemParametersInfoW(
			SPI_SETDROPSHADOW,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedDropShadow != FALSE ? 1U : 0U)),
			0);
		m_savedDropShadowValid = false;
		m_savedDropShadow = FALSE;
	}
	if (m_savedSelectionFadeValid)
	{
		SystemParametersInfoW(
			SPI_SETSELECTIONFADE,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedSelectionFade != FALSE ? 1U : 0U)),
			0);
		m_savedSelectionFadeValid = false;
		m_savedSelectionFade = FALSE;
	}
	if (m_savedMenuFadeValid)
	{
		SystemParametersInfoW(
			SPI_SETMENUFADE,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedMenuFade != FALSE ? 1U : 0U)),
			0);
		m_savedMenuFadeValid = false;
		m_savedMenuFade = FALSE;
	}
	if (m_savedMenuAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETMENUANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedMenuAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedMenuAnimationValid = false;
		m_savedMenuAnimation = FALSE;
	}
	if (m_savedDragFullWindowsValid)
	{
		SystemParametersInfoW(SPI_SETDRAGFULLWINDOWS, m_savedDragFullWindows != FALSE ? TRUE : FALSE, nullptr, 0);
		m_savedDragFullWindowsValid = false;
		m_savedDragFullWindows = FALSE;
	}
	if (m_savedClientAreaAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETCLIENTAREAANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedClientAreaAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedClientAreaAnimationValid = false;
		m_savedClientAreaAnimation = FALSE;
	}
	if (m_savedAnimationValid)
	{
		SystemParametersInfoW(SPI_SETANIMATION, m_savedAnimation.cbSize, &m_savedAnimation, 0);
		m_savedAnimationValid = false;
		m_savedAnimation = {};
	}
	if (restoreLegacyTooltips)
		RefreshLegacyTaskbarLayeredElements(true, false);
	m_animationsSuppressed = false;
}

void RDSSharingProbe::restoreDesktopEffects()
{
	(void)setHostCursorHidden(false);
	(void)setWallpaperHidden(false);
	restoreWindowAnimations();
}

void RDSSharingProbe::close()
{
	m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
	m_whiteboardChannel.close();
	m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	m_hasSentHostCursor = false;
	m_displayOptionsChannel.close();
	m_audioChannel.close();
	restoreDesktopEffects();
	if (m_isOpen && m_session)
		m_session->Close();
	m_isOpen = false;
	m_modernCapture = false;
	m_legacyViewerMode = false;
	m_qualityMode = RDSDisplayQualityMode::Crisp;
	m_actualColorDepth = DEFAULT_HOST_COLOR_DEPTH;
	m_animationsSuppressed = false;
	m_minimumCaptureIntervalMs = DEFAULT_CAPTURE_INTERVAL_MS;
	m_captureIntervalMs = DEFAULT_CAPTURE_INTERVAL_MS;
	m_capturePacingSupported = true;
	m_capturePacingLastHr = S_OK;
	if (m_priorityBoosted)
	{
		const HANDLE self = GetCurrentProcess();
		if (GetPriorityClass(self) == ABOVE_NORMAL_PRIORITY_CLASS && m_savedPriorityClass != 0)
			(void)SetPriorityClass(self, m_savedPriorityClass);
		m_savedPriorityClass = 0;
		m_priorityBoosted = false;
	}
	m_capturePressureStreak = 0;
	m_lastCapturePressure = {};
	m_sharedDisplayDevice.clear();
	m_session.Reset();
}

HRESULT RDSSharingProbe::updateCapturePacing(std::uint64_t queuedMilliseconds)
{
	if (!m_isOpen || !m_capturePacingSupported)
		return S_FALSE;
	const bool crisp = m_qualityMode == RDSDisplayQualityMode::Crisp;
	const bool legacyCapture = !m_modernCapture && m_minimumCaptureIntervalMs >= LEGACY_CAPTURE_INTERVAL_MS;
	const bool win8Capture = !m_modernCapture && !legacyCapture;
	RDSCapturePacingProfile profile = PacingProfileForMode(
		(legacyCapture || m_legacyViewerMode) && crisp ? RDSDisplayQualityMode::Balanced : m_qualityMode,
		!legacyCapture);
	if (m_modernCapture && m_legacyViewerMode && m_qualityMode == RDSDisplayQualityMode::Fast)
	{
		// True pre-Open 16bpp legacy-viewer mode (Win7 on Win10/11 host): allow up to 50 Hz (20 ms)
		// for crisp typing/cursor/web scrolling, stepping smoothly to match actual wire drain rate
		// via end-to-end RDP backlog feedback so full-screen video cannot pile stale frames inside
		// rdpsharercom.dll and cause multi-second echo lag or horizontal band tearing.
		profile = {LEGACY_VIEWER_BASE_INTERVAL_MS, 33, 60, 100};
	}
	else if (win8Capture && crisp)
	{
		profile = {WIN8_CAPTURE_INTERVAL_MS, 24, 38, 60};
	}
	const bool fastCapture = crisp && m_modernCapture && !m_legacyViewerMode;
	std::uint64_t moderateThreshold = 110U;
	std::uint64_t heavyThreshold = 240U;
	std::uint64_t severeThreshold = 420U;
	if (m_modernCapture && m_legacyViewerMode)
	{
		if (m_qualityMode == RDSDisplayQualityMode::Fast)
		{
			moderateThreshold = 50U;
			heavyThreshold = 120U;
			severeThreshold = 240U;
		}
		else
		{
			moderateThreshold = 60U;
			heavyThreshold = 150U;
			severeThreshold = 300U;
		}
	}
	else if (fastCapture)
	{
		moderateThreshold = 120U;
		heavyThreshold = 240U;
		severeThreshold = 400U;
	}
	long interval = profile.baseMs;
	if (m_modernCapture && m_legacyViewerMode)
	{
		const bool legacyFast = m_qualityMode == RDSDisplayQualityMode::Fast;
		if (queuedMilliseconds >= 1300U)
			interval = (std::max)(profile.severeMs, legacyFast ? 270L : 210L);
		else if (queuedMilliseconds >= 800U)
			interval = (std::max)(profile.severeMs, legacyFast ? 210L : 145L);
		else if (queuedMilliseconds >= 450U)
			interval = (std::max)(profile.severeMs, legacyFast ? 150L : 110L);
		else if (queuedMilliseconds >= severeThreshold)
			interval = profile.severeMs;
		else if (queuedMilliseconds >= heavyThreshold)
			interval = profile.heavyMs;
		else if (queuedMilliseconds >= moderateThreshold)
			interval = profile.moderateMs;
	}
	else if (queuedMilliseconds >= severeThreshold)
		interval = profile.severeMs;
	else if (queuedMilliseconds >= heavyThreshold)
		interval = profile.heavyMs;
	else if (queuedMilliseconds >= moderateThreshold)
		interval = profile.moderateMs;
	const auto now = std::chrono::steady_clock::now();
	if (interval > m_captureIntervalMs)
	{
		// In Win10/11 Crisp mode, debounce non-severe upward pacing steps by 2 ticks (~50 ms)
		// so a short 200 ms DWM minimize/restore burst is not throttled mid-animation.
		if (fastCapture && queuedMilliseconds < severeThreshold && ++m_capturePressureStreak < 2U)
			return S_FALSE;
		m_lastCapturePressure = now;
	}
	else if (interval == m_captureIntervalMs)
	{
		if (interval > profile.baseMs)
			m_lastCapturePressure = now;
		else
			m_capturePressureStreak = 0;
		return S_FALSE;
	}
	else
	{
		m_capturePressureStreak = 0;
		const auto recoverDelay = fastCapture
			? std::chrono::milliseconds(120)
			: std::chrono::milliseconds(200);
		if (now - m_lastCapturePressure < recoverDelay)
			return S_FALSE;
	}

	return applyCaptureInterval(interval);
}

void RDSSharingProbe::syncHostCursorShape()
{
	if (!m_isOpen || m_displayOptionsAttendee <= CONST_ATTENDEE_ID_HOST || !m_displayOptionsChannel.isOpen())
		return;
	if (m_hostCursorHidden && m_cursorOverlay && m_cursorOverlay->consumePhysicalMouseTouched())
	{
		(void)setHostCursorHidden(false);
		(void)m_displayOptionsChannel.send(
			m_displayOptionsAttendee,
			RDSDisplayOptionOperation::ShowHostCursorDisplayOption);
	}
	CURSORINFO cursor{sizeof(cursor)};
	if (!GetCursorInfo(&cursor))
		return;
	const HCURSOR active = (cursor.flags & CURSOR_SHOWING) ? cursor.hCursor : nullptr;
	const auto now = std::chrono::steady_clock::now();
	// A custom shape needs GDI bitmap inspection. Recheck periodically in case Windows recycles its handle.
	if (m_hasSentHostCursor && active == m_classifiedCursor && now < m_cursorRecheckAt)
		return;
	const auto current = ClassifyHostCursor(active);
	m_classifiedCursor = active;
	m_cursorRecheckAt = now + std::chrono::seconds(1);
	if (m_hasSentHostCursor && current == m_lastSentHostCursor)
		return;
	if (SUCCEEDED(m_displayOptionsChannel.send(m_displayOptionsAttendee, current)))
	{
		m_lastSentHostCursor = current;
		m_hasSentHostCursor = true;
	}
	else
	{
		m_hasSentHostCursor = false;
	}
}

bool RDSSharingProbe::isOpen() const
{
	return m_isOpen;
}
}
