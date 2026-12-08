/*
 * File: server_session_controller.h
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Connect the Server sharing session to the Relay-backed RDP transport.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_
#define SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_

#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "command/command_task_runner.h"
#include "command/terminal_task_runner.h"
#include "rdp/rdp_sharing_probe.h"
#include "recording/screen_recorder.h"
#include "remote/crypto_hash.h"
#include "remote/device_access.h"
#include "remote/file_task_controller.h"
#include "remote/key_exchange.h"
#include "remote/kcp_udp_session.h"
#include "remote/loopback_bridge.h"
#include "remote/rdp_audio_channel.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_app_controller.h"
#include "remote/remote_audio_engine.h"
#include "remote/whiteboard_overlay.h"
#include "remote/transport_readiness.h"

namespace remote
{
class RDSServerSessionController final : public IRDSRelayApplicationController
{
public:
	RDSServerSessionController();
	virtual ~RDSServerSessionController() override;
	bool hasActiveSessions() const;
	virtual bool canRevokeControl() const override;
	virtual std::size_t activeParticipantCount() const override;
	bool requireControlApproval() const { return m_requireControlApproval; }
	virtual unsigned int authLockoutRemainingSeconds() const override;
	virtual bool hasAuthenticatedDeviceSession() const override;
	virtual bool isTemporaryAccessConsumed() const override;
	virtual RDSConnectionCounters kcpCounters() const override;

	virtual HRESULT initialize(HWND sessionHost) override;
	virtual void setDeviceAccess(const RDSSha256Digest &binding, const std::wstring &) override;
	virtual void setDeviceAccessPolicy(
		bool persistent, std::chrono::steady_clock::time_point expiresAt) override;
	virtual void setRequireControlApproval(bool requireApproval) override;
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
	virtual HRESULT toggleControl(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual HRESULT updateControlLease(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual void drainPendingAudio() override;
	HRESULT withRemoteInputPaused(const std::function<HRESULT()> &action);
	virtual bool supportsCommandSubmission() const override;
	virtual HRESULT submitCommand(
		const std::wstring &command,
		std::wstring *status) override;
	virtual HRESULT offerFile(
		const std::wstring &path,
		std::wstring *status) override;
	bool hasPendingRecording() const override { return m_recordingPending; }
	virtual bool supportsApplicationAction(RDSApplicationAction action) const override;
	virtual HRESULT performApplicationAction(
		RDSApplicationAction action,
		const std::wstring &argument,
		std::wstring *status) override;

private:
	RDSServerSessionController(const RDSServerSessionController &) = delete;
	RDSServerSessionController &operator=(const RDSServerSessionController &) = delete;
	struct RDSServerParticipant
	{
		std::wstring name;
		std::unique_ptr<RDSKcpUdpSession> kcpSession;
		std::unique_ptr<RDSLoopbackBridge> bridge;
		Microsoft::WRL::ComPtr<RDSRdpTransportStream> stream;
		std::shared_ptr<RDSFileTaskController> fileTasks;
		std::wstring authorizedFileRoot;
		std::vector<std::wstring> authorizedWriteFolders;
		bool fileApprovalPending;
		bool fileRequireHostAuth = true;
		bool controlPending;
		bool deviceAccess = false;
		bool fileOnly = false;
		bool terminalOnly = false;
		std::optional<bool> legacyViewer;
		std::uint64_t lastClientChannelLagMs = 0;
		std::chrono::steady_clock::time_point lastClientLagAt{};
		std::chrono::steady_clock::time_point lowQueueSince{};
		RDSKcpUdpSessionState reportedKcpState;
		RDSTransportReadiness readiness;
		std::wstring peerFingerprint;
	};
	struct RDSPendingDirectoryList
	{
		RDSRelaySessionId sessionId;
		std::uint64_t requestId;
		std::weak_ptr<RDSFileTaskController> owner;
		std::future<std::vector<std::uint8_t>> response;
	};
	HRESULT pollDirectoryLists(std::wstring *status);
	struct RDSPendingSecureSession
	{
		RDSDataOffer offer;
		std::unique_ptr<RDSKeyExchange> keyExchange;
		bool loopback = false;
		bool deviceAccess = false;
		bool fileOnly = false;
		bool terminalOnly = false;
		bool authFailureRecorded = false;
		std::chrono::steady_clock::time_point expires;
	};
	struct RDSPendingTransport
	{
		std::unique_ptr<RDSKcpUdpSession> session;
		RDSTransportReadiness readiness;
		std::wstring peerFingerprint;
		bool loopback = false;
		bool deviceAccess = false;
	};
	struct RDSPendingRdpBatch
	{
		RDSRelaySessionId sessionId;
		RDSRdpBatchMessage request;
	};
	struct RDSExecutionApproval
	{
		RDSRelaySessionId sessionId;
		std::uint64_t requestId = 0;
		std::uint64_t controlGeneration = 0;
		const std::wstring *prompt = nullptr;
		const wchar_t *title = nullptr;
		std::chrono::steady_clock::time_point expires;
		HWND window = nullptr;
		bool cancelled = false;
		bool timedOut = false;
		int lastDisplayedSeconds = -1;
	};
	HRESULT ensureSharingOpen(bool directRequested, bool preferLegacyColorDepth = false);
	void receiveWhiteboard(long sender, const RDSWhiteboardMessage &message);
	void receiveDisplayOption(long sender, RDSDisplayOptionOperation operation);
	void receiveDisplayTelemetry(long sender, RDSDisplayTelemetryMessage message);
	void sendHostDisplayStatus();
	void applyLegacyQueueTargets();
	void syncLegacyViewerMode();
	void receiveRdpBatch(long sender, RDSRdpBatchMessage request);
	bool canSubmitRdpBatch(const RDSRelaySessionId &sessionId, std::uint64_t controlGeneration) const;
	void discardPendingRdpBatch();
	HRESULT handleCommandOffer(RDSRelayConnection *connection, std::uint64_t requestId,
		const RDSRelaySessionId &sessionId, const RDSCommandOffer &offer,
		std::uint64_t controlGeneration, std::wstring *status);
	void updateWhiteboard();
	HRESULT openParticipant(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		std::unique_ptr<RDSKcpUdpSession> kcpSession,
		const RDSTransportReadiness &readiness,
		bool loopback,
		const wchar_t **operation);
	HRESULT beginKeyExchange(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		RDSPendingSecureSession *pendingSession);
	HRESULT handleKeyExchangeMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status);
	HRESULT completeKeyExchange(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		std::wstring *status);
	HRESULT activateTerminalOnlyParticipant(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		bool degraded,
		std::wstring *status);
	bool canAcceptDeviceAccessNow(
		std::chrono::steady_clock::time_point now,
		std::wstring *reason,
		HRESULT *errorCode) const;
	void rejectOtherPendingDeviceAccessSessions(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &acceptedSessionId);
	HRESULT recordDeviceAuthFailureAndReject(
		RDSRelayConnection *connection,
		std::map<RDSRelaySessionId, RDSPendingSecureSession>::iterator pending,
		std::uint64_t requestId,
		std::chrono::steady_clock::time_point now,
		std::wstring *status);
	HRESULT approveManagedDestination(const RDSRelaySessionId &sessionId, const RDSFileOffer &offer,
		std::wstring *destination);
	HRESULT grantControl(
		RDSRelaySessionId sessionId,
		std::wstring *status,
		std::wstring *nextButtonLabel);
	void settleInitialDeviceControl(
		RDSRelaySessionId sessionId,
		std::wstring *status,
		std::wstring *nextButtonLabel);
	HRESULT updatePendingTransports(std::wstring *status);
	HRESULT recoverTransport(
		const RDSRelaySessionId &sessionId,
		RDSTransportFailureReason reason,
		std::wstring *status);
	HRESULT confirmExecution(const RDSRelaySessionId &sessionId, std::uint64_t requestId,
		std::uint64_t controlGeneration, const std::wstring &prompt, const wchar_t *title);
	void cancelExecutionApproval();
	static INT_PTR CALLBACK executionApprovalProcedure(HWND window, UINT message, WPARAM word, LPARAM parameter);
	bool confirmLocalAction(const wchar_t *prompt, const wchar_t *title, UINT flags);
	HRESULT chooseFileRecipient(RDSRelaySessionId *recipient, std::wstring *status);
	HRESULT stopRecording();
	void receiveAudio(long sender, const RDSAudioChannelMessage &message);
	void stopRemoteAudioCapture();
	const wchar_t *recordTaskRequest(const RDSRelaySessionId &sessionId, std::uint64_t requestId);
	void runCommandTask(
		RDSRelaySessionId sessionId,
		std::uint64_t requestId,
		RDSCommandOffer offer);
	void runTerminalTask(
		RDSRelaySessionId sessionId,
		std::uint64_t requestId,
		std::uint32_t timeoutSeconds);

	HWND m_sessionHost;
	HWND m_audioWakeWindow = nullptr;
	RDSRelayConnection *m_connection;
	RDSSha256Digest m_deviceAccessBinding;
	RDSDeviceAuthLockout m_deviceAuthLockout;
	bool m_deviceAccessPersistent = true;
	bool m_requireControlApproval = false;
	std::chrono::steady_clock::time_point m_deviceAccessExpiresAt{};
	bool m_temporaryAccessConsumed = false;
	bool m_didAuthenticateDeviceSession = false;
	RDSSharingProbe m_sharing;
	RDSWhiteboardOverlay m_whiteboard;
	struct RDSAudioAttendeeState
	{
		std::chrono::steady_clock::time_point failingSince{};
		unsigned int fatalFailures = 0U;
	};
	RDSAudioLoopbackCapturer m_audioCapturer;
	std::map<long, RDSAudioAttendeeState> m_audioAttendees;
	std::vector<std::uint8_t> m_pendingAudioPacket;
	std::chrono::steady_clock::time_point m_pendingAudioPacketAt{};
	std::atomic<bool> m_audioWakePosted{false};
	RECT m_whiteboardBounds{};
	RDSRelaySessionId m_whiteboardSessionId{};
	std::map<RDSRelaySessionId, RDSServerParticipant> m_participants;
	std::vector<RDSPendingDirectoryList> m_directoryLists;
	std::map<RDSRelaySessionId, RDSPendingSecureSession> m_pendingSecureSessions;
	std::map<RDSRelaySessionId, RDSPendingTransport> m_pendingTransports;
	std::map<RDSRelaySessionId, std::chrono::steady_clock::time_point> m_recoveringSessions;
	RDSRelaySessionId m_controllerSessionId{};
	RDSRelaySessionId m_displayOptionsSessionId{};
	std::chrono::seconds m_controlLeaseDuration;
	std::chrono::steady_clock::time_point m_controlLeaseExpires;
	std::chrono::steady_clock::time_point m_sharingIdleCloseDeadline{};
	std::uint64_t m_controlGeneration = 0;
	bool m_remoteInputPaused = false;
	RDSCommandTaskRunner m_commandRunner;
	std::optional<RDSPendingRdpBatch> m_pendingRdpBatch;
	RDSExecutionApproval *m_executionApproval = nullptr;
	RDSScreenRecorder m_screenRecorder;
	RDSRelaySessionId m_recordingSessionId{};
	std::uint64_t m_recordingAuditId = 0;
	bool m_recordingPending = false;
	std::thread m_commandWorker;
	std::atomic<bool> m_commandCancelRequested;
	std::atomic<bool> m_commandCanReply;
	std::mutex m_commandMutex;
	RDSRelaySessionId m_commandSessionId;
	std::uint64_t m_commandRequestId;
	bool m_commandActive;
	RDSTerminalTaskRunner m_terminalRunner;
	std::thread m_terminalWorker;
	std::atomic<bool> m_terminalCancelRequested;
	std::atomic<bool> m_terminalCanReply;
	std::mutex m_terminalMutex;
	RDSRelaySessionId m_terminalSessionId;
	std::uint64_t m_terminalRequestId;
	bool m_terminalActive;
	std::map<RDSRelaySessionId, std::set<std::uint64_t>> m_seenTaskIds;
};
}

#endif // SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_
