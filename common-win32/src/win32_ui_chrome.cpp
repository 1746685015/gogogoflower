/*
 * File: win32_ui_chrome.cpp
 * Purpose: Native Win32 vertically centered rounded Edit controls and hover-tracked owner-draw buttons (Win7+).
 * SPDX-License-Identifier: MIT
 */

#include "remote/win32_ui_chrome.h"

#include <commctrl.h>

#include <algorithm>
#include <memory>

#include "remote/scoped_display_dpi.h"

namespace
{
constexpr UINT_PTR MODERN_EDIT_SUBCLASS_ID = 0x52445301U;
constexpr UINT_PTR BUTTON_HOVER_SUBCLASS_ID = 0x52445302U;
constexpr wchar_t HOVER_PROP_NAME[] = L"RDSControlHovered";

struct RDSModernEditState
{
	remote::RDSModernEditColors colors;
	bool hovered = false;
	bool focused = false;
	bool trackingClientLeave = false;
	bool trackingNcLeave = false;
};

bool IsHighContrastActive()
{
	HIGHCONTRASTW hc{};
	hc.cbSize = sizeof(hc);
	return SystemParametersInfoW(SPI_GETHIGHCONTRAST, hc.cbSize, &hc, 0) != FALSE
		&& (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

int MeasureEditFontHeight(HWND window)
{
	const HDC dc = GetDC(window);
	if (dc == nullptr)
		return 16;
	const auto font = reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0));
	const HGDIOBJ previous = SelectObject(dc, font != nullptr ? font : GetStockObject(DEFAULT_GUI_FONT));
	TEXTMETRICW metrics{};
	const BOOL ok = GetTextMetricsW(dc, &metrics);
	if (previous != nullptr)
		SelectObject(dc, previous);
	ReleaseDC(window, dc);
	return (ok != FALSE && metrics.tmHeight > 0) ? metrics.tmHeight : 16;
}

void RedrawEditFrame(HWND window)
{
	RedrawWindow(window, nullptr, nullptr, RDW_FRAME | RDW_INVALIDATE | RDW_NOERASE);
}

void PaintModernEditBorder(HWND window, const RDSModernEditState &state)
{
	RECT windowRect{};
	if (!GetWindowRect(window, &windowRect))
		return;
	const int width = windowRect.right - windowRect.left;
	const int height = windowRect.bottom - windowRect.top;
	if (width <= 0 || height <= 0)
		return;

	RECT clientRect{};
	GetClientRect(window, &clientRect);
	POINT clientOrigin{clientRect.left, clientRect.top};
	POINT clientBottomRight{clientRect.right, clientRect.bottom};
	ClientToScreen(window, &clientOrigin);
	ClientToScreen(window, &clientBottomRight);
	RECT innerRect{
		clientOrigin.x - windowRect.left,
		clientOrigin.y - windowRect.top,
		clientBottomRight.x - windowRect.left,
		clientBottomRight.y - windowRect.top
	};

	const HDC dc = GetWindowDC(window);
	if (dc == nullptr)
		return;
	const int saved = SaveDC(dc);
	ExcludeClipRect(dc, innerRect.left, innerRect.top, innerRect.right, innerRect.bottom);

	const int dpi = remote::DisplayDpiForWindow(window);
	const bool highContrast = IsHighContrastActive();
	const bool enabled = IsWindowEnabled(window) != FALSE;

	COLORREF outerBg = state.colors.outerBackground;
	COLORREF fill = state.colors.fill;
	COLORREF border = state.colors.border;
	bool strongFocus = state.focused && !state.colors.readOnlyStyle && enabled;

	if (highContrast)
	{
		outerBg = GetSysColor(COLOR_3DFACE);
		fill = GetSysColor(COLOR_WINDOW);
		border = GetSysColor(state.focused ? COLOR_HIGHLIGHT : COLOR_WINDOWTEXT);
	}
	else
	{
		if (!enabled)
		{
			fill = RGB(241, 245, 249);
			border = RGB(226, 232, 240);
		}
		else if (strongFocus)
		{
			border = state.colors.focusBorder;
		}
		else if (state.focused && state.colors.readOnlyStyle)
		{
			border = RGB(147, 197, 253);
		}
		else if (state.hovered)
		{
			border = state.colors.hoverBorder;
		}
	}

	const RECT fullRect{0, 0, width, height};
	SelectObject(dc, GetStockObject(DC_BRUSH));
	SelectObject(dc, GetStockObject(DC_PEN));

	SetDCBrushColor(dc, outerBg);
	SetDCPenColor(dc, outerBg);
	FillRect(dc, &fullRect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

	const int radius = (std::max)(2, MulDiv(state.colors.cornerRadiusDip, dpi, 96));
	SetDCBrushColor(dc, fill);
	SetDCPenColor(dc, border);
	RoundRect(dc, 0, 0, width, height, radius * 2, radius * 2);

	if (strongFocus && width > 4 && height > 4)
	{
		// Crisp inner second pixel stroke for active blue focus ring without jagged thick GDI pens.
		const HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
		const int innerRadius = (std::max)(1, radius - 1);
		RoundRect(dc, 1, 1, width - 1, height - 1, innerRadius * 2, innerRadius * 2);
		SelectObject(dc, oldBrush);
	}

	if (saved != 0)
		RestoreDC(dc, saved);
	ReleaseDC(window, dc);
}

LRESULT CALLBACK ModernEditSubclassProc(
	HWND window,
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter,
	UINT_PTR subclassId,
	DWORD_PTR referenceData)
{
	auto *state = reinterpret_cast<RDSModernEditState *>(referenceData);
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &ModernEditSubclassProc, subclassId);
		delete state;
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}
	if (state == nullptr)
		return DefSubclassProc(window, message, wordParameter, longParameter);

