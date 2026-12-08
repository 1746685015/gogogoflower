/*
 * File: client_session_controller.h
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Connect the Client Viewer to the Relay-backed RDP transport.
 * SPDX-License-Identifier: MIT
 */

#ifndef CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_
#define CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_

#include <windows.h>
#include <wrl/client.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "rdp/rdp_viewer_probe.h"
#include "remote/crypto_hash.h"
#include "remote/file_task_controller.h"
#include "remote/key_exchange.h"
#include "remote/kcp_udp_session.h"
#include "remote/loopback_bridge.h"
#include "remote/rdp_audio_channel.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_app_controller.h"
#include "remote/remote_audio_engine.h"
#include "remote/screen_recorder.h"
#include "remote/whiteboard_overlay.h"
#include "remote/transport_readiness.h"

namespace remote
{
class RDSClientSessionController final : public IRDSRelayApplicationController
{
public:
	RDSClientSessionController();
	virtual ~RDSClientSessionController() override;

	virtual HRESULT initialize(HWND sessionHost) override;
	virtual void setDeviceAccess(const RDSSha256Digest &binding, const std::wstring &expectedId) override;
	virtual HRESULT onPaired(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		RDSRdpBackend backend) override;
	virtual HRESULT onDataOffer(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		const RDSDataOffer &offer) override;
	virtual bool onParticipantDisconnected(
		const RDSRelaySessionId &sessionId) override;
	virtual HRESULT onInvitation(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) override;
	virtual HRESULT onControlMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId,
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual HRESULT onTaskMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status) override;
	virtual void stop() override;
	virtual void resize(int width, int height) override;
	virtual bool supportsControlToggle() const override;
	virtual bool isControlGranted() const override { return m_controlGranted; }
	virtual bool isControlPending() const override { return m_controlPending; }
	virtual int controlViewOnlyReasonCode() const override;
	virtual HRESULT toggleControl(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual HRESULT updateControlLease(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual bool supportsCommandSubmission() const override;
	virtual HRESULT submitCommand(
		const std::wstring &command,
		std::wstring *status) override;
	virtual HRESULT offerFile(
		const std::wstring &path,
		std::wstring *status) override;
	bool isListingRequest(const RDSRelaySessionId &sessionId, std::uint64_t requestId) const override;
	virtual void setFileRequireHostAuth(bool requireHostAuth) override;
	virtual void setTerminalOnlyMode(bool terminalOnly) override;
	virtual bool isTerminalOnlyMode() const override;
	virtual bool isRdpDegradedFallback() const override;
	virtual bool supportsManagedFiles() const override;
	virtual HRESULT beginFileJob(const RDSFileJob &job, std::uint64_t *requestId, std::wstring *status) override;
	virtual RDSFileProgress fileProgress() const override;
	virtual RDSConnectionCounters kcpCounters() const override;
	virtual HWND viewerSurface() const override;
	virtual bool isWhiteboardOpening() const override;
	virtual long viewerColorDepth() const override;
	virtual bool isRemoteWallpaperHidden() const override;
	virtual bool isRemoteAudioEnabled() const override { return m_remoteAudioEnabled; }
	virtual bool isRemoteAudioConfirmed() const override { return m_remoteAudioConfirmed; }
	virtual RDSViewerCursorMode cursorMode() const override;
	virtual bool isDotCursorEnabled() const override;
	virtual RDSViewerScaleMode scaleMode() const override;
	virtual bool isTerminalPending() const override;
	virtual bool isTerminalReady() const override;
	virtual RDSTerminalState terminalState() const override;
	virtual RDSViewerBanner viewerBanner() const override;
	virtual std::wstring hostApprovalBannerText() const override;
	virtual void setViewerWindowActive(bool active) override;
	virtual bool focusViewerInput() override;
	virtual bool hasPendingRecording() const override { return m_recordingPending; }
	virtual bool supportsApplicationAction(RDSApplicationAction action) const override;
	virtual HRESULT performApplicationAction(
		RDSApplicationAction action,
		const std::wstring &argument,
		std::wstring *status) override;

private:
	RDSClientSessionController(const RDSClientSessionController &) = delete;
	RDSClientSessionController &operator=(const RDSClientSessionController &) = delete;
	HRESULT beginKeyExchange(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId);
	HRESULT handleKeyExchangeMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status);
	HRESULT completeKeyExchange(std::wstring *status);
	HRESULT recoverTransport(RDSTransportFailureReason reason, std::wstring *status);
	void receiveWhiteboard(long sender, const RDSWhiteboardMessage &message);
	void receiveDisplayOption(long sender, RDSDisplayOptionOperation operation);
	void receiveDisplayTelemetry(long sender, RDSDisplayTelemetryMessage message);
	void receiveAudio(long sender, const RDSAudioChannelMessage &message);
	void stopRemoteAudio();
	HRESULT performWhiteboardAction(RDSApplicationAction action, std::wstring *status);
	void closeWhiteboard();
	void resetDisplayOptionState();
	void resetControlBoundDisplayState();
	bool isAwaitingHostLocalApproval() const;
	void syncViewerControlCursorState();
	void setFlashBanner(RDSBannerTone tone, std::wstring text, std::chrono::seconds duration);
	void pollLatencyProbe(std::chrono::steady_clock::time_point now);
	void updateWeakNetworkStatus(std::chrono::steady_clock::time_point now);
	HRESULT stopRecording();
	std::wstring buildHostDisplaySummary() const;
	void clearCommandTask();
	HRESULT cancelCommandRequest(std::wstring *status);
	void receiveRdpBatchGrant(long sender, RDSRdpBatchMessage message);
	void syncHostCursorVisibility(bool resetAttempts);
	void notifyWhiteboardState();
	void notifyViewerOptionsState();

	HWND m_sessionHost;
	RDSRelayConnection *m_connection;
	RDSSha256Digest m_deviceAccessBinding;
	std::wstring m_expectedDeviceId;
	bool m_deviceAccessSession;
	bool m_fileOnlySession;
	bool m_terminalOnlySession = false;
	bool m_terminalOnlyReady = false;
	bool m_rdpDegradedFallback = false;
	std::chrono::steady_clock::time_point m_terminalOnlyDeadline{};
	bool m_fileExchangeAuthenticated;
	bool m_fileSessionReady;
	bool m_managedFileSession = false;
	bool m_fileRequireHostAuth = false;
	std::uint64_t m_managedPullId = 0;
	RDSFileJob m_managedPull{};
	std::chrono::steady_clock::time_point m_fileHandshakeDeadline;
	RDSRelaySessionId m_sessionId;
	RDSViewerProbe m_viewer;
	RDSWhiteboardOverlay m_whiteboard;
	std::chrono::steady_clock::time_point m_whiteboardDeadline{};
	bool m_whiteboardChannelReady = false;
	bool m_displayOptionsChannelReady = false;
	bool m_audioChannelReady = false;
	bool m_remoteAudioEnabled = false;
	bool m_remoteAudioConfirmed = false;
	std::chrono::steady_clock::time_point m_remoteAudioHandshakeDeadline{};
	RDSAudioPlayer m_audioPlayer;
	std::vector<std::int16_t> m_audioDecodeBuffer;
	bool m_remoteWallpaperHidden = false;
	bool m_remoteWallpaperPending = false;
	std::chrono::steady_clock::time_point m_remoteWallpaperDeadline{};
	long m_displayQualityLevel = 32;
	bool m_displayQualityPending = false;
	bool m_displayQualityRejected = false;
	std::chrono::steady_clock::time_point m_displayQualityDeadline{};
	bool m_hasHostDisplayStatus = false;
	bool m_hostModernCapture = true;
	bool m_hostPacingSupported = true;
	long m_hostColorDepth = 32;
	bool m_hostAnimationsSuppressed = false;
	bool m_hostMirrorCursorSupported = false;
	bool m_viewerCapabilitySent = false;
	long m_lastRequestedColorDepth = 0;
	bool m_hasHostControlPolicy = false;
	bool m_hostRequiresControlApproval = false;
	bool m_hostControlOccupied = false;
	bool m_controlDeniedAfterRequest = false;
	std::wstring m_remoteReceiveFolder;
	std::uint64_t m_nextLatencyProbeSeq = 1;
	std::uint64_t m_pendingProbeSeq = 0;
	std::chrono::steady_clock::time_point m_pendingProbeSentAt{};
	std::chrono::steady_clock::time_point m_nextProbeAt{};
	std::chrono::steady_clock::time_point m_lastProbeReplyAt{};
	std::chrono::steady_clock::time_point m_nextWeakNetworkSampleAt{};
	int m_measuredChannelRttMs = -1;
	int m_peakChannelRttMs = -1;
	bool m_channelProbeTimedOut = false;
	int m_hostReportedQueueMs = -1;
	std::size_t m_hostReportedPendingKb = 0;
	std::uint64_t m_lastWeakNetLossNum = 0;
	std::uint64_t m_lastWeakNetLossDen = 0;
	unsigned int m_severeNetworkStreak = 0;
	bool m_weakNetworkAutoDowngraded = false;
	bool m_weakNetworkAutoDowngradeConfirmed = false;
	RDSScreenRecorder m_screenRecorder;
	bool m_recordingPending = false;
	std::wstring m_recordingPath;
	RDSViewerBanner m_flashBanner{};
	std::chrono::steady_clock::time_point m_flashBannerExpiresAt{};
	std::chrono::steady_clock::time_point m_hostCursorSyncRetryAt{};
	std::chrono::steady_clock::time_point m_nextCursorHookRefreshAt{};
	unsigned int m_hostCursorSyncAttempts = 0;
	bool m_loopback;
	std::unique_ptr<RDSLoopbackBridge> m_bridge;
	std::unique_ptr<RDSKcpUdpSession> m_kcpSession;
	RDSKcpUdpSessionState m_reportedKcpState;
	RDSTransportReadiness m_transportReadiness;
	std::wstring m_pendingPeerFingerprint;
	RDSRelaySessionId m_pendingDataOfferSessionId;
	RDSDataOffer m_pendingDataOffer;
	bool m_hasPendingDataOffer;
	std::unique_ptr<RDSKeyExchange> m_keyExchange;
	Microsoft::WRL::ComPtr<RDSRdpTransportStream> m_stream;
	bool m_controlGranted;
	std::uint64_t m_rdpBatchGeneration = 0;
	bool m_rdpBatchAwaitingApproval = false;
	bool m_commandAwaitingApproval = false;
	bool m_viewerWindowActive = true;
	std::chrono::steady_clock::time_point m_rdpBatchApprovalDeadline{};
	std::chrono::steady_clock::time_point m_commandCancellationDeadline{};
	bool m_controlPending;
	bool m_recovering;
	std::chrono::steady_clock::time_point m_recoveryDeadline;
	std::uint64_t m_nextTaskId;
	std::uint64_t m_activeCommandTaskId;
	std::uint64_t m_activeDiagnosticTaskId;
	std::uint64_t m_activeTerminalTaskId;
	bool m_terminalReady;
	RDSTerminalState m_terminalState = RDSTerminalState::IdleTerminalState;
	std::chrono::steady_clock::time_point m_terminalRequestDeadline{};
	std::chrono::steady_clock::time_point m_terminalCloseDeadline{};
	std::uint64_t m_activeFileBrowseTaskId;
	bool m_listingRequested = false;
	RDSFileTaskController m_fileTasks;
};
}

#endif // CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_
