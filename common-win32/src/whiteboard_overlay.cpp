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
#include <cstdlib>
#include <utility>

#include "remote/scoped_display_dpi.h"

namespace
{
constexpr wchar_t WINDOW_CLASS[] = L"RDSWhiteboard";
constexpr UINT_PTR SEND_TIMER = 1;
constexpr UINT SEND_INTERVAL_MS = 20;
constexpr COLORREF INK_COLOR = RGB(245, 50, 75);
constexpr COLORREF TRANSPARENT_KEY = RGB(0, 0, 0);
constexpr int MARK_WIDTH = 4;
constexpr int COORDINATE_LIMIT = 65535;
constexpr LONG MIN_CLIENT_STEP_PIXELS = 2;
constexpr std::size_t MAXIMUM_BATCHES_PER_FLUSH = 4;
constexpr std::size_t TRIM_CHUNK_SEGMENTS = 2048;
constexpr unsigned int MAXIMUM_CONSECUTIVE_SEND_FAILURES = 20;

HPEN CreateSmoothInkPen()
{
	LOGBRUSH brush{};
	brush.lbStyle = BS_SOLID;
	brush.lbColor = INK_COLOR;
	HPEN pen = ExtCreatePen(
		PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND,
		static_cast<DWORD>(MARK_WIDTH),
		&brush,
		0,
		nullptr);
	return pen != nullptr ? pen : CreatePen(PS_SOLID, MARK_WIDTH, INK_COLOR);
}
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
	m_inkPen = CreateSmoothInkPen();
	m_inkBrush = CreateSolidBrush(INK_COLOR);
	m_consecutiveSendFailures = 0;
	m_sendFailed = false;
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

void RDSWhiteboardOverlay::setSurfaceGeometryQuery(SurfaceGeometryQuery query)
{
	m_geometryQuery = std::move(query);
	syncToSurface();
}

void RDSWhiteboardOverlay::place(const RECT &bounds, bool visible)
{
	placeWithDesktop(bounds, bounds, visible);
}

void RDSWhiteboardOverlay::placeWithDesktop(const RECT &clipBounds, const RECT &desktopBounds, bool visible)
{
	const bool resized = m_bounds.right - m_bounds.left != clipBounds.right - clipBounds.left
		|| m_bounds.bottom - m_bounds.top != clipBounds.bottom - clipBounds.top;
	const bool moved = !EqualRect(&m_bounds, &clipBounds);
	const bool desktopChanged = !EqualRect(&m_desktopBounds, &desktopBounds);
	m_bounds = clipBounds;
	m_desktopBounds = IsRectEmpty(&desktopBounds) ? clipBounds : desktopBounds;
	const bool show = visible && !IsRectEmpty(&clipBounds);
	if (m_ink == nullptr)
		return;
	if (moved || (IsWindowVisible(m_ink) != FALSE) != show)
	{
		const RDSScopedDisplayDpi displayDpi;
		placeWindow(m_ink, show);
		placeWindow(m_input, show);
	}
	else if (show && m_input != nullptr)
	{
		// If the user opens Connection Details while whiteboard is already active,
		// ensure the overlay stays tucked beneath that owned tool window.
		const HWND owner = GetWindow(m_ink, GW_OWNER);
		if (owner != nullptr)
		{
			bool siblingBehindInk = false;
			for (HWND cursor = GetWindow(m_ink, GW_HWNDNEXT); cursor != nullptr; cursor = GetWindow(cursor, GW_HWNDNEXT))
			{
				if (cursor == owner)
					break;
				if (cursor != m_input && IsWindowVisible(cursor) && GetWindow(cursor, GW_OWNER) == owner)
				{
					siblingBehindInk = true;
					break;
				}
			}
			if (siblingBehindInk)
			{
				const RDSScopedDisplayDpi displayDpi;
				placeWindow(m_ink, true);
				placeWindow(m_input, true);
			}
		}
	}
	if (resized || (desktopChanged && !m_visibleSegments.empty()))
		InvalidateRect(m_ink, nullptr, FALSE);
}

void RDSWhiteboardOverlay::syncToSurface()
{
	if (m_input != nullptr && m_surface != nullptr && IsWindow(m_surface))
		followSurface();
}

void RDSWhiteboardOverlay::setPreviewHoldMilliseconds(UINT holdMs)
{
	m_previewHoldMs = holdMs == 0U ? 0U : (std::max)(220U, (std::min)(holdMs, 5000U));
}

void RDSWhiteboardOverlay::placeWindow(HWND window, bool visible) const
{
	if (window == nullptr)
		return;
	HWND insertAfter = HWND_TOP;
	if (m_input == nullptr)
	{
		insertAfter = HWND_TOPMOST;
	}
	else
	{
		// Keep viewer whiteboard layers BELOW any visible owned tool/metrics popup
		// (e.g. Connection Details or in-session Files window) so ink never paints over local dialogs.
		const HWND owner = GetWindow(window, GW_OWNER);
		if (owner != nullptr)
		{
			HWND lowestSibling = nullptr;
			for (HWND cursor = GetTopWindow(nullptr); cursor != nullptr; cursor = GetWindow(cursor, GW_HWNDNEXT))
			{
				if (cursor == owner)
					break;
				if (cursor == m_input || cursor == m_ink || !IsWindowVisible(cursor))
					continue;
				if (GetWindow(cursor, GW_OWNER) == owner)
					lowestSibling = cursor;
			}
			if (lowestSibling != nullptr)
				insertAfter = lowestSibling;
		}
		if (window == m_input && m_ink != nullptr && IsWindowVisible(m_ink) && insertAfter == HWND_TOP)
			insertAfter = m_ink;
	}
	const bool wasVisible = IsWindowVisible(window) != FALSE;
	SetWindowPos(window, insertAfter,
		m_bounds.left, m_bounds.top, m_bounds.right - m_bounds.left, m_bounds.bottom - m_bounds.top,
		SWP_NOACTIVATE | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
	if (visible && !wasVisible && window == m_ink)
		UpdateWindow(window);
}

void RDSWhiteboardOverlay::followSurface()
{
	if (m_surface == nullptr || !IsWindow(m_surface))
	{
		placeWithDesktop(RECT{}, RECT{}, false);
		return;
	}
	const RDSScopedDisplayDpi displayDpi;
	RECT clipBounds{};
	RECT desktopBounds{};
	bool positioned = false;
	if (m_geometryQuery)
	{
		positioned = m_geometryQuery(&clipBounds, &desktopBounds)
			&& !IsRectEmpty(&clipBounds) && !IsRectEmpty(&desktopBounds);
	}
	if (!positioned)
	{
		positioned = GetWindowRect(m_surface, &clipBounds) != FALSE;
		desktopBounds = clipBounds;
	}
	const HWND root = GetAncestor(m_surface, GA_ROOT);
	const bool visible = positioned && IsWindowVisible(m_surface) && (root == nullptr || !IsIconic(root));
	placeWithDesktop(clipBounds, desktopBounds, visible);
}

void RDSWhiteboardOverlay::trimVisibleIfNeeded()
{
	if (m_visibleSegments.size() < MAXIMUM_WHITEBOARD_SEGMENTS)
		return;
	const std::size_t drop = (std::min)(TRIM_CHUNK_SEGMENTS, m_visibleSegments.size());
	m_visibleSegments.erase(m_visibleSegments.begin(), m_visibleSegments.begin() + static_cast<std::ptrdiff_t>(drop));
	if (m_ink != nullptr)
		InvalidateRect(m_ink, nullptr, FALSE);
}

void RDSWhiteboardOverlay::append(const std::vector<RDSWhiteboardSegment> &segments)
{
	if (!isOpen() || segments.empty())
		return;
	if (m_visibleSegments.size() + segments.size() > MAXIMUM_WHITEBOARD_SEGMENTS)
	{
		const std::size_t overflow = (m_visibleSegments.size() + segments.size()) - MAXIMUM_WHITEBOARD_SEGMENTS;
		const std::size_t drop = (std::min)(m_visibleSegments.size(), (std::max)(overflow, TRIM_CHUNK_SEGMENTS));
		m_visibleSegments.erase(m_visibleSegments.begin(), m_visibleSegments.begin() + static_cast<std::ptrdiff_t>(drop));
		for (const auto &seg : segments)
		{
			if (m_visibleSegments.size() < MAXIMUM_WHITEBOARD_SEGMENTS)
				m_visibleSegments.push_back({seg, 0ULL});
		}
		InvalidateRect(m_ink, nullptr, FALSE);
		return;
	}
	RECT dirty{};
	for (const auto &seg : segments)
	{
		const RECT extent = segmentBounds(seg);
		UnionRect(&dirty, &dirty, &extent);
		m_visibleSegments.push_back({seg, 0ULL});
	}
	if (!IsRectEmpty(&dirty))
		InvalidateRect(m_ink, &dirty, FALSE);
}

void RDSWhiteboardOverlay::clear()
{
	releaseStroke();
	m_pendingSegments.clear();
	m_consecutiveSendFailures = 0;
	const bool hadInk = !m_visibleSegments.empty();
	if (m_ink == nullptr)
	{
		m_visibleSegments.clear();
		return;
	}
	if (!hadInk)
	{
		InvalidateRect(m_ink, nullptr, FALSE);
		return;
	}
	if (m_input != nullptr)
	{
		// Client local overlay is pure local memory; clear the whole canvas immediately.
		m_visibleSegments.clear();
		InvalidateRect(m_ink, nullptr, FALSE);
		UpdateWindow(m_ink);
		return;
	}
	// On the shared host desktop, only invalidate the 64x64 RDP tiles that actually contained
	// red ink so legacy Win7 RDP 7.0 does not re-encode untouched gradient wallpaper blocks.
	const LONG width = m_bounds.right - m_bounds.left;
	const LONG height = m_bounds.bottom - m_bounds.top;
	constexpr LONG TILE = 64;
	constexpr LONG STEP = 32;
	constexpr LONG PAD = MARK_WIDTH + 3;
	const LONG cols = width > 0 ? ((width + TILE - 1) / TILE) : 0;
	const LONG rows = height > 0 ? ((height + TILE - 1) / TILE) : 0;
	const std::size_t totalTiles = (cols > 0 && rows > 0)
		? static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows) : 0U;
	if (totalTiles == 0U || totalTiles > 16384U)
	{
		m_visibleSegments.clear();
		InvalidateRect(m_ink, nullptr, FALSE);
		UpdateWindow(m_ink);
		return;
	}
	std::vector<std::uint8_t> dirtyTiles(totalTiles, 0U);
	for (const auto &entry : m_visibleSegments)
	{
		const POINT s = toClient(entry.segment.startX, entry.segment.startY);
		const POINT e = toClient(entry.segment.endX, entry.segment.endY);
		const LONG dx = e.x - s.x;
		const LONG dy = e.y - s.y;
		const LONG span = (std::max)(std::abs(dx), std::abs(dy));
		const LONG steps = (std::max)(1L, (span + STEP - 1) / STEP);
		for (LONG i = 0; i <= steps; ++i)
		{
			const LONG px = s.x + static_cast<LONG>((static_cast<std::int64_t>(dx) * i) / steps);
			const LONG py = s.y + static_cast<LONG>((static_cast<std::int64_t>(dy) * i) / steps);
			const LONG c0 = (std::clamp)((px - PAD) / TILE, 0L, cols - 1);
			const LONG c1 = (std::clamp)((px + PAD) / TILE, 0L, cols - 1);
			const LONG r0 = (std::clamp)((py - PAD) / TILE, 0L, rows - 1);
			const LONG r1 = (std::clamp)((py + PAD) / TILE, 0L, rows - 1);
			for (LONG r = r0; r <= r1; ++r)
			{
				for (LONG c = c0; c <= c1; ++c)
					dirtyTiles[static_cast<std::size_t>(r) * static_cast<std::size_t>(cols) + static_cast<std::size_t>(c)] = 1U;
			}
		}
	}
	m_visibleSegments.clear();
	for (LONG r = 0; r < rows; ++r)
	{
		const std::size_t rowOff = static_cast<std::size_t>(r) * static_cast<std::size_t>(cols);
		LONG c = 0;
		while (c < cols)
		{
			if (dirtyTiles[rowOff + static_cast<std::size_t>(c)] == 0U)
			{
				++c;
				continue;
			}
			const LONG runStart = c;
			while (c < cols && dirtyTiles[rowOff + static_cast<std::size_t>(c)] != 0U)
				++c;
			const RECT runRect{
				runStart * TILE,
				r * TILE,
				(std::min)(width, c * TILE),
				(std::min)(height, (r + 1) * TILE)};
			InvalidateRect(m_ink, &runRect, FALSE);
		}
	}
	UpdateWindow(m_ink);
}

void RDSWhiteboardOverlay::close()
{
	clear();
	m_send = {};
	m_geometryQuery = {};
	m_sendFailed = false;
	m_consecutiveSendFailures = 0;
	if (m_input != nullptr)
	{
		KillTimer(m_input, SEND_TIMER);
		DestroyWindow(m_input);
		m_input = nullptr;
	}
	if (m_ink != nullptr)
	{
		DestroyWindow(m_ink);
		m_ink = nullptr;
	}
	if (m_inkPen != nullptr)
	{
		DeleteObject(m_inkPen);
		m_inkPen = nullptr;
	}
	if (m_inkBrush != nullptr)
	{
		DeleteObject(m_inkBrush);
		m_inkBrush = nullptr;
	}
	m_bounds = {};
	m_desktopBounds = {};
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
			POINT screenPt{GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)};
			ClientToScreen(window, &screenPt);
			const HWND owner = GetWindow(window, GW_OWNER);
			if (owner != nullptr && GetForegroundWindow() != owner)
				SetForegroundWindow(owner);
			followSurface();
			SetCapture(window);
			m_drawing = GetCapture() == window;
			if (m_drawing)
			{
				ScreenToClient(window, &screenPt);
				addPoint(screenPt, true, true);
			}
		}
		return 0;
	case WM_MOUSEMOVE:
		if (window == m_input && m_drawing)
		{
			// Guard against missed WM_LBUTTONUP (e.g., focus jump, UAC, or floating toolbar click)
			// so the pen never stays stuck scribbling diagonal lines across the viewport.
			if ((word & MK_LBUTTON) == 0)
			{
				releaseStroke();
				flush();
				return 0;
			}
			addPoint({GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)}, false, false);
		}
		return 0;
	case WM_LBUTTONUP:
		if (window == m_input && m_drawing)
		{
			addPoint({GET_X_LPARAM(parameter), GET_Y_LPARAM(parameter)}, false, true);
			releaseStroke();
			flush();
		}
		return 0;
	case WM_CAPTURECHANGED:
		m_drawing = false;
		flush();
		return 0;
	case WM_CANCELMODE:
		releaseStroke();
		flush();
		return 0;
	case WM_TIMER:
		if (window == m_input && word == SEND_TIMER)
		{
			if (m_drawing && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0)
				releaseStroke();
			followSurface();
			flush();
			retireExpiredPreviewSegments(GetTickCount64());
		}
		return 0;
	}
	return DefWindowProcW(window, message, word, parameter);
}

