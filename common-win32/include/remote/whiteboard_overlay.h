/*
 * File: whiteboard_overlay.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Display normalized presentation marks over the shared desktop.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_WHITEBOARD_OVERLAY_H_
#define REMOTE_WHITEBOARD_OVERLAY_H_

#include "remote/rdp_whiteboard_channel.h"

namespace remote
{
class RDSWhiteboardOverlay
{
public:
	using Send = std::function<HRESULT(const RDSWhiteboardMessage &)>;

	RDSWhiteboardOverlay() = default;
	~RDSWhiteboardOverlay();
	bool open(HWND owner, HWND surface, Send send);
	void place(const RECT &bounds, bool visible);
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
	void placeWindow(HWND window, bool visible) const;
	void followSurface();
	void paint(HDC context, const RECT &clip) const;
	void addPoint(POINT clientPoint, bool first);
	void flush();
	void releaseStroke();
	RECT segmentBounds(const RDSWhiteboardSegment &segment) const;
	POINT toClient(std::uint16_t x, std::uint16_t y) const;

	HWND m_ink = nullptr;
	HWND m_input = nullptr;
	HWND m_surface = nullptr;
	RECT m_bounds{};
	Send m_send;
	std::vector<RDSWhiteboardSegment> m_visibleSegments;
	std::vector<RDSWhiteboardSegment> m_pendingSegments;
	POINT m_lastNormalized{};
	bool m_drawing = false;
	bool m_sendFailed = false;
};
}

#endif // REMOTE_WHITEBOARD_OVERLAY_H_