	switch (message)
	{
	case WM_NCCALCSIZE:
	{
		if (wordParameter == TRUE)
		{
			auto *params = reinterpret_cast<NCCALCSIZE_PARAMS *>(longParameter);
			RECT &rect = params->rgrc[0];
			const int totalWidth = rect.right - rect.left;
			const int totalHeight = rect.bottom - rect.top;
			const int dpi = remote::DisplayDpiForWindow(window);
			const int fontHeight = MeasureEditFontHeight(window);
			const int minBorder = (std::max)(2, MulDiv(2, dpi, 96));
			int padTop = minBorder;
			int padBottom = minBorder;
			if (totalHeight > fontHeight + minBorder * 2)
			{
				padTop = (totalHeight - fontHeight) / 2;
				padBottom = totalHeight - fontHeight - padTop;
			}
			int padX = (std::max)(4, MulDiv(state->colors.horizontalPaddingDip, dpi, 96));
			if (padX * 2 + 8 >= totalWidth)
				padX = (std::max)(2, totalWidth / 6);
			rect.left += padX;
			rect.right -= padX;
			rect.top += padTop;
			rect.bottom -= padBottom;
			return 0;
		}
		return 0;
	}
	case WM_NCPAINT:
		PaintModernEditBorder(window, *state);
		return 0;
	case WM_SETFONT:
	{
		const LRESULT res = DefSubclassProc(window, message, wordParameter, longParameter);
		SetWindowPos(window, nullptr, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
		return res;
	}
	case WM_SIZE:
	{
		const LRESULT res = DefSubclassProc(window, message, wordParameter, longParameter);
		RedrawEditFrame(window);
		return res;
	}
	case WM_SETFOCUS:
	{
		state->focused = true;
		const LRESULT res = DefSubclassProc(window, message, wordParameter, longParameter);
		RedrawEditFrame(window);
		return res;
	}
	case WM_KILLFOCUS:
	{
		state->focused = false;
		const LRESULT res = DefSubclassProc(window, message, wordParameter, longParameter);
		RedrawEditFrame(window);
		return res;
	}
	case WM_ENABLE:
	{
		const LRESULT res = DefSubclassProc(window, message, wordParameter, longParameter);
		RedrawEditFrame(window);
		return res;
	}
	case WM_NCLBUTTONDOWN:
	{
		// Clicking anywhere inside the top/bottom/left/right NC padding focuses the Edit and places
		// the caret under the clicked horizontal position.
		if (GetFocus() != window)
			SetFocus(window);
		POINT pt{static_cast<short>(LOWORD(longParameter)), static_cast<short>(HIWORD(longParameter))};
		ScreenToClient(window, &pt);
		RECT client{};
		GetClientRect(window, &client);
		const int clampedX = (std::clamp)(static_cast<int>(pt.x), 0, (std::max)(0, static_cast<int>(client.right) - 1));
		const int clampedY = (std::max)(0, static_cast<int>(client.bottom) / 2);
		const LRESULT charInfo = SendMessageW(window, EM_CHARFROMPOS, 0, MAKELPARAM(clampedX, clampedY));
		const int charIndex = static_cast<int>(LOWORD(charInfo));
		SendMessageW(window, EM_SETSEL, static_cast<WPARAM>(charIndex), static_cast<LPARAM>(charIndex));
		return 0;
	}
	case WM_NCLBUTTONDBLCLK:
	{
		if (GetFocus() != window)
			SetFocus(window);
		SendMessageW(window, EM_SETSEL, 0, -1);
		return 0;
	}
	case WM_SETCURSOR:
		if (LOWORD(longParameter) == HTBORDER)
		{
			SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
			return TRUE;
		}
		break;
	case WM_MOUSEMOVE:
	{
		if (!state->hovered)
		{
			state->hovered = true;
			RedrawEditFrame(window);
		}
		if (!state->trackingClientLeave)
		{
			TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, window, 0};
			if (TrackMouseEvent(&tme) != FALSE)
				state->trackingClientLeave = true;
		}
		break;
	}
	case WM_NCMOUSEMOVE:
	{
		if (!state->hovered)
		{
			state->hovered = true;
			RedrawEditFrame(window);
		}
		if (!state->trackingNcLeave)
		{
			TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE | TME_NONCLIENT, window, 0};
			if (TrackMouseEvent(&tme) != FALSE)
				state->trackingNcLeave = true;
		}
		break;
	}
	case WM_MOUSELEAVE:
	case WM_NCMOUSELEAVE:
	{
		if (message == WM_MOUSELEAVE)
			state->trackingClientLeave = false;
		else
			state->trackingNcLeave = false;
		POINT cursor{};
		RECT bounds{};
		const bool stillInside = GetCursorPos(&cursor) != FALSE
			&& GetWindowRect(window, &bounds) != FALSE
			&& PtInRect(&bounds, cursor) != FALSE;
		if (!stillInside && state->hovered)
		{
			state->hovered = false;
			RedrawEditFrame(window);
		}
		break;
	}
	default:
		break;
	}
	return DefSubclassProc(window, message, wordParameter, longParameter);
}

