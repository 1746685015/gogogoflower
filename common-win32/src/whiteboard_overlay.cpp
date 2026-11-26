/*
 * File: whiteboard_overlay.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Render marks and capture the presenter's strokes in the viewer viewport.
 * SPDX-License-Identifier: MIT
 */

#include "remote/whiteboard_overlay.h"

#include <windowsx.h>

#include <algorithm>
#include <utility>

#include "remote/scoped_display_dpi.h"

namespace
{
constexpr wchar_t WINDOW_CLASS[] = L"RDSWhiteboard";
constexpr UINT_PTR SEND_TIMER = 1;
constexpr UINT SEND_INTERVAL_MS = 32;
constexpr COLORREF INK_COLOR = RGB(245, 50, 75);
constexpr COLORREF TRANSPARENT_KEY = RGB(0, 0, 0);
constexpr int MARK_WIDTH = 4;
constexpr int COORDINATE_LIMIT = 65535;
}

namespace remote
{
RDSWhiteboardOverlay::~RDSWhiteboardOverlay()
{
	close();
}

bool RDSWhiteboardOverlay::open(HWND owner, HWND surface, Send send)
{
	if (m_ink != nullptr)
		return true;
	const RDSScopedDisplayDpi displayDpi;
	HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW windowClass{};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.hInstance = instance;
	windowClass.lpszClassName = WINDOW_CLASS;
	windowClass.lpfnWndProc = &windowProcedure;
	windowClass.hCursor = LoadCursorW(nullptr, IDC_CROSS);
	if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		return false;
	constexpr DWORD STYLE = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE;
	m_ink = CreateWindowExW(STYLE | WS_EX_TRANSPARENT, WINDOW_CLASS,
		send ? L"Viewer presentation marks" : L"Shared desktop presentation marks",
		WS_POPUP, 0, 0, 0, 0, owner, nullptr, instance, this);
	if (m_ink == nullptr || !SetLayeredWindowAttributes(m_ink, TRANSPARENT_KEY, 0, LWA_COLORKEY))
	{
		close();
		return false;
	}
	if (send)
	{
		// A separate, nearly transparent input surface keeps hit testing consistent on blank pixels.
		m_input = CreateWindowExW(STYLE, WINDOW_CLASS, L"Whiteboard pen input",
			WS_POPUP, 0, 0, 0, 0, owner, nullptr, instance, this);
		if (m_input == nullptr || !SetLayeredWindowAttributes(m_input, 0, 1, LWA_ALPHA)
			|| SetTimer(m_input, SEND_TIMER, SEND_INTERVAL_MS, nullptr) == 0)
		{
			close();
			return false;
		}
		m_send = std::move(send);
		m_surface = surface;
		followSurface();
	}
	return true;
}

void RDSWhiteboardOverlay::place(const RECT &bounds, bool visible)
{
	const bool resized = m_bounds.right - m_bounds.left != bounds.right - bounds.left
		|| m_bounds.bottom - m_bounds.top != bounds.bottom - bounds.top;
	const bool moved = !EqualRect(&m_bounds, &bounds);
	m_bounds = bounds;
	const bool show = visible && !IsRectEmpty(&bounds);
	if (m_ink == nullptr)
		return;
	if (moved || (IsWindowVisible(m_ink) != FALSE) != show)
	{
		const RDSScopedDisplayDpi displayDpi;
		placeWindow(m_input, show);
		placeWindow(m_ink, show);
	}
	if (resized)
		InvalidateRect(m_ink, nullptr, FALSE);
}

void RDSWhiteboardOverlay::placeWindow(HWND window, bool visible) const
{
	if (window != nullptr)
	{
		SetWindowPos(window, m_input == nullptr ? HWND_TOPMOST : HWND_TOP,
			m_bounds.left, m_bounds.top, m_bounds.right - m_bounds.left, m_bounds.bottom - m_bounds.top,
			SWP_NOACTIVATE | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
	}
}

void RDSWhiteboardOverlay::followSurface()
{
	const RDSScopedDisplayDpi displayDpi;
	RECT bounds{};
	const bool positioned = GetWindowRect(m_surface, &bounds) != FALSE;
	const bool visible = positioned && IsWindowVisible(m_surface) && !IsIconic(GetAncestor(m_surface, GA_ROOT));
	place(bounds, visible);
}

void RDSWhiteboardOverlay::append(const std::vector<RDSWhiteboardSegment> &segments)
{
	if (!isOpen())
		return;
	const auto remaining = MAXIMUM_WHITEBOARD_SEGMENTS - m_visibleSegments.size();
	const auto count = (std::min)(remaining, segments.size());
	RECT dirty{};
	for (std::size_t index = 0; index < count; ++index)
	{
		const RECT extent = segmentBounds(segments[index]);
		UnionRect(&dirty, &dirty, &extent);
		m_visibleSegments.push_back(segments[index]);
	}
	if (!IsRectEmpty(&dirty))
		InvalidateRect(m_ink, &dirty, FALSE);
}

void RDSWhiteboardOverlay::clear()
{
	releaseStroke();
	m_pendingSegments.clear();
	m_visibleSegments.clear();
	if (m_ink != nullptr)
		InvalidateRect(m_ink, nullptr, FALSE);
}

void RDSWhiteboardOverlay::close()
{
	clear();
	m_send = {};
	m_sendFailed = false;
	if (m_input != nullptr)
	{
		DestroyWindow(m_input);
		m_input = nullptr;
	}
	if (m_ink != nullptr)
	{
		DestroyWindow(m_ink);
		m_ink = nullptr;
	}
	m_bounds = {};
	m_surface = nullptr;
}

bool RDSWhiteboardOverlay::isOpen() const
{
	return m_ink != nullptr;
}

bool RDSWhiteboardOverlay::sendFailed() const
{
	return m_sendFailed;
}

LRESULT CALLBACK RDSWhiteboardOverlay::windowProcedure(HWND window, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_NCCREATE)
	{
		const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(parameter);
		SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
	}
	auto *overlay = reinterpret_cast<RDSWhiteboardOverlay *>(GetWindowLongPtrW(window, GWLP_USERDATA));
	return overlay != nullptr ? overlay->handleMessage(window, message, word, parameter)
		: DefWindowProcW(window, message, word, parameter);
}

LRESULT RDSWhiteboardOverlay::handleMessage(HWND window, UINT message, WPARAM word, LPARAM parameter)
{
	switch (message)
	{
	case WM_NCHITTEST:
		return window == m_input ? HTCLIENT : HTTRANSPARENT;
	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;
	case WM_ERASEBKGND:
		return 1;
	case WM_DPICHANGED:
		// The hosted viewport or the shared desktop defines the overlay bounds.
		InvalidateRect(window, nullptr, FALSE);
		return 0;
	case WM_PAINT:
	{
		PAINTSTRUCT painting{};
		const HDC context = BeginPaint(window, &painting);
		if (window == m_ink)
			paint(context, painting.rcPaint);
		else
			FillRect(context, &painting.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		EndPaint(window, &painting);
		return 0;
	}
	case WM_PRINTCLIENT:
	{
		RECT client{};
		GetClientRect(window, &client);
		if (window == m_ink)
			paint(reinterpret_cast<HDC>(word), client);
		return 0;
	}
	case WM_LBUTTONDOWN:
		if (window == m_input)
		{
			SetCapture(window);
			m_drawing = GetCapture() == window;
			if (m_drawing)
				addPoint({GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)}, true);
		}
		return 0;
	case WM_MOUSEMOVE:
	case WM_LBUTTONUP:
		if (window == m_input && m_drawing)
		{
			addPoint({GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)}, false);
			if (message == WM_LBUTTONUP)
			{
				releaseStroke();
				flush();
			}
		}
		return 0;
	case WM_CAPTURECHANGED:
		m_drawing = false;
		return 0;
	case WM_CANCELMODE:
		releaseStroke();
		return 0;
	case WM_TIMER:
		if (window == m_input && word == SEND_TIMER)
		{
			followSurface();
			flush();
		}
		return 0;
	}
	return DefWindowProcW(window, message, word, parameter);
}