void RDSWhiteboardOverlay::paint(HDC context, const RECT &clip) const
{
	const int clipW = clip.right - clip.left;
	const int clipH = clip.bottom - clip.top;
	if (clipW <= 0 || clipH <= 0)
		return;

	if (m_visibleSegments.empty())
	{
		FillRect(context, &clip, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		return;
	}

	// Double-buffer into an offscreen bitmap sized to the dirty rectangle so layered
	// color-keyed ink never flickers when appending strokes.
	HDC drawDc = context;
	HDC memDc = CreateCompatibleDC(context);
	HBITMAP memBmp = memDc != nullptr ? CreateCompatibleBitmap(context, clipW, clipH) : nullptr;
	HGDIOBJ oldBmp = nullptr;
	int offsetX = 0;
	int offsetY = 0;
	if (memDc != nullptr && memBmp != nullptr)
	{
		oldBmp = SelectObject(memDc, memBmp);
		if (oldBmp != nullptr && oldBmp != HGDI_ERROR)
		{
			drawDc = memDc;
			offsetX = -clip.left;
			offsetY = -clip.top;
			const RECT localRect{0, 0, clipW, clipH};
			FillRect(drawDc, &localRect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		}
	}
	if (drawDc == context)
		FillRect(context, &clip, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

	const bool ownsPen = (m_inkPen == nullptr);
	const bool ownsBrush = (m_inkBrush == nullptr);
	const HPEN pen = ownsPen ? CreateSmoothInkPen() : m_inkPen;
	const HBRUSH brush = ownsBrush ? CreateSolidBrush(INK_COLOR) : m_inkBrush;
	if (pen != nullptr && brush != nullptr)
	{
		const auto oldPen = SelectObject(drawDc, pen);
		const auto oldBrush = SelectObject(drawDc, brush);
		for (const auto &entry : m_visibleSegments)
		{
			const auto &segment = entry.segment;
			const RECT extent = segmentBounds(segment);
			RECT intersection{};
			if (!IntersectRect(&intersection, &extent, &clip))
				continue;
			const auto start = toClient(segment.startX, segment.startY);
			const auto end = toClient(segment.endX, segment.endY);
			const int sx = start.x + offsetX;
			const int sy = start.y + offsetY;
			const int ex = end.x + offsetX;
			const int ey = end.y + offsetY;
			if (sx == ex && sy == ey)
			{
				const int r = MARK_WIDTH / 2;
				Ellipse(drawDc, sx - r, sy - r, sx + r + 1, sy + r + 1);
			}
			else
			{
				MoveToEx(drawDc, sx, sy, nullptr);
				LineTo(drawDc, ex, ey);
			}
		}
		SelectObject(drawDc, oldPen);
		SelectObject(drawDc, oldBrush);
	}
	if (ownsPen && pen != nullptr)
		DeleteObject(pen);
	if (ownsBrush && brush != nullptr)
		DeleteObject(brush);

	if (drawDc == memDc)
	{
		BitBlt(context, clip.left, clip.top, clipW, clipH, memDc, 0, 0, SRCCOPY);
		SelectObject(memDc, oldBmp);
	}
	if (memBmp != nullptr)
		DeleteObject(memBmp);
	if (memDc != nullptr)
		DeleteDC(memDc);
}

void RDSWhiteboardOverlay::addPoint(POINT clientPoint, bool first, bool forceCommit)
{
	if (m_sendFailed)
		return;
	const RECT &desk = IsRectEmpty(&m_desktopBounds) ? m_bounds : m_desktopBounds;
	const LONG maxX = desk.right - desk.left - 1;
	const LONG maxY = desk.bottom - desk.top - 1;
	if (maxX <= 0 || maxY <= 0)
		return;
	const LONG deskX = (m_bounds.left + clientPoint.x) - desk.left;
	const LONG deskY = (m_bounds.top + clientPoint.y) - desk.top;
	const POINT clamped{(std::clamp)(deskX, 0L, maxX), (std::clamp)(deskY, 0L, maxY)};
	if (!first && !forceCommit)
	{
		const LONG dx = std::abs(clamped.x - m_lastClientPoint.x);
		const LONG dy = std::abs(clamped.y - m_lastClientPoint.y);
		if (dx + dy < MIN_CLIENT_STEP_PIXELS)
			return;
	}
	const POINT current{
		MulDiv(clamped.x, COORDINATE_LIMIT, maxX),
		MulDiv(clamped.y, COORDINATE_LIMIT, maxY)};
	if (first)
	{
		m_lastNormalized = current;
		m_lastClientPoint = clamped;
	}
	else if (m_lastNormalized.x == current.x && m_lastNormalized.y == current.y)
	{
		return;
	}
	else
	{
		m_lastClientPoint = clamped;
	}
	trimVisibleIfNeeded();
	const RDSWhiteboardSegment segment{
		static_cast<std::uint16_t>(m_lastNormalized.x),
		static_cast<std::uint16_t>(m_lastNormalized.y),
		static_cast<std::uint16_t>(current.x),
		static_cast<std::uint16_t>(current.y)};
	m_lastNormalized = current;
	m_visibleSegments.push_back({segment, 0ULL});
	m_pendingSegments.push_back(segment);
	const RECT dirty = segmentBounds(segment);
	InvalidateRect(m_ink, &dirty, FALSE);
	// Defer normal virtual-channel SendData bursts to SEND_TIMER so fast mouse moves stay 60+ Hz.
}

void RDSWhiteboardOverlay::flush()
{
	if (m_pendingSegments.empty() || !m_send || m_sendFailed)
		return;
	for (std::size_t batch = 0; batch < MAXIMUM_BATCHES_PER_FLUSH && !m_pendingSegments.empty(); ++batch)
	{
		const std::size_t count = (std::min)(MAXIMUM_WHITEBOARD_PACKET_SEGMENTS, m_pendingSegments.size());
		RDSWhiteboardMessage message{RDSWhiteboardOperation::AppendWhiteboardOperation, {}};
		message.segments.reserve(count);
		for (std::size_t i = 0; i < count; ++i)
			message.segments.push_back(m_pendingSegments[i]);
		if (SUCCEEDED(m_send(message)))
		{
			m_pendingSegments.erase(
				m_pendingSegments.begin(),
				m_pendingSegments.begin() + static_cast<std::ptrdiff_t>(count));
			// When m_previewHoldMs == 0 (default), keep client-side vector strokes until clear()/close()
			// so strokes never vanish and pop back before a slow RDP video frame arrives.
			if (m_previewHoldMs > 0U)
			{
				const ULONGLONG expireAt = GetTickCount64() + static_cast<ULONGLONG>(m_previewHoldMs);
				std::size_t marked = 0;
				for (auto &entry : m_visibleSegments)
				{
					if (marked >= count)
						break;
					if (entry.expireTick == 0ULL)
					{
						entry.expireTick = expireAt;
						++marked;
					}
				}
			}
			m_consecutiveSendFailures = 0;
		}
		else
		{
			// Retry transient virtual-channel backpressure across ticks instead of closing whiteboard immediately.
			++m_consecutiveSendFailures;
			if (m_consecutiveSendFailures >= MAXIMUM_CONSECUTIVE_SEND_FAILURES)
				m_sendFailed = true;
			break;
		}
	}
}

void RDSWhiteboardOverlay::retireExpiredPreviewSegments(ULONGLONG nowTick)
{
	if (m_input == nullptr || m_visibleSegments.empty())
		return;
	RECT dirty{};
	std::size_t writeIndex = 0;
	bool anyExpired = false;
	for (std::size_t i = 0; i < m_visibleSegments.size(); ++i)
	{
		const auto &entry = m_visibleSegments[i];
		if (entry.expireTick != 0ULL && nowTick >= entry.expireTick)
		{
			const RECT extent = segmentBounds(entry.segment);
			UnionRect(&dirty, &dirty, &extent);
			anyExpired = true;
		}
		else
		{
			if (writeIndex != i)
				m_visibleSegments[writeIndex] = entry;
			++writeIndex;
		}
	}
	if (!anyExpired)
		return;
	m_visibleSegments.resize(writeIndex);
	if (m_ink != nullptr && !IsRectEmpty(&dirty))
		InvalidateRect(m_ink, &dirty, FALSE);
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
	const int pad = MARK_WIDTH + 2;
	return {(std::min)(start.x, end.x) - pad, (std::min)(start.y, end.y) - pad,
		(std::max)(start.x, end.x) + pad + 1, (std::max)(start.y, end.y) + pad + 1};
}

POINT RDSWhiteboardOverlay::toClient(std::uint16_t x, std::uint16_t y) const
{
	const RECT &desk = IsRectEmpty(&m_desktopBounds) ? m_bounds : m_desktopBounds;
	const LONG deskMaxX = (std::max)(0L, desk.right - desk.left - 1);
	const LONG deskMaxY = (std::max)(0L, desk.bottom - desk.top - 1);
	return {
		(desk.left - m_bounds.left) + MulDiv(x, deskMaxX, COORDINATE_LIMIT),
		(desk.top - m_bounds.top) + MulDiv(y, deskMaxY, COORDINATE_LIMIT)};
}
}
