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

#include "remote/rdp_display_options_channel.h"
#include "remote/rdp_whiteboard_channel.h"

namespace remote
{
enum class RDSDisplayQualityMode
{
	Fast = 0,
	Balanced = 1,
	Crisp = 2
};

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
	HRESULT setAttendeeInputLevel(const std::wstring &attendeeName, CTRL_LEVEL controlLevel);
	HRESULT selectNextSharedDisplay(std::wstring *description);
	HRESULT refreshSharedDisplay(std::wstring *description);
	HRESULT setSharedDesktopRect(const RECT &bounds);
	HRESULT getSharedDesktopRect(RECT *bounds) const;
	HRESULT enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive);
	HRESULT sendWhiteboard(const RDSWhiteboardMessage &message);
	bool isWhiteboardAttendee(long attendee) const;
	void resetWhiteboardAttendee();
	HRESULT enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
		RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch);
	HRESULT sendDisplayOption(RDSDisplayOptionOperation operation);
	HRESULT sendBatchGrant(std::uint64_t controlGeneration);
	bool isDisplayOptionsAttendee(long attendee) const;
	void resetDisplayOptionsAttendee();
	HRESULT setWallpaperHidden(bool hidden);
	bool isWallpaperHidden() const;
	HRESULT setHostCursorHidden(bool hidden);
	bool isHostCursorHidden() const;
	HRESULT setDisplayQualityMode(RDSDisplayQualityMode mode);
	RDSDisplayQualityMode displayQualityMode() const;
	HRESULT updateCapturePacing(std::uint64_t queuedMilliseconds);
	void syncHostCursorShape();
	void close();
	bool isOpen() const;

private:
	RDSSharingProbe(const RDSSharingProbe &) = delete;
	RDSSharingProbe &operator=(const RDSSharingProbe &) = delete;
	void suppressWindowAnimations();
	void restoreWindowAnimations();
	void restoreDesktopEffects();
	HRESULT setAttendeeControlLevel(const std::wstring &attendeeName,
		CTRL_LEVEL controlLevel, bool updateChannelAccess, int *changedAttendees);

	HRESULT applyCaptureInterval(long intervalMs);

	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession> m_session;
	std::wstring m_sharedDisplayDevice;
	bool m_isOpen;
	RDSDisplayQualityMode m_qualityMode;
	long m_minimumCaptureIntervalMs;
	long m_captureIntervalMs;
	bool m_capturePacingSupported;
	std::chrono::steady_clock::time_point m_lastCapturePressure;
	RDSRdpWhiteboardChannel m_whiteboardChannel;
	long m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
	RDSRdpDisplayOptionsChannel m_displayOptionsChannel;
	long m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	HCURSOR m_classifiedCursor = nullptr;
	std::chrono::steady_clock::time_point m_cursorRecheckAt{};
	bool m_hasSentHostCursor = false;
	RDSDisplayOptionOperation m_lastSentHostCursor = RDSDisplayOptionOperation::HostCursorArrowDisplayOption;
	ANIMATIONINFO m_savedAnimation{};
	bool m_savedAnimationValid = false;
	BOOL m_savedClientAreaAnimation = FALSE;
	bool m_savedClientAreaAnimationValid = false;
	BOOL m_savedDragFullWindows = FALSE;
	bool m_savedDragFullWindowsValid = false;
	BOOL m_savedMenuAnimation = FALSE;
	bool m_savedMenuAnimationValid = false;
	std::wstring m_savedWallpaper;
	bool m_savedWallpaperWasSolid = false;
	bool m_wallpaperUsedCom = false;
	bool m_wallpaperHidden = false;
	bool m_hostCursorHidden = false;
};
}

#endif // SERVER_WIN32_RDP_SHARING_PROBE_H_
