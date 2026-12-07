/*
 * File: relay_app_controller.h
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Define role-specific RDP session hooks for the shared Win32 window.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RELAY_APP_CONTROLLER_H_
#define REMOTE_RELAY_APP_CONTROLLER_H_

#include <windows.h>

#include <chrono>
#include <string>
#include <vector>

#include "remote/crypto_hash.h"
#include "remote/managed_files.h"
#include "remote/relay_connection.h"

namespace remote
{
constexpr UINT WHITEBOARD_STATE_CHANGED_MESSAGE = WM_APP + 0x53U;
constexpr UINT VIEWER_OPTIONS_CHANGED_MESSAGE = WM_APP + 0x54U;
constexpr UINT REMOTE_AUDIO_DRAIN_MESSAGE = WM_APP + 0x55U;

enum class RDSViewerCursorMode
{
	StandardCursorMode = 0,
	DotCursorMode = 1,
	HiddenLocalCursorMode = 2
};

enum class RDSViewerScaleMode
{
	SmartFillScaleMode = 0,
	StretchFillScaleMode = 1,
	NativePixelScaleMode = 2
};

enum class RDSTerminalState
{
	IdleTerminalState = 0,
	RequestingTerminalState,
	ReadyTerminalState,
	ClosingTerminalState
};

enum class RDSBannerTone
{
	NoneBannerTone = 0,
	AmberBannerTone,
	BlueBannerTone,
	GreenBannerTone,
	RedBannerTone
};

struct RDSViewerBanner
{
	RDSBannerTone tone = RDSBannerTone::NoneBannerTone;
	std::wstring text;
};

enum class RDSApplicationAction
{
	RequestDiagnosticsApplicationAction = 0,
	CycleSharedDisplayApplicationAction,
	RefreshSharedDisplayApplicationAction,
	ToggleRecordingApplicationAction,
	ToggleTerminalApplicationAction,
	OfferBackupApplicationAction,
	BrowseRemoteFilesApplicationAction,
	DownloadRemoteFileApplicationAction,
	CancelFileTasksApplicationAction,
	CancelExecutionApplicationAction,
	ToggleWhiteboardApplicationAction,
	ClearWhiteboardApplicationAction,
	CycleColorDepthApplicationAction,
	ToggleRemoteWallpaperApplicationAction,
	ToggleDotCursorApplicationAction,
	CycleScaleModeApplicationAction,
	ToggleRemoteAudioApplicationAction,
	SubmitRdpBatchApplicationAction
};

class IRDSRelayApplicationController
{
public:
	virtual ~IRDSRelayApplicationController();

	virtual HRESULT initialize(HWND sessionHost) = 0;
	virtual void setDeviceAccess(
		const RDSSha256Digest &binding, const std::wstring &expectedId) = 0;
	virtual void setDeviceAccessPolicy(
		bool persistent, std::chrono::steady_clock::time_point expiresAt);
	virtual void setRequireControlApproval(bool requireApproval);
	virtual std::size_t activeParticipantCount() const;
	virtual HRESULT onPaired(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		RDSRdpBackend backend) = 0;
	virtual HRESULT onDataOffer(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer) = 0;
	virtual bool onParticipantDisconnected(
		const RDSRelaySessionId &sessionId) = 0;
	virtual HRESULT onInvitation(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) = 0;
	virtual HRESULT onControlMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId,
		std::wstring *status,
		std::wstring *nextButtonLabel) = 0;
	virtual HRESULT onTaskMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status) = 0;
	virtual void stop() = 0;
	virtual void resize(int width, int height) = 0;
	virtual bool supportsControlToggle() const = 0;
	virtual bool isControlGranted() const { return false; }
	virtual bool isControlPending() const { return false; }
	virtual int controlViewOnlyReasonCode() const { return 0; } // 0=unknown, 1=approval required, 2=busy, 3=rejected
	virtual bool canRevokeControl() const;
	virtual HRESULT toggleControl(
		std::wstring *status,
		std::wstring *nextButtonLabel) = 0;
	virtual HRESULT updateControlLease(
		std::wstring *status,
		std::wstring *nextButtonLabel) = 0;
	virtual bool supportsCommandSubmission() const = 0;
	virtual HRESULT submitCommand(
		const std::wstring &command,
		std::wstring *status) = 0;
	virtual HRESULT offerFile(
		const std::wstring &path,
		std::wstring *status) = 0;
	virtual bool isListingRequest(const RDSRelaySessionId &, std::uint64_t) const { return false; }
	virtual void setFileRequireHostAuth(bool requireHostAuth);
	virtual void setTerminalOnlyMode(bool terminalOnly);
	virtual bool isTerminalOnlyMode() const;
	virtual bool isRdpDegradedFallback() const;
	virtual bool supportsManagedFiles() const;
	virtual HRESULT beginFileJob(const RDSFileJob &job, std::uint64_t *requestId, std::wstring *status);
	virtual RDSFileProgress fileProgress() const;
	virtual RDSConnectionCounters kcpCounters() const;
	virtual HWND viewerSurface() const;
	virtual bool isWhiteboardOpening() const;
	virtual long viewerColorDepth() const;
	virtual bool isRemoteWallpaperHidden() const;
	virtual bool isRemoteAudioEnabled() const { return false; }
	virtual bool isRemoteAudioConfirmed() const { return false; }
	virtual void drainPendingAudio() {}
	virtual RDSViewerCursorMode cursorMode() const;
	virtual bool isDotCursorEnabled() const;
	virtual RDSViewerScaleMode scaleMode() const;
	virtual bool isTerminalPending() const;
	virtual bool isTerminalReady() const;
	virtual RDSTerminalState terminalState() const;
	virtual RDSViewerBanner viewerBanner() const;
	virtual std::wstring hostApprovalBannerText() const;
	virtual void setViewerWindowActive(bool active);
	virtual bool focusViewerInput() { return false; }
	virtual unsigned int authLockoutRemainingSeconds() const;
	virtual bool hasAuthenticatedDeviceSession() const;
	virtual bool isTemporaryAccessConsumed() const;
	virtual bool hasPendingRecording() const { return false; }
	virtual bool supportsApplicationAction(RDSApplicationAction action) const = 0;
	virtual HRESULT performApplicationAction(
		RDSApplicationAction action,
		const std::wstring &argument,
		std::wstring *status) = 0;
};
}

#endif // REMOTE_RELAY_APP_CONTROLLER_H_