LRESULT CALLBACK ButtonHoverSubclassProc(
	HWND window,
	UINT message,
	WPARAM wordParameter,
	LPARAM longParameter,
	UINT_PTR subclassId,
	DWORD_PTR)
{
	if (message == WM_NCDESTROY)
	{
		RemovePropW(window, HOVER_PROP_NAME);
		RemoveWindowSubclass(window, &ButtonHoverSubclassProc, subclassId);
		return DefSubclassProc(window, message, wordParameter, longParameter);
	}
	if (message == WM_MOUSEMOVE)
	{
		if (GetPropW(window, HOVER_PROP_NAME) == nullptr)
		{
			SetPropW(window, HOVER_PROP_NAME, reinterpret_cast<HANDLE>(1));
			TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, window, 0};
			TrackMouseEvent(&tme);
			InvalidateRect(window, nullptr, FALSE);
		}
	}
	else if (message == WM_MOUSELEAVE || message == WM_CAPTURECHANGED)
	{
		if (GetPropW(window, HOVER_PROP_NAME) != nullptr)
		{
			RemovePropW(window, HOVER_PROP_NAME);
			InvalidateRect(window, nullptr, FALSE);
		}
	}
	return DefSubclassProc(window, message, wordParameter, longParameter);
}
}

namespace remote
{
bool InstallModernEditStyle(HWND editControl, const RDSModernEditColors &colors)
{
	if (editControl == nullptr || !IsWindow(editControl))
		return false;
	const LONG_PTR style = GetWindowLongPtrW(editControl, GWL_STYLE);
	const LONG_PTR exStyle = GetWindowLongPtrW(editControl, GWL_EXSTYLE);
	SetWindowLongPtrW(editControl, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_BORDER));
	SetWindowLongPtrW(editControl, GWL_EXSTYLE, exStyle & ~static_cast<LONG_PTR>(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
	auto state = std::make_unique<RDSModernEditState>();
	state->colors = colors;
	state->focused = GetFocus() == editControl;
	if (!SetWindowSubclass(editControl, &ModernEditSubclassProc, MODERN_EDIT_SUBCLASS_ID,
		reinterpret_cast<DWORD_PTR>(state.get())))
	{
		return false;
	}
	state.release();
	// Clear any old internal horizontal margins since WM_NCCALCSIZE now provides symmetric horizontal & vertical padding.
	SendMessageW(editControl, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
	RefreshModernEditMetrics(editControl);
	return true;
}

void RefreshModernEditMetrics(HWND editControl)
{
	if (editControl == nullptr || !IsWindow(editControl))
		return;
	SetWindowPos(editControl, nullptr, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	RedrawEditFrame(editControl);
}

bool InstallButtonHoverTracking(HWND buttonControl)
{
	if (buttonControl == nullptr || !IsWindow(buttonControl))
		return false;
	return SetWindowSubclass(buttonControl, &ButtonHoverSubclassProc, BUTTON_HOVER_SUBCLASS_ID, 0) != FALSE;
}

bool IsControlHovered(HWND control)
{
	return control != nullptr && GetPropW(control, HOVER_PROP_NAME) != nullptr;
}
}
