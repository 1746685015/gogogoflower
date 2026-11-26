/*
 * File: rdp_sharing_probe.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Exercise the Windows RDP Sharing session APIs.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_RDP_SHARING_PROBE_H_
#define SERVER_WIN32_RDP_SHARING_PROBE_H_

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <string>

#include "remote/rdp_whiteboard_channel.h"

namespace remote
{
class RDSSharingProbe
{
public:
	RDSSharingProbe();
	~RDSSharingProbe();

	HRESULT init();
	HRESULT checkTransportStreamSupport() const;
	HRESULT open();
	HRESULT createInvitation(std::wstring *connectionString);
	HRESULT createInvitation(
		const std::wstring &groupName,
		std::wstring *connectionString);
	HRESULT connectUsingTransportStream(
		IRDPSRAPITransportStream *stream,
		const std::wstring &groupName,
		const std::wstring &attendeeName);
	HRESULT setAttendeeControlLevel(
		const std::wstring &attendeeName,
		CTRL_LEVEL controlLevel,
		int *changedAttendees);
	HRESULT selectNextSharedDisplay(std::wstring *description);
	HRESULT refreshSharedDisplay(std::wstring *description);
	HRESULT setSharedDesktopRect(const RECT &bounds);
	HRESULT getSharedDesktopRect(RECT *bounds) const;
	HRESULT enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive);
	HRESULT sendWhiteboard(const RDSWhiteboardMessage &message);
	bool isWhiteboardAttendee(long attendee) const;
	HRESULT updateCapturePacing(std::uint64_t queuedMilliseconds);
	void close();
	bool isOpen() const;

private:
	RDSSharingProbe(const RDSSharingProbe &) = delete;
	RDSSharingProbe &operator=(const RDSSharingProbe &) = delete;

	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession> m_session;
	std::wstring m_sharedDisplayDevice;
	bool m_isOpen;
	long m_captureIntervalMs;
	bool m_capturePacingSupported;
	std::chrono::steady_clock::time_point m_lastCapturePressure;
	RDSRdpWhiteboardChannel m_whiteboardChannel;
	long m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
};
}

#endif // SERVER_WIN32_RDP_SHARING_PROBE_H_