void RDSWhiteboardOverlay::paint(HDC context, const RECT &clip) const
{
	FillRect(context, &clip, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
	const HPEN pen = CreatePen(PS_SOLID, MARK_WIDTH, INK_COLOR);
	const HBRUSH brush = CreateSolidBrush(INK_COLOR);
	if (pen == nullptr || brush == nullptr)
	{
		DeleteObject(pen);
		DeleteObject(brush);
		return;
	}
	const auto oldPen = SelectObject(context, pen);
	const auto oldBrush = SelectObject(context, brush);
	for (const auto &segment : m_visibleSegments)
	{
		const RECT extent = segmentBounds(segment);
		RECT intersection{};
		if (!IntersectRect(&intersection, &extent, &clip))
			continue;
		const auto start = toClient(segment.startX, segment.startY);
		const auto end = toClient(segment.endX, segment.endY);
		if (start.x == end.x && start.y == end.y)
			Ellipse(context, start.x - 1, start.y - 1, start.x + 2, start.y + 2);
		else
		{
			MoveToEx(context, start.x, start.y, nullptr);
			LineTo(context, end.x, end.y);
		}
	}
	SelectObject(context, oldPen);
	SelectObject(context, oldBrush);
	DeleteObject(pen);
	DeleteObject(brush);
}

void RDSWhiteboardOverlay::addPoint(POINT clientPoint, bool first)
{
	if (m_visibleSegments.size() == MAXIMUM_WHITEBOARD_SEGMENTS || m_sendFailed)
		return;
	const LONG maxX = m_bounds.right - m_bounds.left - 1;
	const LONG maxY = m_bounds.bottom - m_bounds.top - 1;
	if (maxX <= 0 || maxY <= 0)
		return;
	const POINT current{MulDiv((std::clamp)(clientPoint.x, 0L, maxX), COORDINATE_LIMIT, maxX),
		MulDiv((std::clamp)(clientPoint.y, 0L, maxY), COORDINATE_LIMIT, maxY)};
	if (first)
		m_lastNormalized = current;
	else if (m_lastNormalized.x == current.x && m_lastNormalized.y == current.y)
		return;
	const RDSWhiteboardSegment segment{static_cast<std::uint16_t>(m_lastNormalized.x),
		static_cast<std::uint16_t>(m_lastNormalized.y), static_cast<std::uint16_t>(current.x), static_cast<std::uint16_t>(current.y)};
	m_lastNormalized = current;
	m_visibleSegments.push_back(segment);
	m_pendingSegments.push_back(segment);
	const RECT dirty = segmentBounds(segment);
	InvalidateRect(m_ink, &dirty, FALSE);
	if (m_pendingSegments.size() >= MAXIMUM_WHITEBOARD_PACKET_SEGMENTS)
		flush();
}

void RDSWhiteboardOverlay::flush()
{
	if (m_pendingSegments.empty() || !m_send || m_sendFailed)
		return;
	RDSWhiteboardMessage message{RDSWhiteboardOperation::AppendWhiteboardOperation, {}};
	message.segments.swap(m_pendingSegments);
	m_sendFailed = FAILED(m_send(message));
}

void RDSWhiteboardOverlay::releaseStroke()
{
	m_drawing = false;
	if (m_input != nullptr && GetCapture() == m_input)
		ReleaseCapture();
}

RECT RDSWhiteboardOverlay::segmentBounds(const RDSWhiteboardSegment &segment) const
{
	const auto start = toClient(segment.startX, segment.startY);
	const auto end = toClient(segment.endX, segment.endY);
	return {(std::min)(start.x, end.x) - MARK_WIDTH, (std::min)(start.y, end.y) - MARK_WIDTH,
		(std::max)(start.x, end.x) + MARK_WIDTH + 1, (std::max)(start.y, end.y) + MARK_WIDTH + 1};
}

POINT RDSWhiteboardOverlay::toClient(std::uint16_t x, std::uint16_t y) const
{
	return {MulDiv(x, (std::max)(0L, m_bounds.right - m_bounds.left - 1), COORDINATE_LIMIT),
		MulDiv(y, (std::max)(0L, m_bounds.bottom - m_bounds.top - 1), COORDINATE_LIMIT)};
}
}
