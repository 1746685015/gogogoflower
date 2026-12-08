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
#include <memory>
#include <string>

#include "remote/rdp_audio_channel.h"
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

class RDSHostCursorOverlay;

class RDSSharingProbe
{
public:
	RDSSharingProbe();
	~RDSSharingProbe();

	HRESULT init();
	HRESULT checkTransportStreamSupport() const;
	HRESULT open(bool preferLegacyColorDepth = false);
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
	void disconnectAttendee(const std::wstring &attendeeName);
	HRESULT selectNextSharedDisplay(std::wstring *description);
	HRESULT refreshSharedDisplay(std::wstring *description);
	HRESULT setSharedDesktopRect(const RECT &bounds);
	HRESULT getSharedDesktopRect(RECT *bounds) const;
	HRESULT enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive);
	HRESULT sendWhiteboard(const RDSWhiteboardMessage &message);
	bool isWhiteboardAttendee(long attendee) const;
	void resetWhiteboardAttendee();
	HRESULT enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
		RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch,
		RDSRdpDisplayOptionsChannel::ReceiveTelemetry receiveTelemetry = {});
	HRESULT sendDisplayOption(RDSDisplayOptionOperation operation);
	HRESULT sendDisplayTelemetry(const RDSDisplayTelemetryMessage &message);
	HRESULT sendBatchGrant(std::uint64_t controlGeneration);
	bool isDisplayOptionsAttendee(long attendee) const;
	HRESULT enableAudio(RDSRdpAudioChannel::Receive receive);
	HRESULT sendAudioControl(long attendee, RDSAudioChannelMessageKind kind, std::wstring_view errorCode = {});
	HRESULT sendAudioData(long attendee, const std::uint8_t *data, std::size_t length);
	bool isAudioChannelOpen() const;
	void disableAudio();
	const std::wstring &legacyOpenAudit() const { return m_legacyOpenAudit; }
	void onControlEnded();
	void resetDisplayOptionsAttendee(bool resetSessionDisplay = true);
	HRESULT setWallpaperHidden(bool hidden);
	bool isWallpaperHidden() const;
	HRESULT setHostCursorHidden(bool hidden);
	bool isHostCursorHidden() const;
	bool supportsCaptureExcludedCursor() const;
	HRESULT setDisplayQualityMode(RDSDisplayQualityMode mode);
	RDSDisplayQualityMode displayQualityMode() const;
	void setLegacyViewerMode(bool legacy);
	bool isLegacyViewerMode() const;
	RDSDisplayTelemetryMessage buildHostDisplayStatus() const;
	HRESULT lastCapturePacingResult() const;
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
	void applyModernColorDepth(long bitsPerPixel);

	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession> m_session;
	std::wstring m_sharedDisplayDevice;
	bool m_isOpen;
	bool m_modernCapture;
	bool m_legacyViewerMode = false;
	RDSDisplayQualityMode m_qualityMode;
	long m_actualColorDepth = 32;
	bool m_animationsSuppressed = false;
	long m_minimumCaptureIntervalMs;
	long m_captureIntervalMs;
	bool m_capturePacingSupported;
	HRESULT m_capturePacingLastHr = S_OK;
	DWORD m_savedPriorityClass = 0;
	bool m_priorityBoosted = false;
	unsigned int m_capturePressureStreak = 0;
	std::chrono::steady_clock::time_point m_lastCapturePressure;
	RDSRdpWhiteboardChannel m_whiteboardChannel;
	long m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
	RDSRdpDisplayOptionsChannel m_displayOptionsChannel;
	long m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	RDSRdpAudioChannel m_audioChannel;
	std::wstring m_legacyOpenAudit;
	HCURSOR m_classifiedCursor = nullptr;
	std::chrono::steady_clock::time_point m_cursorRecheckAt{};
	bool m_hasSentHostCursor = false;
	RDSDisplayOptionOperation m_lastSentHostCursor = RDSDisplayOptionOperation::HostCursorArrowDisplayOption;
	std::unique_ptr<RDSHostCursorOverlay> m_cursorOverlay;
	ANIMATIONINFO m_savedAnimation{};
	bool m_savedAnimationValid = false;
	BOOL m_savedClientAreaAnimation = FALSE;
	bool m_savedClientAreaAnimationValid = false;
	BOOL m_savedDragFullWindows = FALSE;
	bool m_savedDragFullWindowsValid = false;
	BOOL m_savedMenuAnimation = FALSE;
	bool m_savedMenuAnimationValid = false;
	BOOL m_savedMenuFade = FALSE;
	bool m_savedMenuFadeValid = false;
	BOOL m_savedSelectionFade = FALSE;
	bool m_savedSelectionFadeValid = false;
	BOOL m_savedDropShadow = FALSE;
	bool m_savedDropShadowValid = false;
	BOOL m_savedSmoothScrolling = FALSE;
	bool m_savedSmoothScrollingValid = false;
	BOOL m_savedComboAnimation = FALSE;
	bool m_savedComboAnimationValid = false;
	BOOL m_savedTooltipAnimation = FALSE;
	bool m_savedTooltipAnimationValid = false;
	BOOL m_savedTooltipFade = FALSE;
	bool m_savedTooltipFadeValid = false;
	std::wstring m_savedWallpaper;
	bool m_savedWallpaperWasSolid = false;
	bool m_wallpaperUsedCom = false;
	bool m_wallpaperHidden = false;
	bool m_hostCursorHidden = false;
};
}

#endif // SERVER_WIN32_RDP_SHARING_PROBE_H_
