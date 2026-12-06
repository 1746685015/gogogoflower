/*
 * File: whiteboard_overlay.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Display normalized presentation marks over the shared desktop.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_WHITEBOARD_OVERLAY_H_
#define REMOTE_WHITEBOARD_OVERLAY_H_

#include <deque>
#include <vector>

#include "remote/rdp_whiteboard_channel.h"

namespace remote
{
class RDSWhiteboardOverlay
{
public:
	using Send = std::function<HRESULT(const RDSWhiteboardMessage &)>;
	using SurfaceGeometryQuery = std::function<bool(RECT *clipBounds, RECT *desktopBounds)>;

	RDSWhiteboardOverlay() = default;
	~RDSWhiteboardOverlay();
	bool open(HWND owner, HWND surface, Send send);
	void setSurfaceGeometryQuery(SurfaceGeometryQuery query);
	void place(const RECT &bounds, bool visible);
	void syncToSurface();
	void setPreviewHoldMilliseconds(UINT holdMs);
	void append(const std::vector<RDSWhiteboardSegment> &segments);
	void clear();
	void close();
	bool isOpen() const;
	bool sendFailed() const;

private:
	RDSWhiteboardOverlay(const RDSWhiteboardOverlay &) = delete;
	RDSWhiteboardOverlay &operator=(const RDSWhiteboardOverlay &) = delete;
	static LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM word, LPARAM parameter);
	LRESULT handleMessage(HWND window, UINT message, WPARAM word, LPARAM parameter);
	void placeWithDesktop(const RECT &clipBounds, const RECT &desktopBounds, bool visible);
	void placeWindow(HWND window, bool visible) const;
	void followSurface();
	void paint(HDC context, const RECT &clip) const;
	void addPoint(POINT clientPoint, bool first, bool forceCommit);
	struct RDSVisibleSegment
	{
		RDSWhiteboardSegment segment{};
		ULONGLONG expireTick = 0ULL;
	};

	void trimVisibleIfNeeded();
	void retireExpiredPreviewSegments(ULONGLONG nowTick);
	void flush();
	void releaseStroke();
	RECT segmentBounds(const RDSWhiteboardSegment &segment) const;
	POINT toClient(std::uint16_t x, std::uint16_t y) const;

	HWND m_ink = nullptr;
	HWND m_input = nullptr;
	HWND m_surface = nullptr;
	HPEN m_inkPen = nullptr;
	HBRUSH m_inkBrush = nullptr;
	RECT m_bounds{};
	RECT m_desktopBounds{};
	Send m_send;
	SurfaceGeometryQuery m_geometryQuery;
	std::vector<RDSVisibleSegment> m_visibleSegments;
	std::deque<RDSWhiteboardSegment> m_pendingSegments;
	POINT m_lastNormalized{};
	POINT m_lastClientPoint{};
	UINT m_previewHoldMs = 0U;
	unsigned int m_consecutiveSendFailures = 0;
	bool m_drawing = false;
	bool m_sendFailed = false;
};
}

#endif // REMOTE_WHITEBOARD_OVERLAY_H_
