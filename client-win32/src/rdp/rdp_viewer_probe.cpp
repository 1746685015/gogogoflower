/*
 * File: rdp_viewer_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Viewer feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_probe.h"

#include <windows.h>
#include <VersionHelpers.h>
#include <commctrl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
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
	std::atomic<int> mode{static_cast<int>(RDSViewerCursorMode::StandardCursorMode)};
	std::atomic<bool> controlGranted{false};
	std::atomic<HWND> hostWindow{nullptr};
	std::atomic<HCURSOR> dotCursor{nullptr};
	std::atomic<HCURSOR> hiddenCursor{nullptr};
	std::atomic<int> hostCursorKind{static_cast<int>(RDSHostCursorKind::UnknownHostCursorKind)};
	std::atomic<bool> hostCursorHidden{false};
	// Timestamp of the latest false->true control transition so StandardCursorMode can wait briefly
	// (capped at 600 ms) for the host's proactive blank-cursor frame before showing the local arrow,
	// eliminating the one-time double-cursor ghost on initial control grant without ever hiding forever.
	std::atomic<ULONGLONG> controlGrantedTick{0};
	// 0 = unknown, 1 = opaque arrow, 2 = non-arrow (I-beam/hand/resize/etc.), 3 = null/hidden
	std::atomic<int> observedRemoteKind{0};
	std::atomic<ULONGLONG> lastFocusRestoreTick{0};
	std::atomic<HWND> opWindow{nullptr};
	std::atomic<HWND> ihWindow{nullptr};
	std::atomic<std::uint64_t> paintFrames{0};
	std::atomic<bool> coalesceWheel{false};
	std::atomic<UINT> wheelCoalesceMs{45U};
	// Accessed strictly on IHWindowClass's owning thread inside RemoteChildSubclassProc.
	int pendingWheelDelta = 0;
	WORD pendingWheelKeys = 0;
	LPARAM pendingWheelPos = 0;
	bool wheelTimerArmed = false;
	bool wheelFlushing = false;
	ULONGLONG lastWheelSentTick = 0;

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

// Local declaration of mstscax IMsRdpExtendedSettings so Win7+ static builds need zero extra TLB/SDK links.
MIDL_INTERFACE("302D8188-0052-4807-806A-362B628F9AC5")
RDSMsRdpExtendedSettings : public IUnknown
{
public:
	virtual HRESULT STDMETHODCALLTYPE put_Property(BSTR bstrPropertyName, VARIANT *pVariant) = 0;
	virtual HRESULT STDMETHODCALLTYPE get_Property(BSTR bstrPropertyName, VARIANT *pVariant) = 0;
};

constexpr UINT_PTR VIEWER_HOST_SUBCLASS_ID = 1U;
constexpr UINT_PTR VIEWER_CURSOR_SUBCLASS_ID = 2U;
constexpr UINT_PTR VIEWER_WHEEL_COALESCE_TIMER_ID = 0x5244U;
constexpr UINT VIEWER_WHEEL_COALESCE_MS = 45U;
constexpr int VIEWER_WHEEL_MAX_BATCH_DELTA = WHEEL_DELTA * 12;
constexpr UINT VIEWER_RESTORE_FOCUS_MESSAGE = WM_APP + 0x61U;
constexpr ULONG MAXIMUM_VIEWER_ZOOM_PERCENT = 500UL;

RECT ComputeAdaptiveDestRect(const SIZE &vp, const SIZE &base, remote::RDSViewerScaleMode mode)
{
	if (vp.cx <= 0 || vp.cy <= 0)
		return RECT{};
	if (base.cx <= 0 || base.cy <= 0)
		return RECT{0, 0, vp.cx, vp.cy};
	if (mode == remote::RDSViewerScaleMode::StretchFillScaleMode)
		return RECT{0, 0, vp.cx, vp.cy};
	if (mode == remote::RDSViewerScaleMode::SmartFillScaleMode)
	{
		const double vpRatio = static_cast<double>(vp.cx) / static_cast<double>(vp.cy);
		const double deskRatio = static_cast<double>(base.cx) / static_cast<double>(base.cy);
		const double ratioDiff = vpRatio >= deskRatio ? (vpRatio / deskRatio) : (deskRatio / vpRatio);
		if (ratioDiff <= 1.20)
			return RECT{0, 0, vp.cx, vp.cy};
	}
	return remote::FitViewerToViewport(vp, base);
}

HWND FindDescendantWindowByClass(HWND root, const wchar_t *target, bool prefixMatch)
{
	if (root == nullptr || target == nullptr || !IsWindow(root))
		return nullptr;
	struct SearchContext
	{
		const wchar_t *name;
		std::size_t prefixLen;
		bool prefix;
		HWND found;
	} context{target, std::wcslen(target), prefixMatch, nullptr};
	EnumChildWindows(
		root,
		[](HWND child, LPARAM param) -> BOOL
		{
			auto *ctx = reinterpret_cast<SearchContext *>(param);
			wchar_t cls[64] = {};
			if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0)
			{
				const bool matched = ctx->prefix
					? (_wcsnicmp(cls, ctx->name, ctx->prefixLen) == 0)
					: (_wcsicmp(cls, ctx->name) == 0);
				if (matched)
				{
					ctx->found = child;
					return FALSE;
				}
			}
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&context));
	return context.found;
}

SIZE QueryUnscaledContainerSize(HWND hostWindow)
{
	const HWND container = FindDescendantWindowByClass(hostWindow, L"UIContainerClass", false);
	if (container == nullptr)
		return SIZE{};
	RECT rc{};
	if (!GetWindowRect(container, &rc))
		return SIZE{};
	const LONG w = rc.right - rc.left;
	const LONG h = rc.bottom - rc.top;
	return (w > 16 && h > 16) ? SIZE{w, h} : SIZE{};
}

HRESULT PutDispatchIntProperty(IDispatch *dispatch, const wchar_t *propertyName, long propertyValue)
{
	if (dispatch == nullptr || propertyName == nullptr)
		return E_POINTER;
	LPOLESTR name = const_cast<LPOLESTR>(propertyName);
	DISPID dispId = DISPID_UNKNOWN;
	HRESULT hr = dispatch->GetIDsOfNames(IID_NULL, &name, 1U, LOCALE_USER_DEFAULT, &dispId);
	if (FAILED(hr))
		return hr;
	DISPID putId = DISPID_PROPERTYPUT;
	VARIANT arg{};
	VariantInit(&arg);
	arg.vt = VT_I4;
	arg.lVal = propertyValue;
	DISPPARAMS params{};
	params.cArgs = 1U;
	params.rgvarg = &arg;
	params.cNamedArgs = 1U;
	params.rgdispidNamedArgs = &putId;
	return dispatch->Invoke(
		dispId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &params, nullptr, nullptr, nullptr);
}

HRESULT ApplyInnerMstscLegacySettings(HMODULE atlModule, HWND hostWindow)
{
	if (atlModule == nullptr || hostWindow == nullptr)
		return E_POINTER;
	const auto getControl = reinterpret_cast<RDSAtlAxGetControlFunction>(
		GetProcAddress(atlModule, "AtlAxGetControl"));
	if (getControl == nullptr)
		return E_NOTIMPL;
	const HWND innerAx = FindDescendantWindowByClass(hostWindow, L"AtlAxWin", true);
	if (innerAx == nullptr)
		return E_PENDING;
	Microsoft::WRL::ComPtr<IUnknown> innerUnknown;
	HRESULT hr = getControl(innerAx, innerUnknown.GetAddressOf());
	if (FAILED(hr) || !innerUnknown)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	Microsoft::WRL::ComPtr<IDispatch> dispatch;
	hr = innerUnknown.As(&dispatch);
	if (FAILED(hr) || !dispatch)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	// On Win7 (RDP 7.0/7.1 without RDPGFX/AVC), explicitly request 16bpp RGB565 in the initial
	// MCS Connect-Initial handshake and enlarge the 16bpp persistent bitmap cache so even mixed
	// multi-viewer Win10/11 sessions avoid 32bpp bitmap bloat. Never touch PerformanceFlags.
	const HRESULT depthHr = PutDispatchIntProperty(dispatch.Get(), L"ColorDepth", 16L);
	LPOLESTR advName = const_cast<LPOLESTR>(L"AdvancedSettings2");
	DISPID advId = DISPID_UNKNOWN;
	if (SUCCEEDED(dispatch->GetIDsOfNames(IID_NULL, &advName, 1U, LOCALE_USER_DEFAULT, &advId)))
	{
		VARIANT advVar{};
		VariantInit(&advVar);
		DISPPARAMS empty{};
		if (SUCCEEDED(dispatch->Invoke(
			advId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &empty, &advVar, nullptr, nullptr))
			&& advVar.vt == VT_DISPATCH && advVar.pdispVal != nullptr)
		{
			(void)PutDispatchIntProperty(advVar.pdispVal, L"Compress", 1L);
			(void)PutDispatchIntProperty(advVar.pdispVal, L"BitmapPeristence", 1L);
			(void)PutDispatchIntProperty(advVar.pdispVal, L"BitmapVirtualCache16BppSize", 32L);
		}
		VariantClear(&advVar);
	}
	return depthHr;
}

HRESULT ApplyInnerMstscBoolProperty(
	HMODULE atlModule,
	HWND hostWindow,
	const wchar_t *propertyNameText,
	bool enabled)
{
	if (atlModule == nullptr || hostWindow == nullptr || propertyNameText == nullptr)
		return E_POINTER;
	const auto getControl = reinterpret_cast<RDSAtlAxGetControlFunction>(
		GetProcAddress(atlModule, "AtlAxGetControl"));
	if (getControl == nullptr)
		return E_NOTIMPL;
	const HWND innerAx = FindDescendantWindowByClass(hostWindow, L"AtlAxWin", true);
	if (innerAx == nullptr)
		return E_PENDING;
	Microsoft::WRL::ComPtr<IUnknown> innerUnknown;
	HRESULT hr = getControl(innerAx, innerUnknown.GetAddressOf());
	if (FAILED(hr) || !innerUnknown)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	Microsoft::WRL::ComPtr<RDSMsRdpExtendedSettings> extended;
	hr = innerUnknown.As(&extended);
	if (FAILED(hr) || !extended)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	remote::RDSScopedBStr propertyName(propertyNameText);
	if (!propertyName.isValid())
		return E_OUTOFMEMORY;
	VARIANT value{};
	value.vt = VT_BOOL;
	value.boolVal = enabled ? VARIANT_TRUE : VARIANT_FALSE;
	return extended->put_Property(propertyName.value(), &value);
}

HRESULT ApplyInnerMstscZoomLevel(HMODULE atlModule, HWND hostWindow, ULONG zoomPercent)
{
	if (atlModule == nullptr || hostWindow == nullptr)
		return E_POINTER;
	const auto getControl = reinterpret_cast<RDSAtlAxGetControlFunction>(
		GetProcAddress(atlModule, "AtlAxGetControl"));
	if (getControl == nullptr)
		return E_NOTIMPL;
	const HWND innerAx = FindDescendantWindowByClass(hostWindow, L"AtlAxWin", true);
	if (innerAx == nullptr)
		return E_PENDING;
	Microsoft::WRL::ComPtr<IUnknown> innerUnknown;
	HRESULT hr = getControl(innerAx, innerUnknown.GetAddressOf());
	if (FAILED(hr) || !innerUnknown)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	Microsoft::WRL::ComPtr<RDSMsRdpExtendedSettings> extended;
	hr = innerUnknown.As(&extended);
	if (FAILED(hr) || !extended)
		return FAILED(hr) ? hr : E_NOINTERFACE;
	remote::RDSScopedBStr propertyName(L"ZoomLevel");
	if (!propertyName.isValid())
		return E_OUTOFMEMORY;
	VARIANT value{};
	value.vt = VT_UI4;
	value.ulVal = zoomPercent;
	return extended->put_Property(propertyName.value(), &value);
}

ULONG ComputeFitZoomPercent(const SIZE &viewport, const SIZE &base)
{
	if (base.cx <= 0 || base.cy <= 0 || viewport.cx <= base.cx || viewport.cy <= base.cy)
		return 100UL;
	const std::int64_t zx = (static_cast<std::int64_t>(viewport.cx) * 100LL) / base.cx;
	const std::int64_t zy = (static_cast<std::int64_t>(viewport.cy) * 100LL) / base.cy;
	std::int64_t zoom = (std::min)(zx, zy);
	zoom = (std::max<std::int64_t>)(100LL, (std::min<std::int64_t>)(zoom, MAXIMUM_VIEWER_ZOOM_PERCENT));
	while (zoom > 100LL
		&& ((static_cast<std::int64_t>(base.cx) * zoom) / 100LL > viewport.cx
			|| (static_cast<std::int64_t>(base.cy) * zoom) / 100LL > viewport.cy))
	{
		--zoom;
	}
	return static_cast<ULONG>(zoom);
}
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

	// In view-only mode (or while remote input is paused for host local confirmation),
	// keep the host's actual pointer visible in the video stream and show a clean local
	// system arrow so viewing never loses the local cursor or confuses pointer roles.
	const bool controlling = state->controlGranted.load(std::memory_order_acquire);
	if (!controlling)
	{
		if (state->stdArrow != nullptr)
		{
			*letNativeHandle = false;
			return state->stdArrow;
		}
		return nullptr;
	}

	const auto mode = static_cast<remote::RDSViewerCursorMode>(state->mode.load(std::memory_order_acquire));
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

	const bool hostHidden = state->hostCursorHidden.load(std::memory_order_acquire);
	const auto hostKind = static_cast<remote::RDSHostCursorKind>(
		state->hostCursorKind.load(std::memory_order_acquire));

	// Unified Single-Cursor Policy while controlling:
	// - In StandardCursorMode, ALWAYS render the synced 0 ms local native cursor immediately
	//   (Arrow/IBeam/Hand/Resize/Wait/Cross/Dot) while the host hides its captured pointer
	//   ("1H1"). Never fall back to an invisible local cursor during "1H1" transitions,
	//   toolbar button clicks, or while owned side windows (like Connection Details) are open.
	// - Only HiddenLocalCursorMode ("远端原画光标") intentionally hides the local pointer so
	//   strictly the remote video-stream pointer is displayed.
	if (mode == remote::RDSViewerCursorMode::StandardCursorMode)
	{
		if (!hostHidden && hidden != nullptr)
		{
			const ULONGLONG grantedAt = state->controlGrantedTick.load(std::memory_order_acquire);
			if (grantedAt != 0ULL && (GetTickCount64() - grantedAt) < 600ULL)
			{
				*letNativeHandle = false;
				return hidden;
			}
		}
		switch (hostKind)
		{
		case remote::RDSHostCursorKind::UnknownHostCursorKind:
		case remote::RDSHostCursorKind::ArrowHostCursorKind:
			if (state->stdArrow != nullptr)
			{
				*letNativeHandle = false;
				return state->stdArrow;
			}
			return nullptr;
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
			if (hostHidden && dot != nullptr)
			{
				*letNativeHandle = false;
				return dot;
			}
			if (state->stdArrow != nullptr)
			{
				*letNativeHandle = false;
				return state->stdArrow;
			}
			return nullptr;
		}
	}

	// HiddenLocalCursorMode: host cursor is visible inside the RDP stream, so hide the
	// duplicate local mstscax cursor so strictly ONE pointer appears.
	if (hidden != nullptr)
	{
		*letNativeHandle = false;
		return hidden;
	}
	return nullptr;
}

HWND FindViewerInputWindow(HWND hostWindow)
{
	if (hostWindow == nullptr || !IsWindow(hostWindow))
		return nullptr;
	struct SearchState
	{
		HWND inputWindow = nullptr;
		HWND fallbackWindow = nullptr;
	} search{};
	EnumChildWindows(
		hostWindow,
		[](HWND child, LPARAM param) -> BOOL
		{
			auto *result = reinterpret_cast<SearchState *>(param);
			if (child == nullptr || !IsWindowVisible(child))
				return TRUE;
			wchar_t className[64] = {};
			if (GetClassNameW(child, className, static_cast<int>(std::size(className))) > 0)
			{
				if (_wcsicmp(className, L"IHWindowClass") == 0)
				{
					result->inputWindow = child;
					return FALSE;
				}
				if (result->fallbackWindow == nullptr
					&& (_wcsicmp(className, L"OPContainerClass") == 0
						|| _wcsicmp(className, L"OPWindowClass") == 0))
				{
					result->fallbackWindow = child;
				}
			}
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&search));
	if (search.inputWindow != nullptr)
		return search.inputWindow;
	if (search.fallbackWindow != nullptr)
		return search.fallbackWindow;
	return hostWindow;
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
		if (state != nullptr)
		{
			if (state->ihWindow.load(std::memory_order_relaxed) == window)
			{
				if (state->wheelTimerArmed)
				{
					KillTimer(window, VIEWER_WHEEL_COALESCE_TIMER_ID);
					state->wheelTimerArmed = false;
				}
				state->pendingWheelDelta = 0;
				state->ihWindow.store(nullptr, std::memory_order_relaxed);
			}
			if (state->opWindow.load(std::memory_order_relaxed) == window)
				state->opWindow.store(nullptr, std::memory_order_relaxed);
		}
		RemoveWindowSubclass(window, &RemoteChildSubclassProc, subclassId);
		const LRESULT result = DefSubclassProc(window, message, wordParameter, longParameter);
		if (state != nullptr)
			state->release();
		return result;
	}
	if (state == nullptr || !state->alive.load(std::memory_order_acquire))
	{
		if (state != nullptr && message == WM_TIMER
			&& wordParameter == VIEWER_WHEEL_COALESCE_TIMER_ID
			&& state->ihWindow.load(std::memory_order_relaxed) == window)
		{
			KillTimer(window, VIEWER_WHEEL_COALESCE_TIMER_ID);
			state->wheelTimerArmed = false;
			state->pendingWheelDelta = 0;
			return 0;
		}
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}

	if (message == WM_PAINT)
	{
		if (window == state->opWindow.load(std::memory_order_relaxed))
			state->paintFrames.fetch_add(1, std::memory_order_relaxed);
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}

	const auto flushPendingWheel = [&](HWND target)
	{
		if (state->wheelTimerArmed)
		{
			KillTimer(target, VIEWER_WHEEL_COALESCE_TIMER_ID);
			state->wheelTimerArmed = false;
		}
		if (state->pendingWheelDelta == 0)
			return;
		const int clamped = (std::max)(-32000, (std::min)(32000, state->pendingWheelDelta));
		const WORD keys = state->pendingWheelKeys;
		const LPARAM pos = state->pendingWheelPos;
		state->pendingWheelDelta = 0;
		state->lastWheelSentTick = GetTickCount64();
		state->wheelFlushing = true;
		(void)DefSubclassProc(
			target,
			WM_MOUSEWHEEL,
			MAKEWPARAM(keys, static_cast<WORD>(static_cast<short>(clamped))),
			pos);
		state->wheelFlushing = false;
	};
	if (message == WM_TIMER
		&& wordParameter == VIEWER_WHEEL_COALESCE_TIMER_ID
		&& window == state->ihWindow.load(std::memory_order_relaxed))
	{
		flushPendingWheel(window);
		return 0;
	}
	if (message == WM_MOUSEWHEEL
		&& !state->wheelFlushing
		&& window == state->ihWindow.load(std::memory_order_relaxed))
	{
		const bool wantCoalesce = state->controlGranted.load(std::memory_order_acquire)
			&& state->coalesceWheel.load(std::memory_order_acquire);
		const int delta = GET_WHEEL_DELTA_WPARAM(wordParameter);
		const WORD keys = GET_KEYSTATE_WPARAM(wordParameter);
		if (!wantCoalesce || delta == 0 || (keys & (MK_CONTROL | MK_SHIFT)) != 0)
		{
			flushPendingWheel(window);
			state->lastWheelSentTick = GetTickCount64();
		}
		else
		{
			const UINT windowMs = state->wheelCoalesceMs.load(std::memory_order_acquire);
			const ULONGLONG nowTick = GetTickCount64();
			// Send the first notch (or slow single-notch scrolling) at 0 ms latency; only coalesce
			// rapid consecutive notches within windowMs so fast scrolling skips intermediate frames.
			if (state->pendingWheelDelta == 0 && !state->wheelTimerArmed
				&& (state->lastWheelSentTick == 0ULL || (nowTick - state->lastWheelSentTick) >= windowMs))
			{
				state->lastWheelSentTick = nowTick;
				return DefSubclassProc(window, message, wordParameter, longParameter);
			}
			const bool directionFlipped = state->pendingWheelDelta != 0
				&& ((state->pendingWheelDelta > 0) != (delta > 0));
			if (directionFlipped || (state->pendingWheelDelta != 0 && state->pendingWheelKeys != keys))
				flushPendingWheel(window);
			const int next = state->pendingWheelDelta + delta;
			state->pendingWheelDelta = next;
			state->pendingWheelKeys = keys;
			state->pendingWheelPos = longParameter;
			const int absNext = next < 0 ? -next : next;
			if (absNext >= VIEWER_WHEEL_MAX_BATCH_DELTA)
			{
				flushPendingWheel(window);
			}
			else if (!state->wheelTimerArmed)
			{
				if (SetTimer(window, VIEWER_WHEEL_COALESCE_TIMER_ID, windowMs, nullptr) != 0)
					state->wheelTimerArmed = true;
				else
					flushPendingWheel(window);
			}
			return 0;
		}
	}

	if (message == WM_ERASEBKGND)
	{
		wchar_t cls[32] = {};
		if (GetClassNameW(window, cls, static_cast<int>(std::size(cls))) > 0
			&& _wcsicmp(cls, L"UIMainClass") == 0)
		{
			RECT rc{};
			if (GetClientRect(window, &rc))
			{
				FillRect(
					reinterpret_cast<HDC>(wordParameter),
					&rc,
					static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
				return TRUE;
			}
		}
	}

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
		// Automatically return input focus to IHWindowClass when the mouse re-enters from a
		// toolbar button or outer ATL wrapper, so mstscax resumes remote tracking immediately
		// without requiring an extra click on the remote screen.
		const HWND hostWindow = state->hostWindow.load(std::memory_order_acquire);
		if (hostWindow != nullptr)
		{
			const HWND root = GetAncestor(hostWindow, GA_ROOT);
			if (root != nullptr && GetForegroundWindow() == root)
			{
				const HWND threadFocused = GetFocus();
				const bool inputChildFocused = threadFocused != nullptr
					&& (threadFocused == window || IsChild(hostWindow, threadFocused));
				if (!inputChildFocused)
				{
					HWND uiFocused = nullptr;
					const DWORD rootThread = GetWindowThreadProcessId(root, nullptr);
					GUITHREADINFO gui{};
					gui.cbSize = sizeof(gui);
					if (rootThread != 0 && GetGUIThreadInfo(rootThread, &gui))
						uiFocused = gui.hwndFocus;
					bool allowAutoFocus = (uiFocused == nullptr || uiFocused == hostWindow);
					if (!allowAutoFocus)
					{
						wchar_t focusClass[32] = {};
						if (GetClassNameW(uiFocused, focusClass, static_cast<int>(std::size(focusClass))) > 0)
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
						if (now - previous >= 80U
							&& state->lastFocusRestoreTick.compare_exchange_strong(previous, now))
						{
							PostMessageW(hostWindow, VIEWER_RESTORE_FOCUS_MESSAGE, 0, 0);
						}
					}
				}
			}
		}
	}

	// Fast-path high-frequency paint/timer/non-cursor messages straight to mstscax
	// so OPWindowClass bitmap rendering never pays per-message GetCursor/atomic overhead.
	const bool cursorRelevantMessage = (message == WM_MOUSEMOVE)
		|| (message >= WM_USER)
		|| (message == WM_LBUTTONDOWN) || (message == WM_LBUTTONUP)
		|| (message == WM_RBUTTONDOWN) || (message == WM_RBUTTONUP)
		|| (message == WM_MBUTTONDOWN) || (message == WM_MBUTTONUP)
		|| (message == WM_MOUSEWHEEL) || (message == WM_MOUSEHWHEEL)
		|| (message == WM_SETFOCUS) || (message == WM_ACTIVATE)
		|| (message == WM_CAPTURECHANGED);
	if (!cursorRelevantMessage)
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
	const auto recordWindowRole = [](HWND childWindow, remote::RDSViewerCursorSharedState *sharedState)
	{
		wchar_t cls[32] = {};
		if (GetClassNameW(childWindow, cls, static_cast<int>(std::size(cls))) > 0)
		{
			if (_wcsicmp(cls, L"OPWindowClass") == 0)
				sharedState->opWindow.store(childWindow, std::memory_order_relaxed);
			else if (_wcsicmp(cls, L"IHWindowClass") == 0)
				sharedState->ihWindow.store(childWindow, std::memory_order_relaxed);
		}
	};
	DWORD_PTR existingRef = 0;
	if (GetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID, &existingRef))
	{
		if (existingRef == reinterpret_cast<DWORD_PTR>(state))
		{
			recordWindowRole(child, state);
			return true;
		}
		// Replace an older state reference from a prior lifecycle cleanly on the owning thread.
		state->addRef();
		if (SetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID,
			reinterpret_cast<DWORD_PTR>(state)))
		{
			if (existingRef != 0)
				reinterpret_cast<remote::RDSViewerCursorSharedState *>(existingRef)->release();
			recordWindowRole(child, state);
			return true;
		}
		state->release();
		return false;
	}
	state->addRef();
	if (SetWindowSubclass(child, &RemoteChildSubclassProc, VIEWER_CURSOR_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(state)))
	{
		recordWindowRole(child, state);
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
	, m_cursorMode(RDSViewerCursorMode::StandardCursorMode)
	, m_controlGranted(false)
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
	const bool win8OrGreater = IsWindows8OrGreater() != FALSE;
	const bool win8Point1OrGreater = IsWindows8Point1OrGreater() != FALSE;
	const bool win10OrGreater = IsWindows10OrGreater() != FALSE;
	m_colorDepth = win8OrGreater ? 32 : 16;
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
			// Enable bulk compression and scaling optimization on ALL Windows versions (Win7+).
			// Keep EnableNetworkDetection=false (Microsoft's default) to prevent ~2.5 MB dummy
			// bandwidth-probe bursts on every connection.
			setBool(L"ForceScaleOptimization", true);
			setBool(L"EnableNetworkDetection", false);
			setInt(L"MaxCompressionLevel", 3);
			if (win10OrGreater)
			{
				// Prefer GPU hardware AVC/H.264 full-screen decoding on Windows 10 / 11.
				setBool(L"EnableAvcCodecFullScreenMode", true);
				setBool(L"DisableDWMConfiguration", true);
			}
			else if (win8Point1OrGreater)
			{
				// Enable RDP 8.1 AVC420 decoding when supported on Windows 8.1.
				setBool(L"EnableAvcCodecFullScreenMode", true);
			}
		}
	}
	m_innerHardwareModeApplied = false;
	m_innerLegacySettingsApplied = false;
	if (win8OrGreater && m_hostWindow != nullptr)
	{
		// Outer RDPViewer::get_Properties() rejects EnableHardwareMode with E_INVALIDARG (0x80070057).
		// Setting it directly on the embedded mstscax IMsRdpExtendedSettings succeeds pre-connect.
		m_innerHardwareModeApplied = SUCCEEDED(
			ApplyInnerMstscBoolProperty(m_atlModule, m_hostWindow, L"EnableHardwareMode", true));
	}
	else if (!win8OrGreater && m_hostWindow != nullptr)
	{
		m_innerLegacySettingsApplied = SUCCEEDED(
			ApplyInnerMstscLegacySettings(m_atlModule, m_hostWindow));
	}
	resetCursorState();
	m_cursorState = new RDSViewerCursorSharedState();
	m_cursorState->mode.store(static_cast<int>(m_cursorMode), std::memory_order_release);
	m_cursorState->controlGranted.store(m_controlGranted, std::memory_order_release);
	m_cursorState->hostWindow.store(m_hostWindow, std::memory_order_release);
	m_cursorState->hostCursorKind.store(static_cast<int>(m_hostCursorKind), std::memory_order_release);
	m_cursorState->hostCursorHidden.store(m_hostCursorHidden, std::memory_order_release);
	m_cursorState->coalesceWheel.store(m_wheelCoalescingEnabled, std::memory_order_release);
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

	if (!m_innerHardwareModeApplied && m_hostWindow != nullptr && IsWindows8OrGreater() != FALSE)
	{
		m_innerHardwareModeApplied = SUCCEEDED(
			ApplyInnerMstscBoolProperty(m_atlModule, m_hostWindow, L"EnableHardwareMode", true));
	}
	else if (!m_innerLegacySettingsApplied && m_hostWindow != nullptr && IsWindows8OrGreater() == FALSE)
	{
		m_innerLegacySettingsApplied = SUCCEEDED(
			ApplyInnerMstscLegacySettings(m_atlModule, m_hostWindow));
	}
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
	if (!m_innerHardwareModeApplied && m_hostWindow != nullptr && IsWindows8OrGreater() != FALSE)
	{
		m_innerHardwareModeApplied = SUCCEEDED(
			ApplyInnerMstscBoolProperty(m_atlModule, m_hostWindow, L"EnableHardwareMode", true));
	}
	else if (!m_innerLegacySettingsApplied && m_hostWindow != nullptr && IsWindows8OrGreater() == FALSE)
	{
		m_innerLegacySettingsApplied = SUCCEEDED(
			ApplyInnerMstscLegacySettings(m_atlModule, m_hostWindow));
	}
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
	const HWND parent = GetParent(m_hostWindow);
	RECT viewport = {};
	if (parent == nullptr || !GetClientRect(parent, &viewport))
		return;
	const SIZE vp{(std::max)(0L, viewport.right), (std::max)(0L, viewport.bottom)};
	const auto applyHostBounds = [&](const RECT &nextBounds)
	{
		const LONG w = (std::max)(0L, nextBounds.right - nextBounds.left);
		const LONG h = (std::max)(0L, nextBounds.bottom - nextBounds.top);
		const bool changed = nextBounds.left != m_lastHostBounds.left
			|| nextBounds.top != m_lastHostBounds.top
			|| nextBounds.right != m_lastHostBounds.right
			|| nextBounds.bottom != m_lastHostBounds.bottom;
		SetWindowPos(
			m_hostWindow,
			nullptr,
			nextBounds.left,
			nextBounds.top,
			w,
			h,
			SWP_NOACTIVATE | SWP_NOZORDER);
		if (changed)
		{
			m_lastHostBounds = nextBounds;
			InvalidateRect(parent, nullptr, TRUE);
		}
	};
	const auto resetZoomTo100 = [&]()
	{
		if (m_appliedZoomLevel != 100UL)
		{
			if (SUCCEEDED(ApplyInnerMstscZoomLevel(m_atlModule, m_hostWindow, 100UL)))
				m_appliedZoomLevel = 100UL;
		}
	};
	const auto setSmartSizing = [&](bool enabled)
	{
		if (m_viewer && enabled != m_smartSizingEnabled)
		{
			if (SUCCEEDED(m_viewer->put_SmartSizing(enabled ? VARIANT_TRUE : VARIANT_FALSE)))
				m_smartSizingEnabled = enabled;
		}
	};

	const bool authenticated = m_events
		&& m_events->state() == RDSViewerConnectionState::AuthenticatedViewerConnectionState;
	if (!authenticated || vp.cx <= 0 || vp.cy <= 0)
	{
		resetZoomTo100();
		setSmartSizing(true);
		applyHostBounds(RECT{0, 0, vp.cx, vp.cy});
		attachCursorSubclassToChildren();
		return;
	}

	const SIZE reported = m_events->desktopSize();
	if (reported.cx > 0 && reported.cy > 0
		&& (reported.cx != m_lastReportedDesktop.cx || reported.cy != m_lastReportedDesktop.cy))
	{
		m_lastReportedDesktop = reported;
		m_zoomBaseSize = reported;
	}
	if (m_appliedZoomLevel == 100UL)
	{
		// mstscax keeps UIContainerClass at its exact 100% unscaled framebuffer size even
		// when SmartSizing=TRUE; prefer it so ZoomLevel always matches the true baseline.
		const SIZE containerSize = QueryUnscaledContainerSize(m_hostWindow);
		if (containerSize.cx > 16 && containerSize.cy > 16)
			m_zoomBaseSize = containerSize;
	}
	const SIZE base = (m_zoomBaseSize.cx > 0 && m_zoomBaseSize.cy > 0) ? m_zoomBaseSize : reported;

	if (m_scaleMode == RDSViewerScaleMode::NativePixelScaleMode && base.cx > 0 && base.cy > 0)
	{
		// 1:1 native pixel mode: disable SmartSizing and ZoomLevel so mstscax uses direct BitBlt.
		resetZoomTo100();
		setSmartSizing(false);
		const LONG w = (std::min)(vp.cx, base.cx);
		const LONG h = (std::min)(vp.cy, base.cy);
		const LONG left = (vp.cx - w) / 2;
		const LONG top = (vp.cy - h) / 2;
		applyHostBounds(RECT{left, top, left + w, top + h});
		attachCursorSubclassToChildren();
		return;
	}

	// mstscax SmartSizing=TRUE only downscales (<=100%) and never upscales (>100%): use native
	// IMsRdpExtendedSettings::ZoomLevel (1% steps up to 500%) so input stays 100% native.
	if (base.cx > 0 && base.cy > 0 && vp.cx > base.cx && vp.cy > base.cy)
	{
		ULONG targetZoom = m_zoomLevelUnsupported ? 100UL : ComputeFitZoomPercent(vp, base);
		if (m_avoidSmallUpscale && targetZoom > 100UL && targetZoom <= 115UL)
			targetZoom = 100UL;
		if (targetZoom > 100UL)
		{
			const LONG zw = (std::max)(1L, static_cast<LONG>((static_cast<std::int64_t>(base.cx) * targetZoom) / 100LL));
			const LONG zh = (std::max)(1L, static_cast<LONG>((static_cast<std::int64_t>(base.cy) * targetZoom) / 100LL));
			const LONG left = (vp.cx - zw) / 2;
			const LONG top = (vp.cy - zh) / 2;
			const RECT zoomedBounds{left, top, left + zw, top + zh};

			bool zoomOk = (m_appliedZoomLevel == targetZoom && !m_smartSizingEnabled);
			if (!zoomOk)
			{
				if (targetZoom >= m_appliedZoomLevel)
					applyHostBounds(zoomedBounds);
				setSmartSizing(false);
				const HRESULT zhr = ApplyInnerMstscZoomLevel(m_atlModule, m_hostWindow, targetZoom);
				if (SUCCEEDED(zhr))
				{
					m_appliedZoomLevel = targetZoom;
					zoomOk = true;
				}
				else if (zhr != E_PENDING)
				{
					m_zoomLevelUnsupported = true;
				}
			}
			if (zoomOk)
			{
				applyHostBounds(zoomedBounds);
				attachCursorSubclassToChildren();
				return;
			}
		}
		resetZoomTo100();
		setSmartSizing(false);
		const LONG left = (vp.cx - base.cx) / 2;
		const LONG top = (vp.cy - base.cy) / 2;
		applyHostBounds(RECT{left, top, left + base.cx, top + base.cy});
		attachCursorSubclassToChildren();
		return;
	}

	// 1:1 or downscaling (<=100%): reset ZoomLevel back to 100 before re-enabling SmartSizing.
	resetZoomTo100();
	const bool canStretchBothAxes = base.cx > 0 && base.cy > 0 && vp.cx <= base.cx && vp.cy <= base.cy;
	RECT bounds = (base.cx <= 0 || base.cy <= 0)
		? RECT{0, 0, vp.cx, vp.cy}
		: (canStretchBothAxes ? ComputeAdaptiveDestRect(vp, base, m_scaleMode) : FitViewerToViewport(vp, base));
	const LONG width = bounds.right - bounds.left;
	const LONG height = bounds.bottom - bounds.top;
	const bool needsScaling = base.cx <= 0 || base.cy <= 0 || width < base.cx || height < base.cy;
	setSmartSizing(needsScaling);
	applyHostBounds(bounds);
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
		m_cursorState->controlGranted.store(m_controlGranted, std::memory_order_release);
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
		m_cursorState->controlGranted.store(false, std::memory_order_release);
		m_cursorState->hostWindow.store(nullptr, std::memory_order_release);
		m_cursorState->dotCursor.store(nullptr, std::memory_order_release);
		m_cursorState->hiddenCursor.store(nullptr, std::memory_order_release);
		m_cursorState->hostCursorKind.store(
			static_cast<int>(RDSHostCursorKind::UnknownHostCursorKind), std::memory_order_release);
		m_cursorState->hostCursorHidden.store(false, std::memory_order_release);
		m_cursorState->observedRemoteKind.store(OBSERVED_CURSOR_UNKNOWN, std::memory_order_release);
		m_cursorState->coalesceWheel.store(false, std::memory_order_release);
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
			viewer->focusViewer();
		return 0;
	}
	if (message == WM_SETCURSOR && LOWORD(longParameter) == HTCLIENT && viewer != nullptr)
	{
		viewer->attachCursorSubclassToChildren();
		bool letNativeHandle = true;
		const HCURSOR desired = ResolveDesiredCursor(viewer->m_cursorState, &letNativeHandle);
		if (!letNativeHandle && desired != nullptr)
		{
			SetCursor(desired);
			return TRUE;
		}
	}
	if (message == WM_ERASEBKGND && viewer != nullptr && viewer->m_isConnected)
	{
		RECT rc{};
		if (GetClientRect(window, &rc))
		{
			FillRect(
				reinterpret_cast<HDC>(wordParameter),
				&rc,
				static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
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
	m_audioChannel.close();
	resetCursorState();
	const bool wasConnected = m_isConnected;
	m_isConnected = false;
	m_smartSizingEnabled = true;
	m_innerHardwareModeApplied = false;
	m_innerLegacySettingsApplied = false;
	m_wheelCoalescingEnabled = false;
	m_wheelCoalesceMs = VIEWER_WHEEL_COALESCE_MS;
	m_avoidSmallUpscale = false;
	m_appliedZoomLevel = 100UL;
	m_zoomLevelUnsupported = false;
	m_zoomBaseSize = {};
	m_lastReportedDesktop = {};
	m_lastHostBounds = {};
	m_colorDepth = 32;
	m_cursorMode = RDSViewerCursorMode::StandardCursorMode;
	m_controlGranted = false;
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
	RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch,
	RDSRdpDisplayOptionsChannel::ReceiveTelemetry receiveTelemetry)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_viewer->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_displayOptionsChannel.open(m_viewer.Get(), manager.Get(),
			std::move(receive), std::move(receiveBatch), std::move(receiveTelemetry))
		: result;
}

HRESULT RDSViewerProbe::sendDisplayOption(RDSDisplayOptionOperation operation)
{
	return m_displayOptionsChannel.send(CONST_ATTENDEE_ID_HOST, operation);
}

HRESULT RDSViewerProbe::sendDisplayTelemetry(const RDSDisplayTelemetryMessage &message)
{
	return m_displayOptionsChannel.sendTelemetry(CONST_ATTENDEE_ID_HOST, message);
}

HRESULT RDSViewerProbe::sendBatch(const RDSRdpBatchMessage &message)
{
	return m_displayOptionsChannel.sendBatch(CONST_ATTENDEE_ID_HOST, message);
}

HRESULT RDSViewerProbe::enableAudio(RDSRdpAudioChannel::Receive receive)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_viewer->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_audioChannel.open(m_viewer.Get(), manager.Get(), std::move(receive))
		: result;
}

HRESULT RDSViewerProbe::sendAudioControl(RDSAudioChannelMessageKind kind)
{
	return m_audioChannel.sendControl(CONST_ATTENDEE_ID_HOST, kind);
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
	attachCursorSubclassToChildren();
	notifyChildCursorRefresh();
}

RDSViewerCursorMode RDSViewerProbe::cursorMode() const
{
	return m_cursorMode;
}

void RDSViewerProbe::setControlGranted(bool granted)
{
	if (m_controlGranted == granted)
		return;
	m_controlGranted = granted;
	if (m_cursorState != nullptr)
	{
		m_cursorState->controlGrantedTick.store(
			(granted && !m_hostCursorHidden) ? GetTickCount64() : 0ULL,
			std::memory_order_release);
		m_cursorState->controlGranted.store(granted, std::memory_order_release);
	}
	attachCursorSubclassToChildren();
	notifyChildCursorRefresh();
}

bool RDSViewerProbe::isControlGranted() const
{
	return m_controlGranted;
}

void RDSViewerProbe::setHostCursorKind(RDSHostCursorKind kind)
{
	if (m_hostCursorKind == kind)
		return;
	m_hostCursorKind = kind;
	if (m_cursorState != nullptr)
		m_cursorState->hostCursorKind.store(static_cast<int>(kind), std::memory_order_release);
	if (m_hostCursorHidden || m_cursorMode == RDSViewerCursorMode::StandardCursorMode)
		notifyChildCursorRefresh();
}

RDSHostCursorKind RDSViewerProbe::hostCursorKind() const
{
	return m_hostCursorKind;
}

void RDSViewerProbe::setHostCursorHidden(bool hidden)
{
	if (m_cursorState != nullptr && (hidden || m_controlGranted))
		m_cursorState->controlGrantedTick.store(0ULL, std::memory_order_release);
	if (m_hostCursorHidden == hidden)
	{
		if (m_controlGranted)
			notifyChildCursorRefresh();
		return;
	}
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
	if (m_hostWindow == nullptr || !IsWindowVisible(m_hostWindow))
		return;
	attachCursorSubclassToChildren();
	const HWND target = FindViewerInputWindow(m_hostWindow);
	const HWND focusTarget = (target != nullptr && IsWindowVisible(target)) ? target : m_hostWindow;
	const DWORD currentThread = GetCurrentThreadId();
	const DWORD targetThread = GetWindowThreadProcessId(focusTarget, nullptr);
	if (targetThread != 0 && targetThread != currentThread)
	{
		const BOOL attached = AttachThreadInput(currentThread, targetThread, TRUE);
		const HWND previous = SetFocus(focusTarget);
		if (attached != FALSE)
			AttachThreadInput(currentThread, targetThread, FALSE);
		if (previous == nullptr && focusTarget != m_hostWindow)
			SetFocus(m_hostWindow);
	}
	else
	{
		SetFocus(focusTarget);
	}
	notifyChildCursorRefresh();
}

void RDSViewerProbe::setDotCursorEnabled(bool enabled)
{
	setCursorMode(enabled ? RDSViewerCursorMode::DotCursorMode : RDSViewerCursorMode::StandardCursorMode);
}

bool RDSViewerProbe::isDotCursorEnabled() const
{
	return m_cursorMode != RDSViewerCursorMode::StandardCursorMode;
}

void RDSViewerProbe::setScaleMode(RDSViewerScaleMode mode)
{
	if (m_scaleMode == mode)
		return;
	m_scaleMode = mode;
	layoutViewer();
}

RDSViewerScaleMode RDSViewerProbe::scaleMode() const
{
	return m_scaleMode;
}

void RDSViewerProbe::setAvoidSmallUpscale(bool avoid)
{
	if (m_avoidSmallUpscale == avoid)
		return;
	m_avoidSmallUpscale = avoid;
	layoutViewer();
}

void RDSViewerProbe::setWheelCoalescing(bool enabled, UINT windowMs)
{
	const UINT clampedMs = (std::max)(15U, (std::min)(windowMs, 250U));
	if (m_wheelCoalescingEnabled == enabled && m_wheelCoalesceMs == clampedMs)
		return;
	m_wheelCoalescingEnabled = enabled;
	m_wheelCoalesceMs = clampedMs;
	if (m_cursorState != nullptr)
	{
		m_cursorState->wheelCoalesceMs.store(clampedMs, std::memory_order_release);
		m_cursorState->coalesceWheel.store(enabled, std::memory_order_release);
	}
}

std::uint64_t RDSViewerProbe::paintFrameCount() const
{
	return m_cursorState != nullptr
		? m_cursorState->paintFrames.load(std::memory_order_relaxed)
		: 0ULL;
}

bool RDSViewerProbe::hasPaintCounter() const
{
	if (m_cursorState == nullptr)
		return false;
	const HWND op = m_cursorState->opWindow.load(std::memory_order_relaxed);
	return op != nullptr && IsWindow(op) != FALSE;
}

bool RDSViewerProbe::isHardwareModeEnabled() const
{
	return m_innerHardwareModeApplied;
}

bool RDSViewerProbe::supportsGfxDecoding() const
{
	return IsWindows8OrGreater() != FALSE;
}

bool RDSViewerProbe::supportsAvcDecoding() const
{
	return IsWindows10OrGreater() != FALSE;
}

bool RDSViewerProbe::isSmartSizingActive() const
{
	return m_smartSizingEnabled;
}

ULONG RDSViewerProbe::appliedZoomLevel() const
{
	return m_appliedZoomLevel;
}

bool RDSViewerProbe::isViewportSmallerThanDesktop() const
{
	if (m_hostWindow == nullptr)
		return false;
	const HWND parent = GetParent(m_hostWindow);
	RECT viewport{};
	if (parent == nullptr || !GetClientRect(parent, &viewport))
		return false;
	const SIZE reported = m_events ? m_events->desktopSize() : SIZE{};
	const SIZE base = (m_zoomBaseSize.cx > 0 && m_zoomBaseSize.cy > 0) ? m_zoomBaseSize : reported;
	return base.cx > 0 && base.cy > 0 && (viewport.right < base.cx || viewport.bottom < base.cy);
}

bool RDSViewerProbe::queryWhiteboardGeometry(RECT *clipBounds, RECT *desktopBounds) const
{
	if (clipBounds == nullptr || desktopBounds == nullptr
		|| m_hostWindow == nullptr || !IsWindow(m_hostWindow))
	{
		return false;
	}
	RECT hostRect{};
	if (!GetWindowRect(m_hostWindow, &hostRect) || IsRectEmpty(&hostRect))
		return false;

	RECT clip = hostRect;
	const HWND uiMain = FindDescendantWindowByClass(m_hostWindow, L"UIMainClass", false);
	bool hasScrollbars = false;
	if (uiMain != nullptr && IsWindow(uiMain))
	{
		RECT uiClient{};
		if (GetClientRect(uiMain, &uiClient) && uiClient.right > 0 && uiClient.bottom > 0)
		{
			POINT pts[2] = {{uiClient.left, uiClient.top}, {uiClient.right, uiClient.bottom}};
			MapWindowPoints(uiMain, nullptr, pts, 2);
			RECT uiScreen{pts[0].x, pts[0].y, pts[1].x, pts[1].y};
			RECT intersected{};
			if (IntersectRect(&intersected, &hostRect, &uiScreen) && !IsRectEmpty(&intersected))
				clip = intersected;
		}
		const LONG_PTR style = GetWindowLongPtrW(uiMain, GWL_STYLE);
		hasScrollbars = (style & (WS_HSCROLL | WS_VSCROLL)) != 0;
	}

	RECT desktop = clip;
	// In 1:1 unscaled mode (or any scrolled non-SmartSizing viewport), UIContainerClass holds
	// the exact full remote desktop rectangle in screen coordinates including scroll offset.
	// Using it keeps whiteboard strokes pixel-locked to the remote desktop instead of stretching
	// normalized coordinates across the clipped window height.
	if (!m_smartSizingEnabled && (m_appliedZoomLevel == 100UL || hasScrollbars))
	{
		const HWND container = FindDescendantWindowByClass(m_hostWindow, L"UIContainerClass", false);
		RECT containerRect{};
		if (container != nullptr && IsWindow(container)
			&& GetWindowRect(container, &containerRect)
			&& (containerRect.right - containerRect.left) > 16
			&& (containerRect.bottom - containerRect.top) > 16)
		{
			desktop = containerRect;
		}
	}

	*clipBounds = clip;
	*desktopBounds = desktop;
	return true;
}

void RDSViewerProbe::refreshCursorHooks()
{
	attachCursorSubclassToChildren();
	if (m_cursorState != nullptr)
	{
		const ULONGLONG grantedAt = m_cursorState->controlGrantedTick.load(std::memory_order_acquire);
		if (grantedAt != 0ULL && (GetTickCount64() - grantedAt) >= 600ULL)
		{
			m_cursorState->controlGrantedTick.store(0ULL, std::memory_order_release);
			notifyChildCursorRefresh();
		}
	}
	if (m_hostWindow != nullptr && m_events
		&& m_events->state() == RDSViewerConnectionState::AuthenticatedViewerConnectionState
		&& m_appliedZoomLevel == 100UL && !m_zoomLevelUnsupported)
	{
		const HWND parent = GetParent(m_hostWindow);
		RECT viewport{};
		const SIZE container = QueryUnscaledContainerSize(m_hostWindow);
		if (parent != nullptr && GetClientRect(parent, &viewport)
			&& container.cx > 16 && container.cy > 16)
		{
			const bool baseChanged = container.cx != m_zoomBaseSize.cx || container.cy != m_zoomBaseSize.cy;
			const ULONG fitZoom = ComputeFitZoomPercent(SIZE{viewport.right, viewport.bottom}, container);
			const bool allowZoom = fitZoom > 100UL && (!m_avoidSmallUpscale || fitZoom > 115UL);
			const bool canUpscaleNow = m_scaleMode != RDSViewerScaleMode::NativePixelScaleMode
				&& viewport.right > container.cx && viewport.bottom > container.cy
				&& allowZoom;
			if (baseChanged || canUpscaleNow)
				layoutViewer();
		}
	}
}

HRESULT RDSViewerProbe::lastConnectionError() const
{
	return m_events ? m_events->lastError() : S_OK;
}
}
