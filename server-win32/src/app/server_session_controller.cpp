/*
 * File: server_session_controller.cpp
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Manage multi-viewer RDP sessions and single-controller arbitration.
 * SPDX-License-Identifier: MIT
 */

#include "app/server_session_controller.h"

#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "remote/backup_archive.h"
#include "remote/shell_path.h"
#include "remote/dialog_owner.h"
#include "remote/diagnostics.h"
#include "remote/invitation_xml.h"
#include "remote/remote_file_browser.h"
#include "remote/session_ui_text.h"
#include "remote/task_audit.h"
#include "remote/task_protocol.h"
#include "remote/trusted_device_store.h"

namespace
{
constexpr unsigned long DEFAULT_CONTROL_LEASE_SECONDS = 300;
constexpr unsigned long MAXIMUM_CONTROL_LEASE_SECONDS = 3600;
constexpr std::uint64_t KEY_EXCHANGE_REQUEST_ID = 1;
constexpr std::size_t MAXIMUM_RECORDED_TASK_IDS = 4096U;

std::wstring RdpFailure(const wchar_t *operation, HRESULT result)
{
	std::wostringstream message;
	message << L"[RDP Failed] " << operation << L"; HRESULT=0x"
		<< std::uppercase << std::hex << std::setw(8) << std::setfill(L'0')
		<< static_cast<std::uint32_t>(result);
	return message.str();
}

HRESULT RejectTaskRequest(
	remote::RDSRelayConnection *connection,
	remote::RDSRelayMessageType replyType,
	const remote::RDSRelaySessionId &sessionId,
	std::uint64_t requestId,
	const wchar_t *reason,
	std::wstring *status)
{
	std::vector<std::uint8_t> payload;
	if (remote::EncodeTaskText(reason, &payload) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return E_UNEXPECTED;
	const int result = connection->sendTaskMessage(replyType, requestId, sessionId, payload);
	*status = std::wstring(L"Task rejected: ") + reason + L".";
	return result == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(result);
}

bool IsKeyExchangeMessage(remote::RDSRelayMessageType messageType)
{
	return messageType == remote::RDSRelayMessageType::KeyCommitRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyRevealRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyConfirmationRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyRejectRelayMessageType;
}

std::chrono::seconds ControlLeaseDuration()
{
	std::array<wchar_t, 16> value = {};
	const DWORD length = GetEnvironmentVariableW(
		L"RDS_CONTROL_LEASE_SECONDS",
		value.data(),
		static_cast<DWORD>(value.size()));
	if (length == 0 || length >= value.size())
		return std::chrono::seconds(DEFAULT_CONTROL_LEASE_SECONDS);

	wchar_t *end = nullptr;
	const unsigned long seconds = std::wcstoul(value.data(), &end, 10);
	if (end == value.data() || *end != L'\0' || seconds == 0
		|| seconds > MAXIMUM_CONTROL_LEASE_SECONDS)
		return std::chrono::seconds(DEFAULT_CONTROL_LEASE_SECONDS);
	return std::chrono::seconds(seconds);
}

bool WideToInvitation(
	const std::wstring &connectionString,
	std::vector<std::uint8_t> *invitation)
{
	if (invitation == nullptr || connectionString.empty()
		|| connectionString.size()
			> static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return false;

	const int requiredSize = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		connectionString.data(),
		static_cast<int>(connectionString.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (requiredSize <= 0)
		return false;

	invitation->resize(static_cast<std::size_t>(requiredSize));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		connectionString.data(),
		static_cast<int>(connectionString.size()),
		reinterpret_cast<char *>(invitation->data()),
		requiredSize,
		nullptr,
		nullptr) == requiredSize;
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
	value->clear();
}

void ClearSensitiveBytes(std::vector<std::uint8_t> *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size());
	value->clear();
}

std::wstring ParticipantName(const remote::RDSRelaySessionId &sessionId)
{
	std::wostringstream name;
	name << L"Viewer-" << std::hex << std::setfill(L'0');
	for (std::size_t index = 0; index < 4; ++index)
		name << std::setw(2) << static_cast<unsigned int>(sessionId[index]);
	return name.str();
}

std::wstring KcpStateStatus(
	const std::wstring &participantName,
	const remote::RDSKcpUdpSessionMetrics &metrics)
{
	std::wostringstream status;
	status << participantName << L" ";
	switch (metrics.state)
	{
	case remote::RDSKcpUdpSessionState::StartingKcpUdpSessionState:
		status << L"[Data Binding] KCP worker started";
		break;
	case remote::RDSKcpUdpSessionState::BindingKcpUdpSessionState:
		status << L"[Data Binding] Authenticating the UDP route";
		break;
	case remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState:
		status << L"[KCP Active] Authenticated encrypted data path ready";
		break;
	case remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState:
		status << L"[KCP Failed] Data path stopped with error " << metrics.lastError;
		break;
	default:
		status << L"[KCP Stopped] Data path is inactive";
		break;
	}
	status << L"; key_epoch=" << metrics.kcp.transmitKeyEpoch << L"/" << metrics.kcp.receiveKeyEpoch
		<< L"; elapsed_ms=" << metrics.elapsedMilliseconds
		<< L", tx_packets=" << metrics.sentDatagrams
		<< L", rx_packets=" << metrics.receivedDatagrams
		<< L", rejected=" << metrics.rejectedDatagrams
		<< L", tx_bytes=" << metrics.sentBytes
		<< L", rx_bytes=" << metrics.receivedBytes
		<< L", rtt_ms=" << metrics.kcp.smoothedRttMilliseconds
		<< L", rto_ms=" << metrics.kcp.retransmissionTimeoutMilliseconds
		<< L", unacked_segments=" << metrics.kcp.pendingSendSegments
		<< L", timeout_retransmits=" << metrics.kcp.timeoutRetransmissions << L".";
	return status.str();
}

HRESULT SendTaskFailure(
	remote::RDSRelayConnection *connection,
	std::uint64_t requestId,
	const remote::RDSRelaySessionId &sessionId,
	const std::wstring &reason,
	std::wstring *status)
{
	if (connection == nullptr || status == nullptr)
		return E_INVALIDARG;
	std::vector<std::uint8_t> payload;
	if (remote::EncodeTaskText(reason, &payload)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const int sendResult = connection->sendTaskMessage(
		remote::RDSRelayMessageType::TaskErrorRelayMessageType,
		requestId,
		sessionId,
		payload);
	*status = reason;
	return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
}

bool ChooseAuthorizedRoot(HWND sessionHost, std::wstring *root)
{
	const auto instruction = remote::SessionUiText(GetModuleHandleW(nullptr), IDS_SESSION_FILE_READ_ROOT,
		L"Allow this session to read files and subfolders under the selected folder");
	BROWSEINFOW dialog = {};
	dialog.hwndOwner = remote::DialogOwner(sessionHost);
	dialog.lpszTitle = instruction.c_str();
	dialog.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
	dialog.lpfn = [](HWND picker, UINT message, LPARAM, LPARAM) -> int
	{
		if (message == BFFM_INITIALIZED && !SetForegroundWindow(picker))
			SetWindowPos(picker, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		return 0;
	};
	PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&dialog);
	if (item == nullptr)
		return false;
	std::wstring path;
	const bool selected = remote::FileSystemPathFromIdList(item, &path)
		&& remote::CanonicalRemoteRoot(path, root) && remote::HasSafePathComponents(*root, false);
	CoTaskMemFree(item);
	return selected;
}

}

namespace remote
{
RDSServerSessionController::RDSServerSessionController()
	: m_sessionHost(nullptr)
	, m_connection(nullptr)
	, m_deviceAccessBinding()
	, m_sharing()
	, m_participants()
	, m_pendingSecureSessions()
	, m_pendingTransports()
	, m_recoveringSessions()
	, m_controllerSessionId()
	, m_controlLeaseDuration(ControlLeaseDuration())
	, m_controlLeaseExpires()
	, m_commandRunner()
	, m_screenRecorder()
	, m_commandWorker()
	, m_commandCancelRequested(false)
	, m_commandCanReply(false)
	, m_commandMutex()
	, m_commandSessionId()
	, m_commandRequestId(0)
	, m_commandActive(false)
	, m_terminalRunner()
	, m_terminalWorker()
	, m_terminalCancelRequested(false)
	, m_terminalCanReply(false)
	, m_terminalMutex()
	, m_terminalSessionId()
	, m_terminalRequestId(0)
	, m_terminalActive(false)
	, m_seenTaskIds()
{
}

RDSServerSessionController::~RDSServerSessionController()
{
	stop();
	SecureZeroMemory(m_deviceAccessBinding.data(), m_deviceAccessBinding.size());
}

void RDSServerSessionController::setDeviceAccess(
	const RDSSha256Digest &binding,
	const std::wstring &)
{
	SecureZeroMemory(m_deviceAccessBinding.data(), m_deviceAccessBinding.size());
	m_deviceAccessBinding = binding;
	m_deviceAuthLockout.reset();
	m_deviceAccessPersistent = true;
	m_deviceAccessExpiresAt = {};
	m_temporaryAccessConsumed = false;
	m_didAuthenticateDeviceSession = false;
}

void RDSServerSessionController::setDeviceAccessPolicy(
	bool persistent, std::chrono::steady_clock::time_point expiresAt)
{
	m_deviceAccessPersistent = persistent;
	m_deviceAccessExpiresAt = persistent ? std::chrono::steady_clock::time_point{} : expiresAt;
	m_temporaryAccessConsumed = false;
}

void RDSServerSessionController::setRequireControlApproval(bool requireApproval)
{
	m_requireControlApproval = requireApproval;
	if (m_sharing.isOpen())
		sendHostDisplayStatus();
}

unsigned int RDSServerSessionController::authLockoutRemainingSeconds() const
{
	unsigned int remaining = 0;
	m_deviceAuthLockout.isLocked(std::chrono::steady_clock::now(), &remaining);
	return remaining;
}

bool RDSServerSessionController::hasAuthenticatedDeviceSession() const
{
	return m_didAuthenticateDeviceSession;
}

bool RDSServerSessionController::isTemporaryAccessConsumed() const
{
	return m_temporaryAccessConsumed;
}

bool RDSServerSessionController::canAcceptDeviceAccessNow(
	std::chrono::steady_clock::time_point now,
	std::wstring *reason,
	HRESULT *errorCode) const
{
	unsigned int remaining = 0;
	if (m_deviceAuthLockout.isLocked(now, &remaining))
	{
		if (reason != nullptr)
			*reason = L"验证码验证失败次数过多，已暂时锁定连接（剩余 " + std::to_wstring(remaining) + L" 秒）。";
		if (errorCode != nullptr)
			*errorCode = HRESULT_FROM_WIN32(ERROR_ACCOUNT_LOCKED_OUT);
		return false;
	}
	if (!m_deviceAccessPersistent && m_temporaryAccessConsumed)
	{
		if (reason != nullptr)
			*reason = L"本次临时验证码已使用，已拒绝本次连接。";
		if (errorCode != nullptr)
			*errorCode = E_ACCESSDENIED;
		return false;
	}
	if (!m_deviceAccessPersistent && m_deviceAccessExpiresAt != std::chrono::steady_clock::time_point{}
		&& now >= m_deviceAccessExpiresAt)
	{
		if (reason != nullptr)
			*reason = L"临时验证码已到期，已拒绝本次连接。";
		if (errorCode != nullptr)
			*errorCode = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		return false;
	}
	return true;
}

void RDSServerSessionController::rejectOtherPendingDeviceAccessSessions(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &acceptedSessionId)
{
	for (auto iterator = m_pendingSecureSessions.begin(); iterator != m_pendingSecureSessions.end();)
	{
		if (iterator->first != acceptedSessionId && iterator->second.deviceAccess)
		{
			if (connection != nullptr)
			{
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					KEY_EXCHANGE_REQUEST_ID,
					iterator->first,
					{});
				connection->closeSession(iterator->first);
			}
			iterator = m_pendingSecureSessions.erase(iterator);
		}
		else
		{
			++iterator;
		}
	}
}

HRESULT RDSServerSessionController::recordDeviceAuthFailureAndReject(
	RDSRelayConnection *connection,
	std::map<RDSRelaySessionId, RDSPendingSecureSession>::iterator pending,
	std::uint64_t requestId,
	std::chrono::steady_clock::time_point now,
	std::wstring *status)
{
	const RDSRelaySessionId sessionId = pending->first;
	if (!pending->second.authFailureRecorded)
	{
		pending->second.authFailureRecorded = true;
		m_deviceAuthLockout.recordFailure(now);
	}
	unsigned int remaining = 0;
	const bool locked = m_deviceAuthLockout.isLocked(now, &remaining);
	if (connection != nullptr)
	{
		connection->sendTaskMessage(
			RDSRelayMessageType::KeyRejectRelayMessageType,
			requestId,
			sessionId,
			{});
		connection->closeSession(sessionId);
	}
	m_pendingSecureSessions.erase(pending);
	if (status != nullptr)
	{
		*status = locked
			? L"验证码验证失败次数过多，已暂时锁定连接（剩余 " + std::to_wstring(remaining) + L" 秒）。"
			: L"远端验证码校验失败，已拒绝本次连接。";
	}
	return S_OK;
}

bool RDSServerSessionController::hasActiveSessions() const
{
	return !m_participants.empty() || !m_pendingSecureSessions.empty()
		|| !m_pendingTransports.empty() || !m_recoveringSessions.empty();
}

bool RDSServerSessionController::canRevokeControl() const
{
	return m_controllerSessionId != RDSRelaySessionId{};
}

std::size_t RDSServerSessionController::activeParticipantCount() const
{
	return m_participants.size();
}

RDSConnectionCounters RDSServerSessionController::kcpCounters() const
{
	const auto controller = m_participants.find(m_controllerSessionId);
	if (controller != m_participants.end() && controller->second.kcpSession)
		return controller->second.kcpSession->connectionCounters();
	for (const auto &participant : m_participants)
	{
		if (participant.second.kcpSession)
			return participant.second.kcpSession->connectionCounters();
	}
	return {};
}

HRESULT RDSServerSessionController::initialize(HWND sessionHost)
{
	if (sessionHost == nullptr)
		return E_INVALIDARG;
	m_sessionHost = sessionHost;
	m_audioWakeWindow = GetParent(sessionHost);
	return S_OK;
}

HRESULT RDSServerSessionController::ensureSharingOpen(
	bool directRequested,
	bool preferLegacyColorDepth)
{
	m_sharingIdleCloseDeadline = {};
	const bool wasOpen = m_sharing.isOpen();
	HRESULT result = m_sharing.init();
	if (SUCCEEDED(result) && directRequested)
	{
		result = m_sharing.checkTransportStreamSupport();
		if (result == E_NOINTERFACE)
			return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
	}
	if (SUCCEEDED(result) && !wasOpen)
	{
		result = m_sharing.open(preferLegacyColorDepth);
		if (SUCCEEDED(result))
		{
			const auto hostStatus = m_sharing.buildHostDisplayStatus();
			if (!hostStatus.pacingSupported)
			{
				wchar_t detail[96] = {};
				swprintf_s(
					detail,
					L"unsupported-hr=0x%08lX-depth=%ld-modern=%d",
					static_cast<unsigned long>(m_sharing.lastCapturePacingResult()),
					hostStatus.colorDepth,
					hostStatus.modernCapture ? 1 : 0);
				(void)AppendTaskAuditRecord(
					L"server",
					L"capture-pacing-probe",
					RDSRelaySessionId{},
					0,
					detail);
			}
			m_sharing.enableWhiteboard([this](long sender, const RDSWhiteboardMessage &message)
			{
				receiveWhiteboard(sender, message);
			});
			m_sharing.enableDisplayOptions([this](long sender, RDSDisplayOptionOperation operation)
			{
				receiveDisplayOption(sender, operation);
			}, [this](long sender, RDSRdpBatchMessage request)
			{
				receiveRdpBatch(sender, std::move(request));
			}, [this](long sender, RDSDisplayTelemetryMessage telemetry)
			{
				receiveDisplayTelemetry(sender, std::move(telemetry));
			});
			const HRESULT audioHr = m_sharing.enableAudio([this](long sender, const RDSAudioChannelMessage &message)
			{
				receiveAudio(sender, message);
			});
			if (!hostStatus.modernCapture)
			{
				wchar_t detail[256] = {};
				swprintf_s(
					detail,
					L"depth=%ld-audio=0x%08lX-trace=%ls",
					hostStatus.colorDepth,
					static_cast<unsigned long>(audioHr),
					m_sharing.legacyOpenAudit().c_str());
				(void)AppendTaskAuditRecord(
					L"server",
					L"legacy-open-probe",
					RDSRelaySessionId{},
					0,
					detail);
			}
		}
		else if (!m_sharing.legacyOpenAudit().empty())
		{
			wchar_t detail[256] = {};
			swprintf_s(
				detail,
				L"hr=0x%08lX-trace=%ls",
				static_cast<unsigned long>(result),
				m_sharing.legacyOpenAudit().c_str());
			(void)AppendTaskAuditRecord(
				L"server",
				L"legacy-open-failed",
				RDSRelaySessionId{},
				0,
				detail);
		}
	}
	return result;
}

void RDSServerSessionController::sendHostDisplayStatus()
{
	if (!m_sharing.isOpen())
		return;
	(void)m_sharing.sendDisplayTelemetry(m_sharing.buildHostDisplayStatus());
	RDSDisplayTelemetryMessage policy;
	policy.operation = RDSDisplayTelemetryOperation::ControlPolicyDisplayTelemetry;
	policy.requireControlApproval = m_requireControlApproval;
	policy.controlOccupied = m_controllerSessionId != RDSRelaySessionId{};
	(void)m_sharing.sendDisplayTelemetry(policy);
}

void RDSServerSessionController::receiveAudio(long sender, const RDSAudioChannelMessage &message)
{
	if (sender <= CONST_ATTENDEE_ID_HOST || !m_sharing.isOpen())
		return;
	if (message.kind == RDSAudioChannelMessageKind::EnableAudio)
	{
		m_audioAttendees[sender] = RDSAudioAttendeeState{};
		if (!m_audioCapturer.isRunning())
		{
			m_audioWakePosted.store(false, std::memory_order_release);
			const HWND wakeTarget = m_audioWakeWindow;
			std::wstring errorCode;
			const bool started = m_audioCapturer.start(
				[this, wakeTarget]()
				{
					if (wakeTarget != nullptr && !m_audioWakePosted.exchange(true, std::memory_order_acq_rel))
						(void)PostMessageW(wakeTarget, REMOTE_AUDIO_DRAIN_MESSAGE, 0, 0);
				},
				&errorCode);
			if (!started)
			{
				const std::wstring code = errorCode.empty() ? L"initfail" : errorCode;
				m_audioAttendees.erase(sender);
				(void)AppendTaskAuditRecord(
					L"server", L"audio-enable-failed", RDSRelaySessionId{}, 0, code);
				(void)m_sharing.sendAudioControl(
					sender,
					RDSAudioChannelMessageKind::StateError,
					code);
				return;
			}
			(void)AppendTaskAuditRecord(
				L"server", L"audio-enable-ok", RDSRelaySessionId{}, 0, L"24k-stereo-ima");
		}
		applyLegacyQueueTargets();
		(void)m_sharing.sendAudioControl(sender, RDSAudioChannelMessageKind::StateStarted);
		return;
	}
	if (message.kind == RDSAudioChannelMessageKind::DisableAudio)
	{
		m_audioAttendees.erase(sender);
		(void)m_sharing.sendAudioControl(sender, RDSAudioChannelMessageKind::StateStopped);
		if (m_audioAttendees.empty())
			stopRemoteAudioCapture();
	}
}

void RDSServerSessionController::stopRemoteAudioCapture()
{
	const bool hadAttendees = !m_audioAttendees.empty();
	m_audioAttendees.clear();
	m_pendingAudioPacket.clear();
	m_pendingAudioPacketAt = {};
	m_audioCapturer.stop();
	m_audioWakePosted.store(false, std::memory_order_release);
	if (hadAttendees)
		applyLegacyQueueTargets();
}

void RDSServerSessionController::drainPendingAudio()
{
	constexpr std::size_t MAX_AUDIO_PACKETS_PER_DRAIN = 8U;
	constexpr unsigned int MAX_FATAL_AUDIO_FAILURES = 6U;
	constexpr auto MAX_TRANSIENT_AUDIO_FAILURE_DURATION = std::chrono::seconds(15);
	constexpr auto MAX_PENDING_AUDIO_PACKET_AGE = std::chrono::milliseconds(450);

	m_audioWakePosted.store(false, std::memory_order_release);
	if (m_audioAttendees.empty())
	{
		m_pendingAudioPacket.clear();
		m_pendingAudioPacketAt = {};
		if (m_audioCapturer.isRunning())
			m_audioCapturer.stop();
		return;
	}
	if (!m_sharing.isOpen() || !m_sharing.isAudioChannelOpen())
	{
		stopRemoteAudioCapture();
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (!m_pendingAudioPacket.empty() && m_pendingAudioPacketAt != std::chrono::steady_clock::time_point{}
		&& (now - m_pendingAudioPacketAt) > MAX_PENDING_AUDIO_PACKET_AGE)
	{
		// Drop stale head-of-line packet after severe video congestion so audio resumes live.
		m_pendingAudioPacket.clear();
		m_pendingAudioPacketAt = {};
	}
	auto isPermanentAudioError = [](HRESULT hr) -> bool
	{
		return hr == CO_E_NOTINITIALIZED
			|| hr == E_INVALIDARG
			|| hr == E_ACCESSDENIED
			|| hr == OLE_E_BLANK
			|| hr == RPC_E_DISCONNECTED;
	};
	std::vector<std::uint8_t> packet;
	std::size_t sentPackets = 0U;
	bool hitBatchLimit = false;
	while (true)
	{
		if (sentPackets >= MAX_AUDIO_PACKETS_PER_DRAIN)
		{
			hitBatchLimit = true;
			break;
		}
		if (!m_pendingAudioPacket.empty())
		{
			packet = std::move(m_pendingAudioPacket);
			m_pendingAudioPacket.clear();
		}
		else if (!m_audioCapturer.popPacket(&packet))
		{
			m_pendingAudioPacketAt = {};
			break;
		}
		else
		{
			m_pendingAudioPacketAt = now;
		}
		bool congested = false;
		for (auto it = m_audioAttendees.begin(); it != m_audioAttendees.end();)
		{
			const HRESULT hr = m_sharing.sendAudioData(it->first, packet.data(), packet.size());
			if (SUCCEEDED(hr))
			{
				it->second.failingSince = {};
				it->second.fatalFailures = 0U;
				++it;
			}
			else if (hr == E_PENDING)
			{
				congested = true;
				++it;
			}
			else if (!isPermanentAudioError(hr))
			{
				// On Win7 RdpEncom.dll, full virtual-channel queues during video bursts may return
				// transient E_FAIL/buffer errors. Back off immediately for this tick instead of
				// burning retries in a tight loop and killing the audio stream.
				if (it->second.failingSince == std::chrono::steady_clock::time_point{})
					it->second.failingSince = now;
				if ((now - it->second.failingSince) >= MAX_TRANSIENT_AUDIO_FAILURE_DURATION)
				{
					wchar_t detail[64] = {};
					swprintf_s(detail, L"hr=0x%08lX-timeout=15s", static_cast<unsigned long>(hr));
					(void)AppendTaskAuditRecord(
						L"server", L"audio-send-drop", RDSRelaySessionId{}, 0, detail);
					(void)m_sharing.sendAudioControl(
						it->first, RDSAudioChannelMessageKind::StateError, L"sendfail");
					it = m_audioAttendees.erase(it);
				}
				else
				{
					congested = true;
					++it;
				}
			}
			else
			{
				++it->second.fatalFailures;
				if (it->second.fatalFailures >= MAX_FATAL_AUDIO_FAILURES)
				{
					wchar_t detail[64] = {};
					swprintf_s(detail, L"hr=0x%08lX-fatal=%u",
						static_cast<unsigned long>(hr), it->second.fatalFailures);
					(void)AppendTaskAuditRecord(
						L"server", L"audio-send-drop", RDSRelaySessionId{}, 0, detail);
					(void)m_sharing.sendAudioControl(
						it->first, RDSAudioChannelMessageKind::StateError, L"sendfail");
					it = m_audioAttendees.erase(it);
				}
				else
				{
					congested = true;
					++it;
				}
			}
		}
		if (m_audioAttendees.empty())
		{
			stopRemoteAudioCapture();
			return;
		}
		if (congested)
		{
			m_pendingAudioPacket = std::move(packet);
			break;
		}
		m_pendingAudioPacketAt = {};
		++sentPackets;
	}
	if (hitBatchLimit && m_audioWakeWindow != nullptr
		&& !m_audioWakePosted.exchange(true, std::memory_order_acq_rel))
	{
		(void)PostMessageW(m_audioWakeWindow, REMOTE_AUDIO_DRAIN_MESSAGE, 0, 0);
	}
	if (!m_audioCapturer.isRunning())
	{
		const std::wstring code = m_audioCapturer.lastErrorCode();
		for (const auto &entry : m_audioAttendees)
		{
			(void)m_sharing.sendAudioControl(
				entry.first,
				RDSAudioChannelMessageKind::StateError,
				code.empty() ? L"nodevice" : code);
		}
		stopRemoteAudioCapture();
	}
}

namespace
{
std::uint64_t ComputeParticipantSendQueueMs(
	const remote::RDSKcpUdpSessionMetrics &metrics,
	std::size_t streamPendingBytes,
	std::uint64_t bridgeBlockedMs)
{
	std::uint64_t totalMs = metrics.estimatedSendQueueMilliseconds();
	if (streamPendingBytes > 0U)
	{
		const std::uint64_t bw = metrics.kcp.estimatedBandwidthBytesPerSecond > 0ULL
			? metrics.kcp.estimatedBandwidthBytesPerSecond
			: 256ULL * 1024ULL;
		totalMs += (static_cast<std::uint64_t>(streamPendingBytes) * 1000ULL + bw - 1ULL) / bw;
	}
	return (std::max)(totalMs, bridgeBlockedMs);
}
}

void RDSServerSessionController::applyLegacyQueueTargets()
{
	if (!m_sharing.isOpen())
		return;
	const auto hostStatus = m_sharing.buildHostDisplayStatus();
	const bool legacyBitmapPair = !hostStatus.modernCapture || m_sharing.isLegacyViewerMode();
	const RDSDisplayQualityMode active = m_sharing.displayQualityMode();
	std::uint64_t controllerQueueMs = 40ULL;
	if (!hostStatus.modernCapture)
	{
		if (hostStatus.pacingSupported)
		{
			// Windows 8/8.1 DXGI host with dynamic capture pacing.
			controllerQueueMs = active == RDSDisplayQualityMode::Fast
				? 32ULL : (active == RDSDisplayQualityMode::Balanced ? 42ULL : 60ULL);
		}
		else
		{
			// Windows 7 mirror-driver host without capture pacing: keep tight 24 ms backpressure
			// so rdpencom coalesces stale scroll regions instead of building multi-second queues.
			controllerQueueMs = active == RDSDisplayQualityMode::Fast
				? 24ULL : (active == RDSDisplayQualityMode::Balanced ? 42ULL : 65ULL);
		}
		if (!m_audioAttendees.empty())
			controllerQueueMs = (std::min<std::uint64_t>)(controllerQueueMs, 24ULL);
	}
	else if (legacyBitmapPair)
	{
		// Win10/11 host serving a legacy Win7 bitmap viewer (true pre-Open 16bpp + capture pacing):
		// give a 36 ms KCP unsent window so ~80-150 KB 16bpp frames drain smoothly without stalling
		// RDSRdpTransportStream on every frame, while staying tight when audio is active.
		controllerQueueMs = active == RDSDisplayQualityMode::Fast
			? 36ULL : (active == RDSDisplayQualityMode::Balanced ? 48ULL : 65ULL);
		if (!m_audioAttendees.empty())
			controllerQueueMs = (std::min<std::uint64_t>)(controllerQueueMs, 24ULL);
	}
	else
	{
		controllerQueueMs = active == RDSDisplayQualityMode::Fast
			? 24ULL : (active == RDSDisplayQualityMode::Balanced ? 32ULL : 40ULL);
	}
	const bool hasController = m_controllerSessionId != RDSRelaySessionId{};
	for (auto &entry : m_participants)
	{
		if (!entry.second.kcpSession)
			continue;
		const std::uint64_t targetQueueMs = (hasController && entry.first != m_controllerSessionId)
			? (std::max<std::uint64_t>)(controllerQueueMs, 50ULL)
			: controllerQueueMs;
		entry.second.kcpSession->setTargetUnsentQueueMilliseconds(targetQueueMs);
	}
}

void RDSServerSessionController::receiveDisplayTelemetry(long sender, RDSDisplayTelemetryMessage message)
{
	const auto participant = m_participants.find(m_displayOptionsSessionId);
	if (participant == m_participants.end() || !participant->second.readiness.isStreaming()
		|| !m_sharing.isDisplayOptionsAttendee(sender))
	{
		return;
	}
	if (message.operation == RDSDisplayTelemetryOperation::LatencyProbeDisplayTelemetry)
	{
		participant->second.lastClientChannelLagMs = message.clientLagMs;
		participant->second.lastClientLagAt = std::chrono::steady_clock::now();
		participant->second.lowQueueSince = {};
		RDSDisplayTelemetryMessage reply;
		reply.operation = RDSDisplayTelemetryOperation::LatencyReplyDisplayTelemetry;
		reply.sequence = message.sequence;
		if (participant->second.kcpSession)
		{
			const auto metrics = participant->second.kcpSession->metrics();
			const std::size_t streamPendingBytes = participant->second.stream
				? participant->second.stream->pendingWriteBytes() : 0U;
			const std::uint64_t bridgeBlockedMs = participant->second.bridge
				? (std::max)(
					participant->second.bridge->currentSendBlockedMilliseconds(),
					participant->second.bridge->currentWriteStalledMilliseconds())
				: 0ULL;
			reply.hostQueueMs = ComputeParticipantSendQueueMs(metrics, streamPendingBytes, bridgeBlockedMs);
			const std::uint64_t unsentBytes = static_cast<std::uint64_t>(metrics.pendingWriteBytes)
				+ static_cast<std::uint64_t>(streamPendingBytes)
				+ static_cast<std::uint64_t>((std::max)(0, metrics.kcp.queuedSendSegments))
					* KCP_MAXIMUM_DATAGRAM_SIZE;
			reply.hostPendingKb = (unsentBytes + 512ULL) / 1024ULL;
		}
		(void)m_sharing.sendDisplayTelemetry(reply);
		if (message.sequence == 1U || (message.sequence % 5U) == 0U)
			sendHostDisplayStatus();
	}
}

void RDSServerSessionController::syncLegacyViewerMode()
{
	if (!m_sharing.isOpen() || !m_sharing.buildHostDisplayStatus().modernCapture)
		return;
	bool anyKnown = false;
	bool anyLegacy = false;
	for (const auto &entry : m_participants)
	{
		if (entry.second.fileOnly || entry.second.terminalOnly || !entry.second.legacyViewer.has_value())
			continue;
		anyKnown = true;
		if (*entry.second.legacyViewer)
		{
			anyLegacy = true;
			break;
		}
	}
	if (!anyKnown || m_sharing.isLegacyViewerMode() == anyLegacy)
		return;
	m_sharing.setLegacyViewerMode(anyLegacy);
	applyLegacyQueueTargets();
	const RDSDisplayQualityMode active = m_sharing.displayQualityMode();
	m_sharing.sendDisplayOption(active == RDSDisplayQualityMode::Fast
		? RDSDisplayOptionOperation::QualityFastDisplayOption
		: (active == RDSDisplayQualityMode::Crisp
			? RDSDisplayOptionOperation::QualityCrispDisplayOption
			: RDSDisplayOptionOperation::QualityBalancedDisplayOption));
	sendHostDisplayStatus();
}

void RDSServerSessionController::receiveDisplayOption(long sender, RDSDisplayOptionOperation operation)
{
	const auto participant = m_participants.find(m_displayOptionsSessionId);
	if (participant == m_participants.end() || !participant->second.readiness.isStreaming()
		|| !m_sharing.isDisplayOptionsAttendee(sender))
	{
		return;
	}
	if (operation == RDSDisplayOptionOperation::ViewerLegacyDisplayOption
		|| operation == RDSDisplayOptionOperation::ViewerModernDisplayOption)
	{
		participant->second.legacyViewer = (operation == RDSDisplayOptionOperation::ViewerLegacyDisplayOption);
		syncLegacyViewerMode();
		return;
	}
	if (operation == RDSDisplayOptionOperation::CycleSharedDisplayOption)
	{
		std::wstring display;
		const HRESULT result = m_sharing.selectNextSharedDisplay(&display);
		RDSDisplayTelemetryMessage reply;
		reply.operation = RDSDisplayTelemetryOperation::SharedDisplayStatusDisplayTelemetry;
		reply.text = SUCCEEDED(result) && !display.empty()
			? display
			: L"切换共享显示器失败（请检查被控端多屏状态）";
		(void)m_sharing.sendDisplayTelemetry(reply);
		return;
	}
	if (operation == RDSDisplayOptionOperation::HideWallpaperDisplayOption
		|| operation == RDSDisplayOptionOperation::RestoreWallpaperDisplayOption)
	{
		const bool hide = operation == RDSDisplayOptionOperation::HideWallpaperDisplayOption;
		const HRESULT result = m_sharing.setWallpaperHidden(hide);
		m_sharing.sendDisplayOption(SUCCEEDED(result)
			? (m_sharing.isWallpaperHidden()
				? RDSDisplayOptionOperation::HideWallpaperDisplayOption
				: RDSDisplayOptionOperation::RestoreWallpaperDisplayOption)
			: RDSDisplayOptionOperation::WallpaperFailedDisplayOption);
		return;
	}
	if (operation == RDSDisplayOptionOperation::HideHostCursorDisplayOption
		|| operation == RDSDisplayOptionOperation::ShowHostCursorDisplayOption)
	{
		// Only the active interactive controller (when not paused for local host confirmation)
		// may request hiding the captured cursor.
		const bool allowHide = operation == RDSDisplayOptionOperation::HideHostCursorDisplayOption
			&& m_controllerSessionId == m_displayOptionsSessionId
			&& !m_remoteInputPaused;
		const HRESULT result = m_sharing.setHostCursorHidden(allowHide);
		m_sharing.sendDisplayOption((SUCCEEDED(result) && m_sharing.isHostCursorHidden())
			? RDSDisplayOptionOperation::HideHostCursorDisplayOption
			: RDSDisplayOptionOperation::ShowHostCursorDisplayOption);
		m_sharing.syncHostCursorShape();
		return;
	}
	if (operation == RDSDisplayOptionOperation::QualityFastDisplayOption
		|| operation == RDSDisplayOptionOperation::QualityBalancedDisplayOption
		|| operation == RDSDisplayOptionOperation::QualityCrispDisplayOption)
	{
		const RDSDisplayQualityMode mode =
			operation == RDSDisplayOptionOperation::QualityFastDisplayOption
			? RDSDisplayQualityMode::Fast
			: (operation == RDSDisplayOptionOperation::QualityCrispDisplayOption
				? RDSDisplayQualityMode::Crisp
				: RDSDisplayQualityMode::Balanced);
		(void)m_sharing.setDisplayQualityMode(mode);
		const RDSDisplayQualityMode active = m_sharing.displayQualityMode();
		applyLegacyQueueTargets();
		m_sharing.sendDisplayOption(active == RDSDisplayQualityMode::Fast
			? RDSDisplayOptionOperation::QualityFastDisplayOption
			: (active == RDSDisplayQualityMode::Crisp
				? RDSDisplayOptionOperation::QualityCrispDisplayOption
				: RDSDisplayOptionOperation::QualityBalancedDisplayOption));
		sendHostDisplayStatus();
	}
}

void RDSServerSessionController::receiveRdpBatch(long sender, RDSRdpBatchMessage request)
{
	if (!m_pendingRdpBatch && m_sharing.isDisplayOptionsAttendee(sender)
		&& request.operation == RDSRdpBatchOperation::SubmitRdpBatchOperation
		&& canSubmitRdpBatch(m_controllerSessionId, request.controlGeneration))
	{
		// Defer the local approval dialog until the RDP COM event has returned.
		m_pendingRdpBatch = RDSPendingRdpBatch{m_controllerSessionId, std::move(request)};
	}
}

bool RDSServerSessionController::canSubmitRdpBatch(
	const RDSRelaySessionId &sessionId, std::uint64_t controlGeneration) const
{
	const auto participant = m_participants.find(sessionId);
	return controlGeneration != 0 && controlGeneration == m_controlGeneration
		&& sessionId == m_controllerSessionId && participant != m_participants.end()
		&& !participant->second.fileOnly && participant->second.readiness.isStreaming()
		&& (m_controlLeaseExpires == std::chrono::steady_clock::time_point{}
			|| std::chrono::steady_clock::now() < m_controlLeaseExpires);
}

void RDSServerSessionController::discardPendingRdpBatch()
{
	if (m_executionApproval != nullptr && m_executionApproval->controlGeneration != 0)
		cancelExecutionApproval();
	if (!m_pendingRdpBatch)
		return;
	const auto sessionId = m_pendingRdpBatch->sessionId;
	const auto requestId = m_pendingRdpBatch->request.requestId;
	m_pendingRdpBatch.reset();
	if (m_connection != nullptr && m_participants.find(sessionId) != m_participants.end())
	{
		std::wstring status;
		RejectTaskRequest(m_connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, L"Desktop control ended before batch approval.", &status);
	}
}

void RDSServerSessionController::receiveWhiteboard(long sender, const RDSWhiteboardMessage &message)
{
	const auto participant = m_participants.find(m_controllerSessionId);
	if (participant == m_participants.end() || !participant->second.readiness.isStreaming()
		|| !m_sharing.isWhiteboardAttendee(sender))
	{
		return;
	}
	if (message.operation != RDSWhiteboardOperation::OpenWhiteboardOperation && m_whiteboardSessionId != m_controllerSessionId)
		return;
	switch (message.operation)
	{
	case RDSWhiteboardOperation::OpenWhiteboardOperation:
		if (SUCCEEDED(m_sharing.getSharedDesktopRect(&m_whiteboardBounds)) && !IsRectEmpty(&m_whiteboardBounds)
			&& m_whiteboard.open(nullptr, nullptr, {}))
		{
			m_whiteboard.clear();
			m_whiteboard.place(m_whiteboardBounds, true);
			m_whiteboardSessionId = m_controllerSessionId;
			if (FAILED(m_sharing.sendWhiteboard({RDSWhiteboardOperation::OpenWhiteboardOperation, {}})))
				m_whiteboard.close();
		}
		break;
	case RDSWhiteboardOperation::AppendWhiteboardOperation:
		m_whiteboard.append(message.segments);
		break;
	case RDSWhiteboardOperation::ClearWhiteboardOperation:
		m_whiteboard.clear();
		break;
	case RDSWhiteboardOperation::CloseWhiteboardOperation:
		m_whiteboard.close();
		break;
	}
}

void RDSServerSessionController::updateWhiteboard()
{
	if (!m_whiteboard.isOpen())
		return;
	RECT bounds{};
	if (m_controllerSessionId != m_whiteboardSessionId || FAILED(m_sharing.getSharedDesktopRect(&bounds))
		|| !EqualRect(&bounds, &m_whiteboardBounds))
	{
		if (m_controllerSessionId == m_whiteboardSessionId)
			m_sharing.sendWhiteboard({RDSWhiteboardOperation::CloseWhiteboardOperation, {}});
		m_whiteboard.close();
	}
}

HRESULT RDSServerSessionController::onPaired(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	RDSRdpBackend backend)
{
	if (connection == nullptr || sessionId == RDSRelaySessionId())
		return E_INVALIDARG;
	if (m_connection != nullptr && m_connection != connection)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_participants.find(sessionId) != m_participants.end())
		return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
	if (m_pendingTransports.find(sessionId) != m_pendingTransports.end())
		return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
	m_connection = connection;
	if (backend == RDSRdpBackend::FilesOnlyRdpBackend)
	{
		if (m_deviceAccessBinding == RDSSha256Digest{} || m_pendingSecureSessions.count(sessionId) != 0)
		{
			connection->closeSession(sessionId);
			return E_ACCESSDENIED;
		}
		RDSPendingSecureSession fileSession;
		fileSession.fileOnly = true;
		fileSession.expires = std::chrono::steady_clock::now() + std::chrono::seconds(TRANSPORT_READY_TIMEOUT_SECONDS);
		fileSession.keyExchange = std::make_unique<RDSKeyExchange>();
		auto inserted = m_pendingSecureSessions.emplace(sessionId, std::move(fileSession));
		const HRESULT result = beginKeyExchange(connection, sessionId, &inserted.first->second);
		if (FAILED(result))
		{
			m_pendingSecureSessions.erase(inserted.first);
			connection->closeSession(sessionId);
		}
		return result;
	}
	const bool loopback = backend == RDSRdpBackend::LoopbackRdpBackend;
	const auto pending = m_pendingSecureSessions.find(sessionId);
	if (pending != m_pendingSecureSessions.end())
	{
		pending->second.loopback = loopback;
		const HRESULT result = beginKeyExchange(connection, sessionId, &pending->second);
		if (FAILED(result))
		{
			m_pendingSecureSessions.erase(pending);
			connection->closeSession(sessionId);
		}
		return result;
	}
	if (m_deviceAccessBinding != RDSSha256Digest{})
	{
		connection->closeSession(sessionId);
		return E_ACCESSDENIED;
	}
	RDSTransportReadiness readiness;
	if (!readiness.initTls(sessionId, RDSDataEndpointRole::ServerDataEndpointRole))
		return E_INVALIDARG;
	const wchar_t *operation = nullptr;
	const HRESULT result = openParticipant(connection, sessionId, nullptr, readiness, loopback, &operation);
	if (FAILED(result))
		connection->closeSession(sessionId);
	return result;
}

HRESULT RDSServerSessionController::openParticipant(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	std::unique_ptr<RDSKcpUdpSession> kcpSession,
	const RDSTransportReadiness &readiness,
	bool loopback,
	const wchar_t **operation)
{
	*operation = L"Validate RDP transport";
	if (connection == nullptr || sessionId == RDSRelaySessionId())
		return E_INVALIDARG;
	if (m_participants.find(sessionId) != m_participants.end())
		return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
	if (kcpSession && kcpSession->state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
		return HRESULT_FROM_WIN32(ERROR_NOT_READY);

	bool hasOtherDesktopParticipant = false;
	for (const auto &entry : m_participants)
	{
		if (!entry.second.fileOnly && !entry.second.terminalOnly)
		{
			hasOtherDesktopParticipant = true;
			break;
		}
	}

	HRESULT result = E_FAIL;
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		if (!hasOtherDesktopParticipant && m_sharing.isOpen() && !m_screenRecorder.isRecording())
		{
			const auto existingStatus = m_sharing.buildHostDisplayStatus();
			// Win10/11 RDPSession locks its legacy bitmap color depth at Open(): recycle an idle
			// sharing session if its pre-Open depth does not match the incoming backend (loopback
			// Win7/8 clients need pre-Open 16bpp, while Direct COM Win10/11 clients open at 32bpp).
			if (existingStatus.modernCapture && (loopback != (existingStatus.colorDepth <= 16)))
			{
				stopRemoteAudioCapture();
				m_sharingIdleCloseDeadline = {};
				m_sharing.close();
			}
		}
		const bool reusedWarmSharing = m_sharing.isOpen() && !hasOtherDesktopParticipant;
		*operation = L"Open Windows RDP Sharing";
		result = ensureSharingOpen(!loopback, loopback);
		if (FAILED(result))
		{
			if (attempt == 0 && reusedWarmSharing && !m_screenRecorder.isRecording()
				&& !IsMissingRdpComponent(result)
				&& !(!loopback && result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)))
			{
				stopRemoteAudioCapture();
				m_sharingIdleCloseDeadline = {};
				m_sharing.close();
				continue;
			}
			if (kcpSession)
				kcpSession->stop();
			if (!hasOtherDesktopParticipant && m_pendingTransports.empty()
				&& m_recoveringSessions.empty() && !m_screenRecorder.isRecording())
			{
				stopRemoteAudioCapture();
				m_sharingIdleCloseDeadline = {};
				m_sharing.close();
			}
			return result;
		}
		m_connection = connection;

		RDSServerParticipant participant;
		participant.fileApprovalPending = false;
		participant.readiness = readiness;
		*operation = L"Start RDP Viewer negotiation";
		if (!participant.readiness.beginViewerStartup())
		{
			if (kcpSession)
				kcpSession->stop();
			if (!hasOtherDesktopParticipant && m_pendingTransports.empty()
				&& m_recoveringSessions.empty() && !m_screenRecorder.isRecording())
			{
				stopRemoteAudioCapture();
				m_sharingIdleCloseDeadline = {};
				m_sharing.close();
			}
			return HRESULT_FROM_WIN32(ERROR_NOT_READY);
		}
		std::wstring connectionString;
		std::vector<std::uint8_t> invitation;
		const std::wstring participantName = ParticipantName(sessionId);
		*operation = L"Create Windows RDP invitation";
		result = m_sharing.createInvitation(participantName, &connectionString);
		if (FAILED(result) && m_sharing.isAudioChannelOpen()
			&& !m_sharing.buildHostDisplayStatus().modernCapture)
		{
			m_sharing.disableAudio();
			result = m_sharing.createInvitation(participantName, &connectionString);
		}
		std::uint16_t localPort = 0;
		std::wstring localAddress;
		if (SUCCEEDED(result) && loopback)
		{
			*operation = L"Read Windows RDP invitation TCP endpoint";
			result = GetInvitationTcpEndpoint(connectionString, &localAddress, &localPort);
		}
		if (SUCCEEDED(result) && !WideToInvitation(connectionString, &invitation))
		{
			*operation = L"Encode RDP invitation";
			result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		ClearSensitiveString(&connectionString);
		participant.name = participantName;
		participant.controlPending = false;
		participant.authorizedFileRoot.clear();
		participant.fileTasks = std::make_shared<RDSFileTaskController>(L"server", true);
		participant.kcpSession = std::move(kcpSession);
		participant.reportedKcpState = RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
		if (participant.kcpSession)
		{
			participant.stream = Microsoft::WRL::Make<RDSRdpTransportStream>(
				participant.kcpSession.get());
		}
		else
		{
			participant.stream = Microsoft::WRL::Make<RDSRdpTransportStream>(
				connection,
				sessionId);
		}
		if (SUCCEEDED(result))
		{
			participant.fileTasks->initialize(GetParent(m_sessionHost), connection, sessionId);
			participant.fileTasks->setLocalApproval([this](const std::function<HRESULT()> &action)
			{
				return withRemoteInputPaused(action);
			});
			participant.fileTasks->setManagedDestination([this, sessionId](std::uint64_t, const RDSFileOffer &offer,
				std::wstring *destination)
			{
				return approveManagedDestination(sessionId, offer, destination);
			});
			participant.fileTasks->setReceiveFolderCallback([this, sessionId](const std::wstring &folderDisplayName)
			{
				if (m_displayOptionsSessionId == sessionId && !folderDisplayName.empty())
				{
					RDSDisplayTelemetryMessage message;
					message.operation = RDSDisplayTelemetryOperation::ReceiveFolderDisplayTelemetry;
					message.text = folderDisplayName;
					(void)m_sharing.sendDisplayTelemetry(message);
				}
			});
		}
		if (SUCCEEDED(result) && !participant.stream)
		{
			*operation = L"Allocate RDP transport stream";
			result = E_OUTOFMEMORY;
		}
		if (SUCCEEDED(result))
		{
			if (loopback)
			{
				*operation = L"Start local RDP bridge";
				participant.bridge = std::make_unique<RDSLoopbackBridge>();
				result = participant.bridge->connect(participant.stream.Get(), localAddress, localPort);
			}
			else
			{
				*operation = L"Start direct RDP transport";
				result = m_sharing.connectUsingTransportStream(
					participant.stream.Get(), participant.name, participant.name);
			}
		}
		bool relaySendFailed = false;
		if (SUCCEEDED(result))
		{
			*operation = L"Send RDP invitation to the relay";
			const int sendResult = connection->sendInvitation(sessionId, invitation);
			if (sendResult != ERROR_SUCCESS)
			{
				relaySendFailed = true;
				result = HRESULT_FROM_WIN32(sendResult);
			}
		}
		ClearSensitiveBytes(&invitation);
		if (SUCCEEDED(result))
		{
			m_participants.emplace(sessionId, std::move(participant));
			applyLegacyQueueTargets();
			return S_OK;
		}
		if (participant.bridge)
			participant.bridge->stop();
		if (participant.fileTasks)
			participant.fileTasks->stop();
		if (participant.stream)
			participant.stream->shutdown();
		// If a cached warm Win7/8 sharing session is wedged, recycle it once before failing the reconnect.
		if (attempt == 0 && reusedWarmSharing && !relaySendFailed && !m_screenRecorder.isRecording()
			&& !IsMissingRdpComponent(result)
			&& !(!loopback && result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
			&& (!participant.kcpSession
				|| participant.kcpSession->state() == RDSKcpUdpSessionState::ActiveKcpUdpSessionState))
		{
			kcpSession = std::move(participant.kcpSession);
			stopRemoteAudioCapture();
			m_sharingIdleCloseDeadline = {};
			m_sharing.close();
			continue;
		}
		if (participant.kcpSession)
			participant.kcpSession->stop();
		if (!hasOtherDesktopParticipant && m_pendingTransports.empty()
			&& m_recoveringSessions.empty() && !m_screenRecorder.isRecording())
		{
			stopRemoteAudioCapture();
			m_sharingIdleCloseDeadline = {};
			m_sharing.close();
		}
		return result;
	}
	return result;
}

HRESULT RDSServerSessionController::onDataOffer(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer)
{
	if (connection == nullptr || sessionId == RDSRelaySessionId()
		|| offer.role != RDSDataEndpointRole::ServerDataEndpointRole)
		return E_INVALIDARG;
	RDSPendingSecureSession pending;
	pending.offer = offer;
	pending.expires = std::chrono::steady_clock::now() + std::chrono::seconds(
		m_deviceAccessBinding != RDSSha256Digest{} ? TRANSPORT_READY_TIMEOUT_SECONDS : 180U);
	pending.keyExchange = std::make_unique<RDSKeyExchange>();
	if (!pending.keyExchange)
		return E_OUTOFMEMORY;
	m_pendingSecureSessions[sessionId] = std::move(pending);
	return S_OK;
}

HRESULT RDSServerSessionController::beginKeyExchange(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	RDSPendingSecureSession *pendingSession)
{
	if (connection == nullptr || pendingSession == nullptr
		|| !pendingSession->keyExchange)
		return E_INVALIDARG;
	std::vector<std::uint8_t> commitMessage;
	pendingSession->deviceAccess = m_deviceAccessBinding != RDSSha256Digest{};
	if (pendingSession->deviceAccess)
	{
		HRESULT rejectionError = S_OK;
		if (!canAcceptDeviceAccessNow(std::chrono::steady_clock::now(), nullptr, &rejectionError))
		{
			connection->sendTaskMessage(
				RDSRelayMessageType::KeyRejectRelayMessageType,
				KEY_EXCHANGE_REQUEST_ID,
				sessionId,
				{});
			// Callers own erasing the pending-session iterator and closing the Relay session.
			return rejectionError;
		}
	}
	RDSKeyExchangeResult result;
	if (pendingSession->fileOnly)
		result = pendingSession->keyExchange->initializeFileSession(sessionId, RDSDataEndpointRole::ServerDataEndpointRole,
			m_deviceAccessBinding, &commitMessage);
	else if (pendingSession->deviceAccess)
		result = pendingSession->keyExchange->initializeWithAccessBinding(
			sessionId, pendingSession->offer, 1, m_deviceAccessBinding, &commitMessage);
	else
		result = pendingSession->keyExchange->initialize(sessionId, pendingSession->offer, 1, &commitMessage);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const int sendResult = connection->sendTaskMessage(
		RDSRelayMessageType::KeyCommitRelayMessageType,
		KEY_EXCHANGE_REQUEST_ID,
		sessionId,
		commitMessage);
	return sendResult == ERROR_SUCCESS ? S_FALSE : HRESULT_FROM_WIN32(sendResult);
}

HRESULT RDSServerSessionController::handleKeyExchangeMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload,
	std::wstring *status)
{
	if (connection == nullptr || status == nullptr)
		return E_INVALIDARG;
	const auto pending = m_pendingSecureSessions.find(sessionId);
	if (pending == m_pendingSecureSessions.end() || !pending->second.keyExchange)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	const bool deviceAccess = pending->second.deviceAccess;
	if (deviceAccess && requestId != KEY_EXCHANGE_REQUEST_ID)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	if (messageType == RDSRelayMessageType::KeyRejectRelayMessageType)
	{
		m_pendingSecureSessions.erase(pending);
		if (deviceAccess)
			connection->closeSession(sessionId);
		*status = L"The peer rejected end-to-end key verification.";
		return S_OK;
	}

	RDSKeyExchange &exchange = *pending->second.keyExchange;
	std::vector<std::uint8_t> response;
	if (messageType == RDSRelayMessageType::KeyCommitRelayMessageType)
	{
		const RDSKeyExchangeResult commitResult = exchange.receiveCommit(payload, &response);
		if (commitResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			if (commitResult == RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult)
			{
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					requestId,
					sessionId,
					{});
				connection->closeSession(sessionId);
				m_pendingSecureSessions.erase(pending);
				*status = L"对方客户端版本过旧或不兼容，请将双方升级到最新版本。";
				return S_OK;
			}
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::KeyRevealRelayMessageType,
			requestId,
			sessionId,
			response);
		*status = L"Peer commitment verified; ephemeral public key revealed.";
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType == RDSRelayMessageType::KeyRevealRelayMessageType)
	{
		const auto now = std::chrono::steady_clock::now();
		if (deviceAccess)
		{
			std::wstring rejectionReason;
			HRESULT rejectionError = S_OK;
			if (!canAcceptDeviceAccessNow(now, &rejectionReason, &rejectionError))
			{
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					requestId,
					sessionId,
					{});
				connection->closeSession(sessionId);
				m_pendingSecureSessions.erase(pending);
				*status = rejectionReason;
				return S_OK;
			}
		}
		std::wstring authenticationCode;
		const RDSKeyExchangeResult revealResult = exchange.receiveReveal(payload, &authenticationCode);
		if (revealResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			if (deviceAccess)
			{
				if (revealResult == RDSKeyExchangeResult::AuthenticationFailedKeyExchangeResult)
					return recordDeviceAuthFailureAndReject(connection, pending, requestId, now, status);
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					requestId,
					sessionId,
					{});
				connection->closeSession(sessionId);
				m_pendingSecureSessions.erase(pending);
			}
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		if (deviceAccess)
		{
			*status = L"Client identity received. Waiting for device access proof.";
			return S_OK;
		}
		std::wstring fingerprint;
		if (exchange.peerIdentityFingerprint(&fingerprint)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		RDSTrustedDeviceRecord trustedDevice;
		const bool knownDevice = SUCCEEDED(FindTrustedDevice(
			true,
			fingerprint,
			&trustedDevice));
		const std::wstring prompt = knownDevice
			? L"The Client signature matches a trusted device.\n\nDevice: "
				+ trustedDevice.displayName + L"\nFingerprint: "
				+ FormatTrustedDeviceFingerprint(fingerprint)
				+ L"\nLast connected: "
				+ FormatTrustedDeviceLastSeen(trustedDevice.lastSeenFileTime)
				+ L"\nSession code: " + authenticationCode
				+ L"\n\nContinue with this known device?"
			: L"A new Client device identity is requesting trust.\n\nFingerprint: "
				+ FormatTrustedDeviceFingerprint(fingerprint)
				+ L"\nSession code: " + authenticationCode
				+ L"\n\nCompare the code through a trusted channel. Approving pins this "
					L"device identity for future change detection.";
		const bool accepted = confirmLocalAction(
			prompt.c_str(),
			L"Verify end-to-end encryption",
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
		// Revalidate after the modal loop before dereferencing its earlier session state.
		const auto currentPending = m_pendingSecureSessions.find(sessionId);
		if (m_connection != connection || currentPending == m_pendingSecureSessions.end()
			|| currentPending->second.keyExchange.get() != &exchange)
		{
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		}
		if (!accepted)
		{
			exchange.confirmAuthenticationCode(false, &response);
			connection->sendTaskMessage(
				RDSRelayMessageType::KeyRejectRelayMessageType,
				requestId,
				sessionId,
				response);
			m_pendingSecureSessions.erase(pending);
			*status = L"End-to-end key verification rejected locally.";
			return S_OK;
		}
		if (exchange.confirmAuthenticationCode(true, &response)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::KeyConfirmationRelayMessageType,
			requestId,
			sessionId,
			response);
		if (sendResult == ERROR_SUCCESS && exchange.state() == RDSKeyExchangeState::ReadyKeyExchangeState)
			return completeKeyExchange(connection, sessionId, status);
		*status = L"Local verification accepted; waiting for the Client confirmation.";
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType == RDSRelayMessageType::KeyConfirmationRelayMessageType)
	{
		const auto now = std::chrono::steady_clock::now();
		if (deviceAccess)
		{
			std::wstring rejectionReason;
			HRESULT rejectionError = S_OK;
			if (!canAcceptDeviceAccessNow(now, &rejectionReason, &rejectionError))
			{
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					requestId,
					sessionId,
					{});
				connection->closeSession(sessionId);
				m_pendingSecureSessions.erase(pending);
				*status = rejectionReason;
				return S_OK;
			}
		}
		if (exchange.receiveConfirmation(payload)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			if (deviceAccess)
				return recordDeviceAuthFailureAndReject(connection, pending, requestId, now, status);
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		if (deviceAccess)
		{
			// Managed receiving was enabled locally. The peer proof gates RDP startup.
			if (exchange.confirmAuthenticationCode(true, &response)
				!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			m_deviceAuthLockout.recordSuccess();
			if (!m_deviceAccessPersistent)
			{
				m_temporaryAccessConsumed = true;
				rejectOtherPendingDeviceAccessSessions(connection, sessionId);
			}
			const int result = connection->sendTaskMessage(RDSRelayMessageType::KeyConfirmationRelayMessageType,
				requestId, sessionId, response);
			if (result != ERROR_SUCCESS)
				return HRESULT_FROM_WIN32(result);
			m_didAuthenticateDeviceSession = true;
			return completeKeyExchange(connection, sessionId, status);
		}
		if (exchange.state() != RDSKeyExchangeState::ReadyKeyExchangeState)
		{
			*status = L"Peer confirmation authenticated; waiting for local verification.";
			return S_OK;
		}
		return completeKeyExchange(connection, sessionId, status);
	}
	return E_UNEXPECTED;
}

HRESULT RDSServerSessionController::completeKeyExchange(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	std::wstring *status)
{
	if (connection == nullptr || status == nullptr)
		return E_INVALIDARG;
	const auto pending = m_pendingSecureSessions.find(sessionId);
	if (pending == m_pendingSecureSessions.end() || !pending->second.keyExchange)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	if (pending->second.fileOnly)
	{
		if (pending->second.keyExchange->state() != RDSKeyExchangeState::ReadyKeyExchangeState)
			return E_ACCESSDENIED;
		RDSAeadKeyMaterial fileKeyMaterial;
		if (pending->second.keyExchange->takeKeyMaterial(&fileKeyMaterial)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		}
		const int cipherResult = connection->setSessionTaskCipher(sessionId, fileKeyMaterial);
		fileKeyMaterial.clear();
		if (cipherResult != ERROR_SUCCESS)
		{
			connection->closeSession(sessionId);
			m_pendingSecureSessions.erase(pending);
			return HRESULT_FROM_WIN32(cipherResult);
		}
		RDSServerParticipant participant{};
		participant.name = ParticipantName(sessionId);
		participant.deviceAccess = true;
		participant.fileOnly = true;
		participant.fileTasks = std::make_shared<RDSFileTaskController>(L"server", true);
		participant.fileTasks->initialize(GetParent(m_sessionHost), connection, sessionId);
		participant.fileTasks->setLocalApproval([this](const std::function<HRESULT()> &action)
		{
			return withRemoteInputPaused(action);
		});
		participant.fileTasks->setManagedDestination([this, sessionId](std::uint64_t, const RDSFileOffer &offer,
			std::wstring *destination)
		{
			return approveManagedDestination(sessionId, offer, destination);
		});
		m_participants.emplace(sessionId, std::move(participant));
		m_pendingSecureSessions.erase(pending);
		const std::vector<std::uint8_t> ready(FILE_SESSION_READY_TAG.begin(), FILE_SESSION_READY_TAG.end());
		int result = connection->sendTaskMessage(RDSRelayMessageType::StreamingRelayMessageType,
			TRANSPORT_READY_REQUEST_ID, sessionId, ready);
		if (result == ERROR_SUCCESS)
		{
			const std::vector<std::uint8_t> managed(FILE_SESSION_MANAGED_TAG.begin(), FILE_SESSION_MANAGED_TAG.end());
			result = connection->sendTaskMessage(RDSRelayMessageType::StreamingRelayMessageType,
				TRANSPORT_READY_REQUEST_ID, sessionId, managed);
		}
		if (result != ERROR_SUCCESS)
		{
			onParticipantDisconnected(sessionId);
			connection->closeSession(sessionId);
			return HRESULT_FROM_WIN32(result);
		}
		*status = L"Remote files connected (end-to-end encrypted).";
		return S_OK;
	}
	std::wstring peerFingerprint;
	if (pending->second.keyExchange->peerIdentityFingerprint(&peerFingerprint)
		!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	RDSAeadKeyMaterial keyMaterial;
	if (pending->second.keyExchange->takeKeyMaterial(&keyMaterial)
		!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	std::unique_ptr<RDSKcpUdpSession> session =
		std::make_unique<RDSKcpUdpSession>();
	if (!session)
		return E_OUTOFMEMORY;
	RDSPendingTransport transport;
	if (!transport.readiness.init(sessionId, pending->second.offer, keyMaterial.keyEpoch()))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const int startResult = session->start(
		pending->second.offer,
		std::move(keyMaterial));
	if (startResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(startResult);
	transport.session = std::move(session);
	transport.peerFingerprint = peerFingerprint;
	transport.loopback = pending->second.loopback;
	transport.deviceAccess = pending->second.deviceAccess;
	m_pendingTransports.emplace(sessionId, std::move(transport));
	m_pendingSecureSessions.erase(pending);
	*status = L"Device identity verified; waiting for both authenticated KCP transports before RDP startup.";
	return S_OK;
}

HRESULT RDSServerSessionController::activateTerminalOnlyParticipant(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	bool degraded,
	std::wstring *status)
{
	if (connection == nullptr || status == nullptr)
		return E_INVALIDARG;
	bool deviceAccess = false;
	std::wstring fingerprint;
	const auto pendingIt = m_pendingTransports.find(sessionId);
	if (pendingIt != m_pendingTransports.end())
	{
		deviceAccess = pendingIt->second.deviceAccess;
		fingerprint = pendingIt->second.peerFingerprint;
		if (pendingIt->second.session)
			pendingIt->second.session->stop();
		m_pendingTransports.erase(pendingIt);
	}
	auto existing = m_participants.find(sessionId);
	if (existing != m_participants.end())
	{
		deviceAccess = deviceAccess || existing->second.deviceAccess;
		if (existing->second.bridge)
		{
			existing->second.bridge->stop();
			existing->second.bridge.reset();
		}
		if (existing->second.stream)
		{
			existing->second.stream->shutdown();
			existing->second.stream.Reset();
		}
		if (existing->second.kcpSession)
		{
			existing->second.kcpSession->stop();
			existing->second.kcpSession.reset();
		}
		existing->second.terminalOnly = true;
		existing->second.deviceAccess = deviceAccess;
		existing->second.readiness = RDSTransportReadiness();
		existing->second.readiness.initTls(sessionId, RDSDataEndpointRole::ServerDataEndpointRole);
		if (!existing->second.fileTasks)
		{
			existing->second.fileTasks = std::make_shared<RDSFileTaskController>(L"server", true);
			existing->second.fileTasks->initialize(GetParent(m_sessionHost), connection, sessionId);
			existing->second.fileTasks->setLocalApproval([this](const std::function<HRESULT()> &action)
			{
				return withRemoteInputPaused(action);
			});
			existing->second.fileTasks->setManagedDestination([this, sessionId](std::uint64_t, const RDSFileOffer &offer,
				std::wstring *destination)
			{
				return approveManagedDestination(sessionId, offer, destination);
			});
		}
	}
	else
	{
		RDSServerParticipant participant{};
		participant.name = ParticipantName(sessionId);
		participant.deviceAccess = deviceAccess;
		participant.terminalOnly = true;
		participant.fileApprovalPending = false;
		participant.controlPending = false;
		participant.reportedKcpState = RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
		participant.readiness.initTls(sessionId, RDSDataEndpointRole::ServerDataEndpointRole);
		participant.peerFingerprint = fingerprint;
		participant.fileTasks = std::make_shared<RDSFileTaskController>(L"server", true);
		participant.fileTasks->initialize(GetParent(m_sessionHost), connection, sessionId);
		participant.fileTasks->setLocalApproval([this](const std::function<HRESULT()> &action)
		{
			return withRemoteInputPaused(action);
		});
		participant.fileTasks->setManagedDestination([this, sessionId](std::uint64_t, const RDSFileOffer &offer,
			std::wstring *destination)
		{
			return approveManagedDestination(sessionId, offer, destination);
		});
		m_participants.emplace(sessionId, std::move(participant));
	}

	const std::string_view tag = degraded ? RDP_DEGRADED_TERM_TAG : TERMINAL_ONLY_READY_TAG;
	const std::vector<std::uint8_t> readyPayload(tag.begin(), tag.end());
	const int sendResult = connection->sendTaskMessage(
		RDSRelayMessageType::StreamingRelayMessageType,
		TRANSPORT_READY_REQUEST_ID,
		sessionId,
		readyPayload);
	if (sendResult != ERROR_SUCCESS)
	{
		onParticipantDisconnected(sessionId);
		connection->closeSession(sessionId);
		return HRESULT_FROM_WIN32(sendResult);
	}
	*status = degraded
		? (ParticipantName(sessionId) + L" 本机 RDP 组件不可用，已降级为纯终端／AI 排障与文件传输应急通道。")
		: (ParticipantName(sessionId) + L" 已建立纯 TLS 加密终端／AI 排障通道（无需 RDP 与 UDP）。");
	return S_OK;
}

HRESULT RDSServerSessionController::updatePendingTransports(std::wstring *status)
{
	for (auto pending = m_pendingTransports.begin(); pending != m_pendingTransports.end(); ++pending)
	{
		const RDSRelaySessionId sessionId = pending->first;
		RDSPendingTransport &transport = pending->second;
		const RDSKcpUdpSessionState state = transport.session->state();
		if (state == RDSKcpUdpSessionState::FailedKcpUdpSessionState
			|| transport.readiness.hasExpired(std::chrono::steady_clock::now()))
		{
			return recoverTransport(sessionId, RDSTransportFailureReason::TimeoutTransportFailureReason, status);
		}
		if (state != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
			continue;
		if (!transport.readiness.isLocalReady())
		{
			std::vector<std::uint8_t> payload;
			if (!transport.readiness.markLocalReady(&payload))
				return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
			const int result = m_connection->sendTaskMessage(
				RDSRelayMessageType::TransportReadyRelayMessageType,
				TRANSPORT_READY_REQUEST_ID,
				sessionId,
				payload);
			if (result != ERROR_SUCCESS)
			{
				m_connection->closeSession(sessionId);
				m_pendingTransports.erase(pending);
				*status = ParticipantName(sessionId) + L" [Transport Failed] Ready notification failed.";
				return S_OK;
			}
		}
		if (!transport.readiness.isReady())
			continue;
		const std::wstring fingerprint = transport.peerFingerprint;
		const RDSTransportReadiness readiness = transport.readiness;
		const bool loopback = transport.loopback;
		const bool deviceAccess = transport.deviceAccess;
		auto session = std::move(transport.session);
		m_pendingTransports.erase(pending);
		const wchar_t *operation = nullptr;
		const HRESULT result = openParticipant(m_connection, sessionId, std::move(session), readiness, loopback, &operation);
		if (FAILED(result))
		{
			if (IsMissingRdpComponent(result) && deviceAccess)
			{
				if (session)
					session->stop();
				return activateTerminalOnlyParticipant(m_connection, sessionId, true, status);
			}
			*status = RdpFailure(operation, result);
			{
				wchar_t detail[256] = {};
				swprintf_s(
					detail,
					L"op=%ls-hr=0x%08lX-trace=%ls",
					operation != nullptr ? operation : L"unknown",
					static_cast<unsigned long>(result),
					m_sharing.legacyOpenAudit().c_str());
				(void)AppendTaskAuditRecord(
					L"server",
					L"open-participant-failed",
					sessionId,
					0,
					detail);
			}
			if (IsMissingRdpComponent(result))
			{
				*status += L" " + SessionUiText(GetModuleHandleW(nullptr), IDS_SESSION_RDP_COMPONENT_MISSING,
					L"Windows RDP Sharing is unavailable.");
			}
			else if (!loopback && result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
			{
				*status += L" Direct RDP is unavailable. Choose Loopback in the Session menu.";
			}
			m_connection->closeSession(sessionId);
			return S_OK;
		}
		m_participants.at(sessionId).peerFingerprint = fingerprint;
		m_participants.at(sessionId).deviceAccess = deviceAccess;
		*status = ParticipantName(sessionId) + L" [Transport Ready] Both KCP endpoints ready; RDP invitation sent.";
		return S_OK;
	}
	return S_FALSE;
}

bool RDSServerSessionController::onParticipantDisconnected(
	const RDSRelaySessionId &sessionId)
{
	if (m_connection != nullptr)
		m_connection->clearSessionTaskCipher(sessionId);
	m_recoveringSessions.erase(sessionId);
	m_pendingSecureSessions.erase(sessionId);
	m_pendingTransports.erase(sessionId);
	const auto participant = m_participants.find(sessionId);
	if (participant == m_participants.end())
		return false;
	const bool controllerDisconnected = m_controllerSessionId == sessionId;
	if (m_executionApproval != nullptr && m_executionApproval->sessionId == sessionId)
		cancelExecutionApproval();
	if (m_pendingRdpBatch && m_pendingRdpBatch->sessionId == sessionId)
		m_pendingRdpBatch.reset();
	if (participant->second.bridge)
		participant->second.bridge->stop();
	if (participant->second.stream)
		participant->second.stream->shutdown();
	if (participant->second.kcpSession)
		participant->second.kcpSession->stop();
	if (participant->second.fileTasks)
		participant->second.fileTasks->stop();
	if (!participant->second.fileOnly && !participant->second.terminalOnly)
		m_sharing.disconnectAttendee(participant->second.name);
	if (controllerDisconnected)
	{
		m_whiteboard.close();
		m_whiteboardSessionId = RDSRelaySessionId();
		m_sharing.resetWhiteboardAttendee();
		int changedAttendees = 0;
		m_sharing.setAttendeeControlLevel(participant->second.name, CTRL_LEVEL_VIEW, &changedAttendees);
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	}
	bool hasOtherDesktopParticipant = false;
	for (const auto &entry : m_participants)
	{
		if (entry.first != sessionId && !entry.second.fileOnly && !entry.second.terminalOnly)
		{
			hasOtherDesktopParticipant = true;
			break;
		}
	}
	if (m_displayOptionsSessionId == sessionId)
	{
		m_displayOptionsSessionId = RDSRelaySessionId();
		// Never flip host ColorDepth/wallpaper/animations while another viewer is still live.
		m_sharing.resetDisplayOptionsAttendee(!hasOtherDesktopParticipant);
		applyLegacyQueueTargets();
	}
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		if (m_commandActive && m_commandSessionId == sessionId)
		{
			m_commandCancelRequested.store(true);
			m_commandCanReply.store(false);
		}
	}
	{
		std::lock_guard<std::mutex> lock(m_terminalMutex);
		if (m_terminalActive && m_terminalSessionId == sessionId)
		{
			m_terminalCancelRequested.store(true);
			m_terminalCanReply.store(false);
		}
	}
	m_seenTaskIds.erase(sessionId);
	m_participants.erase(participant);
	bool hasDesktopParticipant = false;
	RDSRelaySessionId displayFallbackSession{};
	std::wstring displayFallbackName;
	for (const auto &remaining : m_participants)
	{
		if (!remaining.second.fileOnly && !remaining.second.terminalOnly)
		{
			hasDesktopParticipant = true;
			if (m_displayOptionsSessionId == RDSRelaySessionId()
				&& remaining.second.readiness.isStreaming()
				&& (displayFallbackSession == RDSRelaySessionId()
					|| remaining.first == m_controllerSessionId))
			{
				displayFallbackSession = remaining.first;
				displayFallbackName = remaining.second.name;
			}
		}
	}
	if (!hasDesktopParticipant)
		stopRemoteAudioCapture();
	if (!hasDesktopParticipant && m_pendingTransports.empty()
		&& m_recoveringSessions.empty() && !m_screenRecorder.isRecording())
	{
		if (m_sharing.isOpen() && !m_sharing.buildHostDisplayStatus().modernCapture)
		{
			// Keep the Win7/8 RDP sharing session warm briefly so reconnects and
			// multi-stage sessions avoid repeatedly unloading/reloading the mirror
			// driver (which flashes the host monitor black and adds ~600 ms open latency).
			m_sharingIdleCloseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
		}
		else
		{
			m_sharingIdleCloseDeadline = {};
			m_sharing.close();
		}
	}
	else if (hasDesktopParticipant)
	{
		if (m_displayOptionsSessionId == RDSRelaySessionId()
			&& displayFallbackSession != RDSRelaySessionId())
		{
			const CTRL_LEVEL fallbackLevel = displayFallbackSession == m_controllerSessionId
				? CTRL_LEVEL_INTERACTIVE
				: CTRL_LEVEL_VIEW;
			int changedAttendees = 0;
			if (SUCCEEDED(m_sharing.setAttendeeControlLevel(
				displayFallbackName, fallbackLevel, &changedAttendees)))
			{
				m_displayOptionsSessionId = displayFallbackSession;
				sendHostDisplayStatus();
			}
		}
		syncLegacyViewerMode();
		applyLegacyQueueTargets();
	}
	return controllerDisconnected;
}

HRESULT RDSServerSessionController::onInvitation(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	UNREFERENCED_PARAMETER(connection);
	UNREFERENCED_PARAMETER(sessionId);
	UNREFERENCED_PARAMETER(invitation);
	return E_ACCESSDENIED;
}

HRESULT RDSServerSessionController::onControlMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId,
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (connection == nullptr || connection != m_connection
		|| status == nullptr || nextButtonLabel == nullptr)
		return E_INVALIDARG;
	const auto participant = m_participants.find(sessionId);
	if (participant == m_participants.end())
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	if (participant->second.fileOnly || participant->second.terminalOnly)
		return E_ACCESSDENIED;

	if (messageType == RDSRelayMessageType::ControlRequestRelayMessageType)
	{
		if (!participant->second.readiness.isStreaming())
			return E_PENDING;
		if (m_controllerSessionId != RDSRelaySessionId()
			&& m_controllerSessionId != sessionId)
		{
			const int sendResult = connection->sendControlMessage(
				RDSRelayMessageType::ControlDeniedRelayMessageType,
				sessionId);
			if (sendResult != ERROR_SUCCESS)
				return HRESULT_FROM_WIN32(sendResult);
			*status = participant->second.name
				+ L" requested control but another controller is active.";
			*nextButtonLabel = L"Revoke control";
			return S_OK;
		}
		if (m_controllerSessionId == sessionId)
		{
			if (!participant->second.deviceAccess)
				m_controlLeaseExpires = std::chrono::steady_clock::now() + m_controlLeaseDuration;
			const int sendResult = connection->sendControlMessage(
				RDSRelayMessageType::ControlGrantedRelayMessageType,
				sessionId);
			if (sendResult != ERROR_SUCCESS)
				return HRESULT_FROM_WIN32(sendResult);
			*status = participant->second.name + L" already has control.";
			*nextButtonLabel = L"Revoke control";
			return S_OK;
		}
		participant->second.controlPending = true;
		if (m_sessionHost != nullptr && IsWindow(m_sessionHost))
		{
			std::size_t desktopCount = 0;
			for (const auto &entry : m_participants)
			{
				if (!entry.second.fileOnly && !entry.second.terminalOnly)
					++desktopCount;
			}
			std::wstring prompt = L"远控端（" + participant->second.name + L"）正在请求获取本机的键鼠控制权。";
			if (desktopCount > 1U)
			{
				prompt += L"\n当前共有 " + std::to_wstring(desktopCount)
					+ L" 台远程桌面设备在线（同时仅允许 1 台控制）。";
			}
			prompt += L"\n\n是否允许该设备控制本机鼠标和键盘？";
			const bool approved = confirmLocalAction(
				prompt.c_str(),
				L"确认远程控制请求",
				MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
			const auto current = m_participants.find(sessionId);
			if (m_connection != connection || current == m_participants.end())
				return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
			if (!approved)
			{
				current->second.controlPending = false;
				const int sendResult = connection->sendControlMessage(
					RDSRelayMessageType::ControlDeniedRelayMessageType,
					sessionId);
				if (sendResult != ERROR_SUCCESS)
					return HRESULT_FROM_WIN32(sendResult);
				*status = L"已拒绝远控端的控制权请求，对方保持仅查看模式。";
				*nextButtonLabel = L"Approve request";
				return S_OK;
			}
			if (m_controllerSessionId == RDSRelaySessionId())
				return grantControl(sessionId, status, nextButtonLabel);
			current->second.controlPending = false;
			(void)connection->sendControlMessage(RDSRelayMessageType::ControlDeniedRelayMessageType, sessionId);
			*status = L"已有其他控制端持有控制权，已拒绝重复请求。";
			*nextButtonLabel = L"Revoke control";
			return S_OK;
		}
		*status = participant->second.name + L" 请求获取控制权，请在本机点击批准。";
		*nextButtonLabel = L"Approve request";
		return S_OK;
	}

	if (messageType == RDSRelayMessageType::ControlReleaseRelayMessageType)
	{
		participant->second.controlPending = false;
		if (m_controllerSessionId == sessionId)
		{
			int changedAttendees = 0;
			const HRESULT result = m_sharing.setAttendeeControlLevel(
				participant->second.name,
				CTRL_LEVEL_VIEW,
				&changedAttendees);
			if (FAILED(result))
				return result;
			discardPendingRdpBatch();
			m_controllerSessionId = RDSRelaySessionId();
			m_controlLeaseExpires = std::chrono::steady_clock::time_point();
			m_whiteboard.close();
			m_whiteboardSessionId = RDSRelaySessionId();
			m_sharing.resetWhiteboardAttendee();
			m_sharing.onControlEnded();
		}
		*status = participant->second.name + L" released control and remains view-only.";
		*nextButtonLabel = L"Approve request";
		return S_OK;
	}
	return E_UNEXPECTED;
}

HRESULT RDSServerSessionController::approveManagedDestination(const RDSRelaySessionId &sessionId,
	const RDSFileOffer &offer, std::wstring *destination)
{
	auto participant = m_participants.find(sessionId);
	if (participant == m_participants.end()
		|| (!participant->second.fileOnly && !participant->second.terminalOnly && !participant->second.readiness.isStreaming())
		|| participant->second.fileApprovalPending || participant->second.authorizedFileRoot.empty()
		|| !IsSafeRemoteRelativePath(offer.fileName, false)
		|| offer.scope != FileDirectoryScope(participant->second.authorizedFileRoot))
	{
		return E_ACCESSDENIED;
	}
	if (participant->second.authorizedFileRoot == REMOTE_ALL_DRIVES_ROOT && offer.folder.empty())
		return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
	std::wstring folder;
	if (!ResolveRemotePath(participant->second.authorizedFileRoot, offer.folder, true, &folder)
		|| !HasSafePathComponents(folder, false))
	{
		return E_ACCESSDENIED;
	}
	const DWORD attributes = GetFileAttributesW(folder.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
		return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
	// Security policy across file upload modes:
	// - In Safe Authorized Mode (fileRequireHostAuth == true), any target folder requires host authorization.
	// - In Direct Mode or active Remote Desktop sessions (fileRequireHostAuth == false), all valid drives
	//   (including C:, D:, E:, etc.) upload directly without remote host confirmation while still enforcing
	//   path-traversal and reparse-point safety checks.
	const bool needsHostApproval = participant->second.fileRequireHostAuth;
	const auto &authorized = participant->second.authorizedWriteFolders;
	if (needsHostApproval && std::none_of(authorized.begin(), authorized.end(), [&](const auto &path)
	{
		return _wcsicmp(path.c_str(), folder.c_str()) == 0;
	}))
	{
		if (authorized.size() >= 64)
			return E_ACCESSDENIED;
		participant->second.fileApprovalPending = true;
		const HINSTANCE instance = GetModuleHandleW(nullptr);
		const std::wstring prompt = SessionUiText(instance, IDS_SESSION_FILE_UPLOAD_PROMPT,
				L"Allow this authenticated session to upload new files and folders to this directory?")
			+ L"\n\n" + folder + L"\n\n"
			+ SessionUiText(instance, IDS_SESSION_FILE_UPLOAD_PRESERVE, L"Existing files and folders will be preserved.");
		const std::wstring title = SessionUiText(instance, IDS_SESSION_FILE_UPLOAD_TITLE, L"Allow uploads to this folder");
		const bool approved = confirmLocalAction(prompt.c_str(), title.c_str(),
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
		participant = m_participants.find(sessionId);
		if (participant == m_participants.end())
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		participant->second.fileApprovalPending = false;
		if (!approved || offer.scope != FileDirectoryScope(participant->second.authorizedFileRoot))
			return E_ACCESSDENIED;
		participant->second.authorizedWriteFolders.push_back(folder);
	}
	*destination = (std::filesystem::path(folder) / offer.fileName).wstring();
	return S_OK;
}

HRESULT RDSServerSessionController::onTaskMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload,
	std::wstring *status)
{
	if (connection == nullptr || connection != m_connection || status == nullptr
		|| requestId == 0)
		return E_INVALIDARG;
	if (messageType == RDSRelayMessageType::DataLeaseRelayMessageType)
	{
		RDSKcpUdpSession *session = nullptr;
		const auto participant = m_participants.find(sessionId);
		const auto pending = m_pendingTransports.find(sessionId);
		if (participant != m_participants.end())
			session = participant->second.kcpSession.get();
		else if (pending != m_pendingTransports.end())
			session = pending->second.session.get();
		if (session == nullptr)
			return E_PENDING;
		const int result = session->renewLease(payload);
		return result == ERROR_SUCCESS ? S_FALSE : HRESULT_FROM_WIN32(result);
	}
	if (IsKeyExchangeMessage(messageType))
	{
		const HRESULT result = handleKeyExchangeMessage(
			connection,
			messageType,
			requestId,
			sessionId,
			payload,
			status);
		const auto pending = m_pendingSecureSessions.find(sessionId);
		if (FAILED(result) && pending != m_pendingSecureSessions.end() && pending->second.deviceAccess)
		{
			m_pendingSecureSessions.erase(pending);
			connection->closeSession(sessionId);
			*status = L"Device access proof failed. Session closed.";
			return S_OK;
		}
		return result;
	}
	if (messageType == RDSRelayMessageType::TransportReadyRelayMessageType)
	{
		const auto pending = m_pendingTransports.find(sessionId);
		if (requestId != TRANSPORT_READY_REQUEST_ID || pending == m_pendingTransports.end()
			|| !pending->second.readiness.receivePeerReady(payload))
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		*status = ParticipantName(sessionId) + L" peer KCP readiness validated.";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ViewerReadyRelayMessageType)
	{
		const bool isTerminalOnlyTag = requestId == TRANSPORT_READY_REQUEST_ID
			&& payload.size() == TERMINAL_ONLY_READY_TAG.size()
			&& std::equal(payload.begin(), payload.end(), TERMINAL_ONLY_READY_TAG.begin());
		if (isTerminalOnlyTag
			&& (m_pendingTransports.find(sessionId) != m_pendingTransports.end()
				|| m_participants.find(sessionId) != m_participants.end()))
		{
			return activateTerminalOnlyParticipant(connection, sessionId, false, status);
		}
		const auto participant = m_participants.find(sessionId);
		if (requestId != TRANSPORT_READY_REQUEST_ID || participant == m_participants.end()
			|| !participant->second.readiness.receiveViewerReady(payload))
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		*status = participant->second.name + L" [Viewer Ready] Client authenticated; validating the RDP attendee.";
		return S_OK;
	}
	const auto activeParticipant = m_participants.find(sessionId);
	if (activeParticipant == m_participants.end())
		return E_INVALIDARG;
	if (activeParticipant->second.fileOnly && !IsFileSessionTask(messageType))
		return E_ACCESSDENIED;
	if (!activeParticipant->second.fileOnly && !activeParticipant->second.terminalOnly
		&& !activeParticipant->second.readiness.isStreaming())
		return E_PENDING;
	if (messageType == RDSRelayMessageType::CommandCancelRelayMessageType)
	{
		{
			std::lock_guard<std::mutex> lock(m_commandMutex);
			if (m_commandActive && m_commandRequestId == requestId && m_commandSessionId == sessionId)
			{
				m_commandCancelRequested.store(true);
				*status = L"The remote user requested command cancellation.";
				AppendTaskAuditRecord(L"server", L"command-cancel", sessionId, requestId, L"requested");
				return S_OK;
			}
		}
		// TLS cancellation can arrive before the native RDP offer.
		(void)recordTaskRequest(sessionId, requestId);
		if (m_pendingRdpBatch && m_pendingRdpBatch->sessionId == sessionId
			&& m_pendingRdpBatch->request.requestId == requestId)
			m_pendingRdpBatch.reset();
		if (m_executionApproval != nullptr && m_executionApproval->sessionId == sessionId
			&& m_executionApproval->requestId == requestId)
		{
			cancelExecutionApproval();
			return S_FALSE;
		}
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, L"command was cancelled before approval", status);
	}
	if (messageType == RDSRelayMessageType::FileListRequestRelayMessageType)
	{
		std::wstring relativePath;
		const auto decoded = DecodeTaskText(payload, &relativePath);
		const bool canUseManaged = activeParticipant->second.fileOnly
			|| activeParticipant->second.terminalOnly
			|| activeParticipant->second.readiness.isStreaming();
		const bool managedDirect = canUseManaged
			&& relativePath.rfind(MANAGED_FILE_LIST_DIRECT_PREFIX, 0) == 0;
		const bool managedAuth = canUseManaged && !managedDirect
			&& relativePath.rfind(MANAGED_FILE_LIST_PREFIX, 0) == 0;
		const bool managed = managedDirect || managedAuth;
		std::wstring after;
		if (managed)
		{
			relativePath.erase(0, (managedDirect
				? std::size(MANAGED_FILE_LIST_DIRECT_PREFIX)
				: std::size(MANAGED_FILE_LIST_PREFIX)) - 1);
			const auto delimiter = relativePath.find(L'\n');
			if (delimiter != std::wstring::npos)
			{
				after = relativePath.substr(delimiter + 1);
				relativePath.resize(delimiter);
			}
		}
		if (decoded != RDSTaskDecodeResult::SuccessTaskDecodeResult || !IsSafeRemoteRelativePath(relativePath, true)
			|| (!after.empty() && !IsSafeTransferFileName(after)))
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"Remote directory path is invalid.",
				status);
		}
		auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end())
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		if (participant->second.fileApprovalPending)
			return SendTaskFailure(connection, requestId, sessionId, L"File approval is already pending.", status);
		if (managedDirect)
		{
			if (participant->second.authorizedFileRoot != REMOTE_ALL_DRIVES_ROOT)
			{
				participant->second.authorizedFileRoot = REMOTE_ALL_DRIVES_ROOT;
				participant->second.authorizedWriteFolders.clear();
			}
			participant->second.fileRequireHostAuth = false;
		}
		else
		{
			participant->second.fileRequireHostAuth = true;
			if (participant->second.authorizedFileRoot.empty()
				|| participant->second.authorizedFileRoot == REMOTE_ALL_DRIVES_ROOT)
			{
				participant->second.fileApprovalPending = true;
				std::wstring root;
				const bool approved = withRemoteInputPaused([&]()
				{
					return ChooseAuthorizedRoot(m_sessionHost, &root) ? S_OK : S_FALSE;
				}) == S_OK;
				participant = m_participants.find(sessionId);
				if (m_connection != connection || participant == m_participants.end())
					return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
				participant->second.fileApprovalPending = false;
				if (!approved)
				{
					return SendTaskFailure(connection, requestId, sessionId,
						L"Remote file browsing denied; no folder was authorized.", status);
				}
				participant->second.authorizedFileRoot = std::move(root);
				participant->second.authorizedWriteFolders.clear();
			}
		}
		constexpr std::size_t MAX_DIRECTORY_READS = 4;
		const bool alreadyReading = std::any_of(m_directoryLists.begin(), m_directoryLists.end(),
			[&sessionId](const RDSPendingDirectoryList &pending) { return pending.sessionId == sessionId; });
		if (alreadyReading || m_directoryLists.size() >= MAX_DIRECTORY_READS)
			return SendTaskFailure(connection, requestId, sessionId, L"文件目录正在读取，请稍后重试。", status);
		std::weak_ptr<RDSFileTaskController> owner = participant->second.fileTasks;
		const auto root = participant->second.authorizedFileRoot;
		try
		{
			std::packaged_task<std::vector<std::uint8_t>()> task([root, relativePath, after, managed, owner]()
			{
				const auto cancelled = [&owner]() { return owner.expired(); };
				std::vector<std::uint8_t> response;
				std::wstring listing;
				HRESULT result = E_FAIL;
				const bool allDrives = root == REMOTE_ALL_DRIVES_ROOT;
				if (allDrives && relativePath.empty())
				{
					result = BuildRemoteDriveList(after, &listing, cancelled);
				}
				else
				{
					std::wstring directory;
					if (cancelled() || !ResolveRemotePath(root, relativePath, true, &directory))
						return response;
					result = managed ? BuildRemoteDirectoryPage(directory, relativePath, after, &listing, cancelled)
						: BuildRemoteDirectoryListing(directory, relativePath, &listing, cancelled);
				}
				if (FAILED(result) || cancelled())
					return response;
				if (managed)
				{
					const auto scope = FileDirectoryScope(root);
					if (scope.empty())
						return response;
					std::wstring meta = L"R\t" + scope + L"\r\n";
					if (allDrives)
						meta += L"M\tDRIVES\r\n";
					listing.insert(listing.find(L"\r\n") + 2, meta);
				}
				if (EncodeTaskText(listing, &response) != RDSTaskDecodeResult::SuccessTaskDecodeResult)
					response.clear();
				return response;
			});
			auto response = task.get_future();
			std::thread(std::move(task)).detach();
			m_directoryLists.push_back({sessionId, requestId, owner, std::move(response)});
		}
		catch (const std::exception &)
		{
			return SendTaskFailure(connection, requestId, sessionId, L"无法开始读取已授权目录。", status);
		}
		return S_FALSE;
	}
	if (messageType == RDSRelayMessageType::FilePullRequestRelayMessageType)
	{
		std::wstring relativePath;
		const auto decoded = DecodeTaskText(payload, &relativePath);
		const bool managed = (activeParticipant->second.fileOnly || activeParticipant->second.terminalOnly
			|| activeParticipant->second.readiness.isStreaming())
			&& relativePath.rfind(MANAGED_FILE_PULL_PREFIX, 0) == 0;
		RDSFileOffer placement;
		bool managedFormat = true;
		if (managed)
		{
			constexpr std::size_t PREFIX_SIZE = std::size(MANAGED_FILE_PULL_PREFIX) - 1;
			constexpr std::size_t SCOPE_OFFSET = PREFIX_SIZE + 2;
			constexpr std::size_t PATH_OFFSET = SCOPE_OFFSET + 65;
			managedFormat = relativePath.size() > PATH_OFFSET && relativePath[PREFIX_SIZE + 1] == L'\n'
				&& relativePath[PATH_OFFSET - 1] == L'\n'
				&& (relativePath[PREFIX_SIZE] == L'D' || relativePath[PREFIX_SIZE] == L'F');
			if (managedFormat)
			{
				placement.kind = relativePath[PREFIX_SIZE] == L'D' ? RDSFileOfferKind::FolderFileOfferKind
					: RDSFileOfferKind::ManagedFileOfferKind;
				placement.scope = relativePath.substr(SCOPE_OFFSET, 64);
				managedFormat = IsFileDirectoryScope(placement.scope);
				relativePath.erase(0, PATH_OFFSET);
			}
		}
		if (decoded != RDSTaskDecodeResult::SuccessTaskDecodeResult || !managedFormat
			|| !IsSafeRemoteRelativePath(relativePath, false))
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"Remote file path is invalid.",
				status);
		}
		auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end()
			|| participant->second.authorizedFileRoot.empty()
			|| !participant->second.fileTasks)
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"No remote browse root is authorized for this session.",
				status);
		}
		std::wstring filePath;
		if (!ResolveRemotePath(
			participant->second.authorizedFileRoot,
			relativePath,
			false,
			&filePath) || !HasSafePathComponents(filePath, false))
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"Remote file escapes the authorized root.",
				status);
		}
		if (managed && placement.scope != FileDirectoryScope(participant->second.authorizedFileRoot))
			return SendTaskFailure(connection, requestId, sessionId, L"The authorized root has changed.", status);
		if (participant->second.fileTasks->isCancelled(requestId))
			return S_FALSE;
		WIN32_FILE_ATTRIBUTE_DATA information = {};
		if (!GetFileAttributesExW(
			filePath.c_str(),
			GetFileExInfoStandard,
			&information)
			|| ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				!= (placement.kind == RDSFileOfferKind::FolderFileOfferKind))
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"Remote file is unavailable or not authorized.",
				status);
		}
		if (managed)
		{
			placement.fileName = std::filesystem::path(filePath).filename().wstring();
			std::uint64_t offered = 0;
			const HRESULT result = participant->second.fileTasks->offerManagedFile(filePath, placement, requestId, &offered, status);
			return FAILED(result)
				? SendTaskFailure(connection, requestId, sessionId, L"Could not prepare the selected file or folder.", status)
				: result;
		}
		const std::uint64_t size =
			(static_cast<std::uint64_t>(information.nFileSizeHigh) << 32U)
			| information.nFileSizeLow;
		const HINSTANCE instance = GetModuleHandleW(nullptr);
		const auto prompt = SessionUiText(instance, IDS_SESSION_FILE_DOWNLOAD_PROMPT,
			L"Send this file from the authorized browse root?") + L"\n\n" + relativePath + L"\n"
			+ std::to_wstring(size) + L" " + SessionUiText(instance, IDS_SESSION_FILE_BYTES, L"bytes");
		const auto title = SessionUiText(instance, IDS_SESSION_FILE_DOWNLOAD_TITLE, L"Approve remote file download");
		if (participant->second.fileApprovalPending)
			return SendTaskFailure(connection, requestId, sessionId, L"File approval is already pending.", status);
		participant->second.fileApprovalPending = true;
		const bool approved = confirmLocalAction(
			prompt.c_str(),
			title.c_str(),
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
		participant = m_participants.find(sessionId);
		if (m_connection != connection || participant == m_participants.end())
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		participant->second.fileApprovalPending = false;
		if (!approved)
		{
			std::vector<std::uint8_t> reason;
			EncodeTaskText(L"the Server user denied this file download", &reason);
			connection->sendTaskMessage(
				RDSRelayMessageType::TaskErrorRelayMessageType,
				requestId,
				sessionId,
				reason);
			*status = L"Remote file download denied by the Server user.";
			return S_OK;
		}
		const HRESULT result = participant->second.fileTasks->offerFile(filePath, status,
			participant->second.fileOnly ? requestId : 0);
		if (SUCCEEDED(result))
		{
			AppendTaskAuditRecord(
				L"server",
				L"file-pull-approved",
				sessionId,
				requestId,
				L"offered");
		}
		if (FAILED(result))
		{
			return SendTaskFailure(
				connection,
				requestId,
				sessionId,
				L"Remote file could not be offered; another transfer may be active.",
				status);
		}
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalInputRelayMessageType)
	{
		std::wstring input;
		if (DecodeTaskText(payload, &input)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult || input.empty())
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		std::lock_guard<std::mutex> lock(m_terminalMutex);
		if (!m_terminalActive || m_terminalRequestId != requestId
			|| m_terminalSessionId != sessionId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		const std::wstring normalized = NormalizeInteractiveTerminalCommand(input);
		const HRESULT result = m_terminalRunner.writeInput(normalized + L"\r\n");
		if (FAILED(result))
			return result;
		*status = L"Interactive terminal input forwarded to the approved shell.";
		AppendTaskAuditRecord(
			L"server",
			L"terminal-input",
			sessionId,
			requestId,
			L"forwarded");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalCloseRelayMessageType)
	{
		if (m_executionApproval != nullptr && m_executionApproval->sessionId == sessionId
			&& m_executionApproval->requestId == requestId)
		{
			cancelExecutionApproval();
			return S_FALSE;
		}
		std::lock_guard<std::mutex> lock(m_terminalMutex);
		if (!m_terminalActive || m_terminalRequestId != requestId
			|| m_terminalSessionId != sessionId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		m_terminalCancelRequested.store(true);
		*status = L"Interactive terminal close requested; process tree is stopping.";
		AppendTaskAuditRecord(
			L"server",
			L"terminal-close",
			sessionId,
			requestId,
			L"requested");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalOpenRelayMessageType)
	{
		std::uint32_t timeoutSeconds = 0;
		if (DecodeTerminalOpen(payload, &timeoutSeconds)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		if (const wchar_t *reason = recordTaskRequest(sessionId, requestId))
			return RejectTaskRequest(connection, RDSRelayMessageType::TerminalRejectRelayMessageType,
				sessionId, requestId, reason, status);
		bool busy = m_executionApproval != nullptr;
		{
			std::lock_guard<std::mutex> commandLock(m_commandMutex);
			busy = busy || m_commandActive;
		}
		{
			std::lock_guard<std::mutex> terminalLock(m_terminalMutex);
			busy = busy || m_terminalActive;
		}
		if (busy)
		{
			std::vector<std::uint8_t> reason;
			EncodeTaskText(L"another command or terminal task is active", &reason);
			const int sendResult = connection->sendTaskMessage(
				RDSRelayMessageType::TerminalRejectRelayMessageType,
				requestId,
				sessionId,
				reason);
			*status = L"Interactive terminal rejected because another task is active.";
			return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
		}
		const std::wstring prompt = L"主控端请求开启本机的交互式命令行终端（最长 " + std::to_wstring(timeoutSeconds)
			+ L" 秒）。\r\n\r\n所有执行的命令与结果均会显示在状态记录中，您可以随时点击「停止」中断。\r\n"
			+ L"注意：确认期间远程键鼠已暂停，请在本机点击「允许」或「拒绝」。";
		const HRESULT approval = confirmExecution(sessionId, requestId, 0, prompt, L"确认开启远程交互终端");
		if (m_connection != connection || m_participants.find(sessionId) == m_participants.end())
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		if (approval != S_OK)
		{
			const bool timedOut = approval == HRESULT_FROM_WIN32(ERROR_TIMEOUT);
			const bool cancelled = approval == HRESULT_FROM_WIN32(ERROR_CANCELLED);
			const bool hostBusy = approval == HRESULT_FROM_WIN32(ERROR_BUSY);
			const wchar_t *wireReason = timedOut
				? L"被控端本机 30 秒内未确认（授权已超时）"
				: (cancelled ? L"主控端已取消交互终端申请"
					: (hostBusy ? L"被控端正有另一个本地确认弹窗未关闭，请稍后重试" : L"被控端本机点击了「拒绝」"));
			const wchar_t *auditOutcome = timedOut ? L"timeout" : (cancelled ? L"cancelled" : (hostBusy ? L"busy" : L"denied"));
			std::vector<std::uint8_t> reason;
			EncodeTaskText(wireReason, &reason);
			const int sendResult = connection->sendTaskMessage(
				RDSRelayMessageType::TerminalRejectRelayMessageType,
				requestId,
				sessionId,
				reason);
			*status = timedOut ? L"交互终端授权已超时（30 秒内未确认）。"
				: (cancelled ? L"交互终端申请已取消。"
					: (hostBusy ? L"被控端正有另一个本地确认弹窗未关闭。" : L"被控端本机已拒绝交互终端请求。"));
			AppendTaskAuditRecord(
				L"server",
				timedOut ? L"terminal-timeout" : L"terminal-denied",
				sessionId,
				requestId,
				auditOutcome);
			return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
		}
		if (m_terminalWorker.joinable())
			m_terminalWorker.join();
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::TerminalAcceptRelayMessageType,
			requestId,
			sessionId,
			{});
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		{
			std::lock_guard<std::mutex> lock(m_terminalMutex);
			m_terminalActive = true;
			m_terminalSessionId = sessionId;
			m_terminalRequestId = requestId;
			m_terminalCancelRequested.store(false);
			m_terminalCanReply.store(true);
		}
		try
		{
			m_terminalWorker = std::thread(
				&RDSServerSessionController::runTerminalTask,
				this,
				sessionId,
				requestId,
				timeoutSeconds);
		}
		catch (const std::system_error &)
		{
			std::lock_guard<std::mutex> lock(m_terminalMutex);
			m_terminalActive = false;
			m_terminalCanReply.store(false);
			return E_OUTOFMEMORY;
		}
		*status = L"Interactive terminal approved and visibly active.";
		AppendTaskAuditRecord(
			L"server",
			L"terminal-approved",
			sessionId,
			requestId,
			L"active");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::DiagnosticRequestRelayMessageType)
	{
		const auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end() || !participant->second.fileTasks)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		std::uint32_t categories = 0;
		if (DecodeDiagnosticRequest(payload, &categories)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		if (const wchar_t *reason = recordTaskRequest(sessionId, requestId))
			return RejectTaskRequest(connection, RDSRelayMessageType::TaskErrorRelayMessageType,
				sessionId, requestId, reason, status);
		const bool approved = confirmLocalAction(
				L"主控端请求采集本机脱敏诊断现场（包含：Windows 版本与架构、CPU/内存/磁盘空间、活跃局域网 IP、关键服务状态、内存 Top 10 进程名与 PID、显示器几何与 RDP 组件状态；绝不采集任何密码、配对密钥、聊天或文件内容），用于人工或外部 AI 辅助排障。\n\n是否批准本次采集请求？",
				L"确认采集 AI 辅助诊断现场",
				MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON2);
		if (m_connection != connection || m_participants.find(sessionId) == m_participants.end())
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		if (!approved)
		{
			std::vector<std::uint8_t> reason;
			EncodeTaskText(L"被控端本机拒绝了诊断采集请求", &reason);
			const int sendResult = connection->sendTaskMessage(
				RDSRelayMessageType::TaskErrorRelayMessageType,
				requestId,
				sessionId,
				reason);
			*status = L"被控端本机已拒绝诊断信息采集。";
			AppendTaskAuditRecord(
				L"server",
				L"diagnostic-denied",
				sessionId,
				requestId,
				L"denied");
			return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
		}
		std::wstring report;
		HRESULT result = CollectSelectedDiagnostics(
			categories,
			m_participants.size(),
			m_controllerSessionId != RDSRelaySessionId(),
			&report);
		std::vector<std::uint8_t> response;
		if (SUCCEEDED(result) && EncodeTaskText(report, &response)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			result = HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		if (FAILED(result))
			return result;
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::DiagnosticResultRelayMessageType,
			requestId,
			sessionId,
			response);
		*status = L"已批准并回传脱敏诊断摘要，可继续发送文件或执行命令。";
		AppendTaskAuditRecord(
			L"server",
			L"diagnostic-approved",
			sessionId,
			requestId,
			L"returned");
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType != RDSRelayMessageType::CommandOfferRelayMessageType)
	{
		const auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end() || !participant->second.fileTasks)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		const auto fileTasks = participant->second.fileTasks;
		return fileTasks->handleMessage(
			messageType,
			requestId,
			payload,
			status);
	}

	RDSCommandOffer offer;
	if (DecodeCommandOffer(payload, &offer)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	return handleCommandOffer(connection, requestId, sessionId, offer, 0, status);
}

HRESULT RDSServerSessionController::handleCommandOffer(
	RDSRelayConnection *connection,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const RDSCommandOffer &offer,
	std::uint64_t controlGeneration,
	std::wstring *status)
{
	if (const wchar_t *reason = recordTaskRequest(sessionId, requestId))
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, reason, status);
	const bool viaRdp = controlGeneration != 0;
	if (viaRdp && !canSubmitRdpBatch(sessionId, controlGeneration))
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, L"RDP batch requires active desktop control.", status);
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		bool terminalActive = false;
		{
			std::lock_guard<std::mutex> terminalLock(m_terminalMutex);
			terminalActive = m_terminalActive;
		}
		if (m_executionApproval != nullptr || m_commandActive || terminalActive)
		{
			std::vector<std::uint8_t> reason;
			EncodeTaskText(L"another command task is active", &reason);
			const int sendResult = connection->sendTaskMessage(
				RDSRelayMessageType::CommandRejectRelayMessageType,
				requestId,
				sessionId,
				reason);
			*status = L"Command task rejected because another task is active.";
			return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
		}
	}

	const std::wstring prompt = std::wstring(viaRdp ? L"主控端通过 RDP 虚拟通道请求执行以下批处理：\r\n\r\n"
		: L"主控端请求在本机执行以下远程命令：\r\n\r\n")
		+ offer.command
		+ L"\r\n\r\n最长运行 "
		+ std::to_wstring(offer.timeoutSeconds)
		+ L" 秒，执行结果将被记录。\r\n注意：确认期间远程键鼠已暂停，请在本机点击「允许」或「拒绝」。";
	const HRESULT approval = confirmExecution(sessionId, requestId, controlGeneration, prompt,
		viaRdp ? L"确认执行 RDP 批处理" : L"确认执行远程命令");
	if (m_connection != connection || m_participants.find(sessionId) == m_participants.end())
		return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
	if (viaRdp && !canSubmitRdpBatch(sessionId, controlGeneration))
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, L"桌面控制权在审批前已结束", status);
	if (FAILED(approval))
	{
		const bool timedOut = approval == HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		const bool hostBusy = approval == HRESULT_FROM_WIN32(ERROR_BUSY);
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId,
			timedOut ? L"被控端本机 30 秒内未确认（命令授权已超时）"
				: (hostBusy ? L"被控端正有另一个本地确认弹窗未关闭，请稍后重试" : L"命令授权已取消"),
			status);
	}
	if (approval != S_OK)
	{
		std::vector<std::uint8_t> reason;
		EncodeTaskText(L"被控端本机点击了「拒绝」", &reason);
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::CommandRejectRelayMessageType,
			requestId,
			sessionId,
			reason);
		*status = L"被控端本机已拒绝执行远程命令。";
		AppendTaskAuditRecord(L"server", L"command-denied", sessionId, requestId, L"denied");
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}

	if (m_commandWorker.joinable())
		m_commandWorker.join();
	const int sendResult = connection->sendTaskMessage(
		RDSRelayMessageType::CommandAcceptRelayMessageType,
		requestId,
		sessionId,
		{});
	if (sendResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(sendResult);
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		m_commandActive = true;
		m_commandSessionId = sessionId;
		m_commandRequestId = requestId;
		m_commandCancelRequested.store(false);
		m_commandCanReply.store(true);
	}
	AppendTaskAuditRecord(L"server", viaRdp ? L"rdp-batch-approved" : L"command-approved", sessionId, requestId, L"running");
	try
	{
		m_commandWorker = std::thread(
			&RDSServerSessionController::runCommandTask,
			this,
			sessionId,
			requestId,
			offer);
	}
	catch (const std::system_error &)
	{
		{
			std::lock_guard<std::mutex> lock(m_commandMutex);
			m_commandCanReply.store(false);
			m_commandActive = false;
			m_commandSessionId = RDSRelaySessionId();
			m_commandRequestId = 0;
		}
		return RejectTaskRequest(connection, RDSRelayMessageType::CommandRejectRelayMessageType,
			sessionId, requestId, L"the command worker could not be started", status);
	}
	*status = viaRdp ? L"已确认并执行 RDP 虚拟通道批处理。"
		: L"Command task approved and visibly running in the task channel.";
	return S_OK;
}

const wchar_t *RDSServerSessionController::recordTaskRequest(
	const RDSRelaySessionId &sessionId,
	std::uint64_t requestId)
{
	auto &seen = m_seenTaskIds[sessionId];
	if (seen.find(requestId) != seen.end())
		return L"duplicate request ID";
	if (seen.size() >= MAXIMUM_RECORDED_TASK_IDS)
		return L"session task limit reached; pair again for new tasks";
	seen.insert(requestId);
	return nullptr;
}

HRESULT RDSServerSessionController::withRemoteInputPaused(const std::function<HRESULT()> &action)
{
	if (m_remoteInputPaused)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	const auto sessionId = m_controllerSessionId;
	const auto generation = m_controlGeneration;
	const auto controller = m_participants.find(sessionId);
	m_remoteInputPaused = true;
	const bool hostCursorWasHidden = m_sharing.isHostCursorHidden();
	if (hostCursorWasHidden)
	{
		(void)m_sharing.setHostCursorHidden(false);
		(void)m_sharing.sendDisplayOption(RDSDisplayOptionOperation::ShowHostCursorDisplayOption);
	}
	if (controller != m_participants.end())
	{
		const HRESULT paused = m_sharing.setAttendeeInputLevel(controller->second.name, CTRL_LEVEL_VIEW);
		if (FAILED(paused))
		{
			m_remoteInputPaused = false;
			return paused;
		}
	}
	const HRESULT result = action();
	if (canSubmitRdpBatch(sessionId, generation))
	{
		const auto current = m_participants.find(sessionId);
		if (FAILED(m_sharing.setAttendeeInputLevel(current->second.name, CTRL_LEVEL_INTERACTIVE)))
		{
			m_connection->closeSession(sessionId);
			onParticipantDisconnected(sessionId);
		}
	}
	m_remoteInputPaused = false;
	return result;
}

bool RDSServerSessionController::confirmLocalAction(const wchar_t *prompt, const wchar_t *title, UINT flags)
{
	return withRemoteInputPaused([&]()
	{
		return ShowSessionMessageBox(m_sessionHost, prompt, title, flags) == IDYES ? S_OK : S_FALSE;
	}) == S_OK;
}

HRESULT RDSServerSessionController::confirmExecution(const RDSRelaySessionId &sessionId, std::uint64_t requestId,
	std::uint64_t controlGeneration, const std::wstring &prompt, const wchar_t *title)
{
	RDSExecutionApproval approval{sessionId, requestId, controlGeneration, &prompt, title,
		std::chrono::steady_clock::now() + std::chrono::seconds(30)};
	m_executionApproval = &approval;
	const HRESULT result = withRemoteInputPaused([&]()
	{
		const INT_PTR choice = DialogBoxParamW(GetModuleHandleW(nullptr),
			MAKEINTRESOURCEW(IDD_SESSION_EXECUTION_APPROVAL), DialogOwner(m_sessionHost),
			executionApprovalProcedure, reinterpret_cast<LPARAM>(&approval));
		if (approval.cancelled)
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		if (approval.timedOut || std::chrono::steady_clock::now() >= approval.expires)
			return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
		if (choice == -1)
			return E_FAIL;
		return choice == IDYES ? S_OK : S_FALSE;
	});
	m_executionApproval = nullptr;
	return result;
}

void RDSServerSessionController::cancelExecutionApproval()
{
	if (m_executionApproval == nullptr)
		return;
	m_executionApproval->cancelled = true;
	if (m_executionApproval->window != nullptr)
		PostMessageW(m_executionApproval->window, WM_COMMAND, IDNO, 0);
}

INT_PTR CALLBACK RDSServerSessionController::executionApprovalProcedure(
	HWND window, UINT message, WPARAM word, LPARAM parameter)
{
	auto updateTitleCountdown = [](HWND dlg, RDSExecutionApproval *approval)
	{
		if (approval == nullptr || approval->title == nullptr)
			return;
		const auto now = std::chrono::steady_clock::now();
		const auto remainingMs = approval->expires > now
			? std::chrono::duration_cast<std::chrono::milliseconds>(approval->expires - now).count()
			: 0LL;
		const int remainingSeconds = static_cast<int>((remainingMs + 999LL) / 1000LL);
		if (remainingSeconds != approval->lastDisplayedSeconds)
		{
			approval->lastDisplayedSeconds = remainingSeconds;
			const std::wstring titled = std::wstring(approval->title)
				+ L"（剩余 " + std::to_wstring(remainingSeconds) + L" 秒）";
			SetWindowTextW(dlg, titled.c_str());
		}
	};
	if (message == WM_INITDIALOG)
	{
		auto *approval = reinterpret_cast<RDSExecutionApproval *>(parameter);
		approval->window = window;
		SetWindowLongPtrW(window, DWLP_USER, parameter);
		updateTitleCountdown(window, approval);
		SetDlgItemTextW(window, IDC_SESSION_EXECUTION_PROMPT, approval->prompt->c_str());
		SendDlgItemMessageW(window, IDC_SESSION_EXECUTION_PROMPT, EM_SETSEL, 0, 0);
		if (approval->cancelled || SetTimer(window, 1, 250, nullptr) == 0)
			EndDialog(window, IDNO);
		SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		SetForegroundWindow(window);
		if (const HWND denyButton = GetDlgItem(window, IDNO))
			SetFocus(denyButton);
		return FALSE;
	}
	auto *approval = reinterpret_cast<RDSExecutionApproval *>(GetWindowLongPtrW(window, DWLP_USER));
	if (approval == nullptr)
		return FALSE;
	if (message == WM_TIMER && word == 1)
	{
		if (approval->cancelled)
		{
			EndDialog(window, IDNO);
			return TRUE;
		}
		if (std::chrono::steady_clock::now() >= approval->expires)
		{
			approval->timedOut = true;
			EndDialog(window, IDNO);
			return TRUE;
		}
		updateTitleCountdown(window, approval);
		return TRUE;
	}
	const WORD button = LOWORD(word);
	if (message == WM_CLOSE || (message == WM_COMMAND && (button == IDYES || button == IDNO || button == IDCANCEL)))
	{
		EndDialog(window, message == WM_COMMAND && button == IDYES ? IDYES : IDNO);
		return TRUE;
	}
	if (message == WM_DESTROY)
	{
		KillTimer(window, 1);
		approval->window = nullptr;
	}
	return FALSE;
}

void RDSServerSessionController::runCommandTask(
	RDSRelaySessionId sessionId,
	std::uint64_t requestId,
	RDSCommandOffer offer)
{
	std::vector<std::uint8_t> output;
	RDSCommandResult commandResult;
	const HRESULT runResult = m_commandRunner.run(
		offer.command,
		offer.timeoutSeconds,
		&m_commandCancelRequested,
		&output,
		&commandResult);
	if (!m_commandCanReply.load())
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		m_commandActive = false;
		m_commandSessionId = RDSRelaySessionId();
		m_commandRequestId = 0;
		return;
	}
	if (FAILED(runResult))
	{
		commandResult.status = RDSCommandCompletionStatus::FailedCommandCompletionStatus;
		std::vector<std::uint8_t> errorPayload;
		EncodeTaskText(L"command process could not be started or monitored", &errorPayload);
		m_connection->sendTaskMessage(
			RDSRelayMessageType::TaskErrorRelayMessageType,
			requestId,
			sessionId,
			errorPayload);
	}
	for (std::size_t offset = 0; offset < output.size(); offset += TASK_MAXIMUM_TEXT_BYTES)
	{
		const std::size_t length = (std::min)(TASK_MAXIMUM_TEXT_BYTES, output.size() - offset);
		std::vector<std::uint8_t> chunk(output.begin() + offset, output.begin() + offset + length);
		if (m_connection->sendTaskMessage(
			RDSRelayMessageType::CommandOutputRelayMessageType,
			requestId,
			sessionId,
			chunk) != ERROR_SUCCESS)
			break;
	}
	std::vector<std::uint8_t> resultPayload;
	if (EncodeCommandResult(commandResult, &resultPayload)
		== RDSTaskDecodeResult::SuccessTaskDecodeResult)
	{
		m_connection->sendTaskMessage(
			RDSRelayMessageType::CommandResultRelayMessageType,
			requestId,
			sessionId,
			resultPayload);
	}
	AppendTaskAuditRecord(
		L"server",
		L"command-finished",
		sessionId,
		requestId,
		std::to_wstring(static_cast<unsigned int>(commandResult.status)));
	m_commandCanReply.store(false);
	std::lock_guard<std::mutex> lock(m_commandMutex);
	m_commandActive = false;
	m_commandSessionId = RDSRelaySessionId();
	m_commandRequestId = 0;
}

void RDSServerSessionController::runTerminalTask(
	RDSRelaySessionId sessionId,
	std::uint64_t requestId,
	std::uint32_t timeoutSeconds)
{
	if (m_terminalCanReply.load() && m_connection != nullptr)
	{
		std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> hostName{};
		DWORD hostLen = static_cast<DWORD>(hostName.size());
		const bool hasHost = GetComputerNameW(hostName.data(), &hostLen) != FALSE && hostLen > 0;
		std::array<wchar_t, 256> userName{};
		DWORD userLen = static_cast<DWORD>(userName.size());
		const bool hasUser = GetUserNameW(userName.data(), &userLen) != FALSE && userLen > 1;
		const std::wstring identity = (hasHost ? std::wstring(hostName.data(), hostLen) : L"REMOTE")
			+ L"\\" + (hasUser ? std::wstring(userName.data(), userLen - 1U) : L"USER");
		const std::wstring banner = L"[远端 " + identity + L" | CMD]\r\n";
		const int oemLen = WideCharToMultiByte(CP_OEMCP, 0, banner.data(), static_cast<int>(banner.size()), nullptr, 0, nullptr, nullptr);
		if (oemLen > 0)
		{
			std::vector<std::uint8_t> oem(static_cast<std::size_t>(oemLen));
			if (WideCharToMultiByte(CP_OEMCP, 0, banner.data(), static_cast<int>(banner.size()),
				reinterpret_cast<char *>(oem.data()), oemLen, nullptr, nullptr) == oemLen)
			{
				(void)m_connection->sendTaskMessage(
					RDSRelayMessageType::TerminalOutputRelayMessageType,
					requestId,
					sessionId,
					oem);
			}
		}
	}
	RDSCommandResult terminalResult;
	const HRESULT runResult = m_terminalRunner.run(
		timeoutSeconds,
		&m_terminalCancelRequested,
		[this, &sessionId, requestId](const std::vector<std::uint8_t> &output) {
			return m_terminalCanReply.load()
				&& m_connection != nullptr
				&& m_connection->sendTaskMessage(
					RDSRelayMessageType::TerminalOutputRelayMessageType,
					requestId,
					sessionId,
					output) == ERROR_SUCCESS;
		},
		&terminalResult);
	if (!m_terminalCanReply.load())
	{
		std::lock_guard<std::mutex> lock(m_terminalMutex);
		m_terminalActive = false;
		m_terminalSessionId = RDSRelaySessionId();
		m_terminalRequestId = 0;
		return;
	}
	if (FAILED(runResult))
		terminalResult.status = RDSCommandCompletionStatus::FailedCommandCompletionStatus;
	std::vector<std::uint8_t> resultPayload;
	if (EncodeCommandResult(terminalResult, &resultPayload)
		== RDSTaskDecodeResult::SuccessTaskDecodeResult)
	{
		m_connection->sendTaskMessage(
			RDSRelayMessageType::TerminalResultRelayMessageType,
			requestId,
			sessionId,
			resultPayload);
	}
	AppendTaskAuditRecord(
		L"server",
		L"terminal-finished",
		sessionId,
		requestId,
		std::to_wstring(static_cast<unsigned int>(terminalResult.status)));
	m_terminalCanReply.store(false);
	std::lock_guard<std::mutex> lock(m_terminalMutex);
	m_terminalActive = false;
	m_terminalSessionId = RDSRelaySessionId();
	m_terminalRequestId = 0;
}

void RDSServerSessionController::stop()
{
	cancelExecutionApproval();
	m_pendingRdpBatch.reset();
	m_whiteboard.close();
	stopRemoteAudioCapture();
	(void)stopRecording();
	m_terminalCancelRequested.store(true);
	m_terminalCanReply.store(false);
	if (m_terminalWorker.joinable())
		m_terminalWorker.join();
	m_commandCancelRequested.store(true);
	m_commandCanReply.store(false);
	if (m_commandWorker.joinable())
		m_commandWorker.join();
	for (auto &participant : m_participants)
	{
		if (participant.second.bridge)
			participant.second.bridge->stop();
		if (participant.second.fileTasks)
			participant.second.fileTasks->stop();
		if (participant.second.stream)
			participant.second.stream->shutdown();
		if (participant.second.kcpSession)
			participant.second.kcpSession->stop();
	}
	m_sharingIdleCloseDeadline = {};
	m_sharing.close();
	m_participants.clear();
	m_pendingSecureSessions.clear();
	m_pendingTransports.clear();
	m_recoveringSessions.clear();
	m_controllerSessionId = RDSRelaySessionId();
	m_displayOptionsSessionId = RDSRelaySessionId();
	m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	m_connection = nullptr;
	m_terminalActive = false;
	m_terminalSessionId = RDSRelaySessionId();
	m_terminalRequestId = 0;
	m_seenTaskIds.clear();
}

void RDSServerSessionController::resize(int width, int height)
{
	UNREFERENCED_PARAMETER(width);
	UNREFERENCED_PARAMETER(height);
}

bool RDSServerSessionController::supportsControlToggle() const
{
	return true;
}

HRESULT RDSServerSessionController::toggleControl(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (status == nullptr || nextButtonLabel == nullptr)
		return E_POINTER;
	if (m_connection == nullptr)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);

	if (m_controllerSessionId != RDSRelaySessionId())
	{
		const auto controller = m_participants.find(m_controllerSessionId);
		if (controller == m_participants.end())
		{
			discardPendingRdpBatch();
			m_controllerSessionId = RDSRelaySessionId();
			m_whiteboard.close();
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		}
		int changedAttendees = 0;
		HRESULT result = m_sharing.setAttendeeControlLevel(
			controller->second.name,
			CTRL_LEVEL_VIEW,
			&changedAttendees);
		if (FAILED(result))
			return result;
		discardPendingRdpBatch();
		const int sendResult = m_connection->sendControlMessage(
			RDSRelayMessageType::ControlRevokedRelayMessageType,
			m_controllerSessionId);
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
		m_whiteboard.close();
		m_whiteboardSessionId = RDSRelaySessionId();
		m_sharing.resetWhiteboardAttendee();
		m_sharing.onControlEnded();
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		*status = controller->second.name + L" control revoked; all viewers are view-only.";
		*nextButtonLabel = L"Approve request";
		return S_OK;
	}

	for (auto &participant : m_participants)
	{
		if (participant.second.controlPending)
			return grantControl(participant.first, status, nextButtonLabel);
	}
	return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

HRESULT RDSServerSessionController::grantControl(
	RDSRelaySessionId sessionId,
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	const auto participant = m_participants.find(sessionId);
	if (participant == m_participants.end() || !participant->second.readiness.isStreaming()
		|| !participant->second.controlPending || m_controllerSessionId != RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_remoteInputPaused)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	int changedAttendees = 0;
	const HRESULT result = m_sharing.setAttendeeControlLevel(
		participant->second.name, CTRL_LEVEL_INTERACTIVE, &changedAttendees);
	if (SUCCEEDED(result) && !m_remoteInputPaused)
		(void)m_sharing.setHostCursorHidden(true);
	const int sendResult = SUCCEEDED(result)
		? m_connection->sendControlMessage(RDSRelayMessageType::ControlGrantedRelayMessageType, sessionId)
		: ERROR_SUCCESS;
	if (FAILED(result) || sendResult != ERROR_SUCCESS)
	{
		int revertedAttendees = 0;
		if (changedAttendees != 0 && FAILED(m_sharing.setAttendeeControlLevel(
			participant->second.name, CTRL_LEVEL_VIEW, &revertedAttendees)))
		{
			m_connection->closeSession(sessionId);
			onParticipantDisconnected(sessionId);
		}
		return FAILED(result) ? result : HRESULT_FROM_WIN32(sendResult);
	}
	participant->second.controlPending = false;
	m_controllerSessionId = sessionId;
	m_displayOptionsSessionId = sessionId;
	m_controlLeaseExpires = participant->second.deviceAccess
		? std::chrono::steady_clock::time_point()
		: std::chrono::steady_clock::now() + m_controlLeaseDuration;
	++m_controlGeneration;
	applyLegacyQueueTargets();
	(void)m_sharing.sendBatchGrant(m_controlGeneration);
	if (m_sharing.isHostCursorHidden())
	{
		(void)m_sharing.sendDisplayOption(RDSDisplayOptionOperation::HideHostCursorDisplayOption);
		m_sharing.syncHostCursorShape();
	}
	sendHostDisplayStatus();
	*status = participant->second.name + L" is the only interactive controller.";
	*nextButtonLabel = L"Revoke control";
	return S_OK;
}

void RDSServerSessionController::settleInitialDeviceControl(
	RDSRelaySessionId sessionId,
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	const bool busy = m_controllerSessionId != RDSRelaySessionId();
	if (!busy && !m_requireControlApproval)
	{
		m_participants.at(sessionId).controlPending = true;
		std::wstring decision;
		if (SUCCEEDED(grantControl(sessionId, &decision, nextButtonLabel)))
		{
			*status += L" Keyboard and mouse control granted.";
			return;
		}
		const auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end())
		{
			*status = ParticipantName(sessionId) + L" keyboard and mouse grant failed; session closed.";
			return;
		}
		participant->second.controlPending = false;
	}

	const int sent = m_connection->sendControlMessage(RDSRelayMessageType::ControlDeniedRelayMessageType, sessionId);
	if (sent != ERROR_SUCCESS)
	{
		m_connection->closeSession(sessionId);
		onParticipantDisconnected(sessionId);
		*status = ParticipantName(sessionId) + L" control decision could not be delivered; session closed.";
		return;
	}
	if (busy)
		*status += L" Another viewer has keyboard and mouse control. This viewer is view-only.";
	else if (m_requireControlApproval)
		*status += L" 已按本机安全策略保持仅观看，需远控端点击「申请控制」并经本机弹窗同意后方可操作键鼠。";
	else
		*status += L" Windows did not grant keyboard and mouse control. This viewer is view-only.";
}

HRESULT RDSServerSessionController::recoverTransport(
	const RDSRelaySessionId &sessionId,
	RDSTransportFailureReason reason,
	std::wstring *status)
{
	onParticipantDisconnected(sessionId);
	if (m_sharingIdleCloseDeadline != std::chrono::steady_clock::time_point{})
	{
		// Abnormal transport failure: recycle Win7/8 sharing session cleanly instead of holding it warm.
		m_sharingIdleCloseDeadline = {};
		m_sharing.close();
	}
	if (m_deviceAccessBinding != RDSSha256Digest{})
	{
		m_connection->closeSession(sessionId);
		*status = ParticipantName(sessionId) + L" 的桌面数据通道未连通。请检查两端至中继的 UDP 端口，然后重新连接。";
		return S_OK;
	}
	const int result = m_connection->requestTlsFallback(sessionId, reason);
	if (result != ERROR_SUCCESS)
	{
		m_connection->closeSession(sessionId);
		*status = ParticipantName(sessionId) + L" [Transport Failed] Fallback unavailable or disabled; session closed.";
		return S_OK;
	}
	m_recoveringSessions[sessionId] = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	*status = ParticipantName(sessionId) + L" [Recovering] KCP stopped; requesting a new TLS/TCP session.";
	return S_OK;
}

HRESULT RDSServerSessionController::pollDirectoryLists(std::wstring *status)
{
	for (auto it = m_directoryLists.begin(); it != m_directoryLists.end();)
	{
		if (it->response.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		{
			++it;
			continue;
		}
		auto completed = std::move(*it);
		it = m_directoryLists.erase(it);
		const auto participant = m_participants.find(completed.sessionId);
		if (m_connection == nullptr || participant == m_participants.end()
			|| completed.owner.lock() != participant->second.fileTasks)
			continue;
		std::vector<std::uint8_t> payload;
		try
		{
			payload = completed.response.get();
		}
		catch (const std::exception &)
		{
			return SendTaskFailure(m_connection, completed.requestId, completed.sessionId, L"读取已授权目录时发生错误。", status);
		}
		if (payload.empty())
			return SendTaskFailure(m_connection, completed.requestId, completed.sessionId, L"授权目录已不可用或无法读取。", status);
		const int result = m_connection->sendTaskMessage(RDSRelayMessageType::FileListResultRelayMessageType,
			completed.requestId, completed.sessionId, payload);
		if (result != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(result);
		AppendTaskAuditRecord(L"server", L"file-list-returned", completed.sessionId, completed.requestId, L"approved-root");
		*status = L"已返回授权目录中的文件列表。";
		return S_OK;
	}
	return S_FALSE;
}

HRESULT RDSServerSessionController::updateControlLease(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (status == nullptr || nextButtonLabel == nullptr)
		return E_POINTER;
	updateWhiteboard();
	drainPendingAudio();
	if (m_recordingPending && !m_screenRecorder.isRecording())
	{
		const HRESULT stopped = stopRecording();
		*status = FAILED(stopped)
			? L"录屏已中断，请检查目标磁盘空间和写入权限。错误码 " + std::to_wstring(static_cast<unsigned long>(stopped))
			: L"录屏已结束。";
		return FAILED(stopped) ? stopped : S_OK;
	}
	const auto pollNow = std::chrono::steady_clock::now();
	std::uint64_t controllerQueue = 0;
	bool hasControllerQueue = false;
	std::uint64_t maxOtherQueue = 0;
	bool slowViewerEmergency = false;
	for (auto &entry : m_participants)
	{
		auto &participant = entry.second;
		if (!participant.readiness.isStreaming())
			continue;
		std::uint64_t peerQueue = 0ULL;
		std::size_t streamPendingBytes = 0U;
		std::uint64_t kcpRttMs = 60ULL;
		const std::uint64_t bridgeWriteStalledMs = participant.bridge
			? participant.bridge->currentWriteStalledMilliseconds() : 0ULL;
		if (participant.kcpSession)
		{
			const auto metrics = participant.kcpSession->metrics();
			if (metrics.kcp.smoothedRttMilliseconds > 0)
				kcpRttMs = static_cast<std::uint64_t>(metrics.kcp.smoothedRttMilliseconds);
			streamPendingBytes = participant.stream
				? participant.stream->pendingWriteBytes() : 0U;
			const std::uint64_t bridgeBlockedMs = participant.bridge
				? (std::max)(participant.bridge->currentSendBlockedMilliseconds(), bridgeWriteStalledMs)
				: 0ULL;
			peerQueue = ComputeParticipantSendQueueMs(metrics, streamPendingBytes, bridgeBlockedMs);
		}
		else if (participant.bridge)
		{
			peerQueue = (std::max)(
				participant.bridge->currentSendBlockedMilliseconds(),
				bridgeWriteStalledMs);
		}
		else if (participant.stream)
		{
			streamPendingBytes = participant.stream->pendingWriteBytes();
			peerQueue = (static_cast<std::uint64_t>(streamPendingBytes) * 1000ULL) / (256ULL * 1024ULL);
		}
		// Detect backlog accumulating inside rdpsharercom.dll / mstscax.dll beyond KCP's own
		// shallow staging buffer (e.g. legacy 16bpp full-screen video feeding faster than wire rate).
		// Snap back immediately once local send queues stay empty for 350 ms.
		if (peerQueue < 25ULL && bridgeWriteStalledMs == 0ULL)
		{
			if (participant.lowQueueSince == std::chrono::steady_clock::time_point{})
				participant.lowQueueSince = pollNow;
			else if (pollNow - participant.lowQueueSince >= std::chrono::milliseconds(350))
				participant.lastClientChannelLagMs = 0ULL;
		}
		else
		{
			participant.lowQueueSince = {};
		}
		if (participant.lastClientChannelLagMs > 0ULL
			&& participant.lastClientLagAt != std::chrono::steady_clock::time_point{}
			&& (pollNow - participant.lastClientLagAt) <= std::chrono::seconds(4))
		{
			const std::uint64_t baselineLag = kcpRttMs + 80ULL;
			const std::uint64_t excessLag = participant.lastClientChannelLagMs > baselineLag
				? (participant.lastClientChannelLagMs - baselineLag) : 0ULL;
			if (m_sharing.isLegacyViewerMode() || excessLag >= 350ULL)
				peerQueue = (std::max)(peerQueue, excessLag);
		}
		if (entry.first == m_controllerSessionId)
		{
			controllerQueue = peerQueue;
			hasControllerQueue = true;
		}
		else
		{
			maxOtherQueue = (std::max)(maxOtherQueue, peerQueue);
			if (streamPendingBytes >= 512U * 1024U || peerQueue >= 800ULL)
				slowViewerEmergency = true;
		}
	}
	// Follow the interactive controller normally, but engage protective pacing if any
	// concurrent viewer is deeply backed up so its transport stream cannot overflow and drop.
	const std::uint64_t queuedMilliseconds = hasControllerQueue
		? (slowViewerEmergency ? (std::max)(controllerQueue, maxOtherQueue) : controllerQueue)
		: maxOtherQueue;
	m_sharing.updateCapturePacing(queuedMilliseconds);
	m_sharing.syncHostCursorShape();
	if (!m_audioAttendees.empty() && !m_pendingAudioPacket.empty())
		drainPendingAudio();
	const auto now = std::chrono::steady_clock::now();
	if (m_sharingIdleCloseDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_sharingIdleCloseDeadline)
	{
		bool hasDesktopParticipant = false;
		for (const auto &remaining : m_participants)
		{
			if (!remaining.second.fileOnly && !remaining.second.terminalOnly)
			{
				hasDesktopParticipant = true;
				break;
			}
		}
		m_sharingIdleCloseDeadline = {};
		if (!hasDesktopParticipant)
			stopRemoteAudioCapture();
		if (!hasDesktopParticipant && m_pendingTransports.empty()
			&& m_recoveringSessions.empty() && !m_screenRecorder.isRecording())
		{
			m_sharing.close();
		}
	}
	for (auto pending = m_pendingSecureSessions.begin(); pending != m_pendingSecureSessions.end();)
	{
		if (pending->second.expires != std::chrono::steady_clock::time_point()
			&& now >= pending->second.expires)
		{
			m_connection->closeSession(pending->first);
			pending = m_pendingSecureSessions.erase(pending);
		}
		else
		{
			++pending;
		}
	}
	for (auto recovery = m_recoveringSessions.begin(); recovery != m_recoveringSessions.end(); ++recovery)
	{
		if (now < recovery->second)
			continue;
		m_connection->closeSession(recovery->first);
		*status = ParticipantName(recovery->first) + L" [Recovery Failed] Session restart timed out; session closed.";
		m_recoveringSessions.erase(recovery);
		*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
		return S_OK;
	}
	const bool controlLeaseExpired = m_controllerSessionId != RDSRelaySessionId()
		&& m_controlLeaseExpires != std::chrono::steady_clock::time_point()
		&& now >= m_controlLeaseExpires;
	if (m_pendingRdpBatch && m_executionApproval == nullptr && !m_remoteInputPaused)
	{
		auto batch = std::move(*m_pendingRdpBatch);
		m_pendingRdpBatch.reset();
		if (m_connection != nullptr && m_participants.find(batch.sessionId) != m_participants.end())
		{
			RDSCommandOffer offer;
			offer.command = std::move(batch.request.command);
			const HRESULT result = handleCommandOffer(m_connection, batch.request.requestId,
				batch.sessionId, offer, batch.request.controlGeneration, status);
			*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
			return result;
		}
	}
	if (!controlLeaseExpired)
	{
		const HRESULT transportResult = updatePendingTransports(status);
		if (transportResult != S_FALSE)
		{
			*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId()
				? L"Approve request" : L"Revoke control";
			return transportResult;
		}
		for (auto &participant : m_participants)
		{
			// Check KCP failure before loopback bridge failure so KCP->TLS fallback runs
			// instead of being masked by the downstream bridge close.
			if (participant.second.kcpSession
				&& participant.second.kcpSession->state() == RDSKcpUdpSessionState::FailedKcpUdpSessionState)
			{
				const RDSRelaySessionId sessionId = participant.first;
				const HRESULT result = recoverTransport(
					sessionId, RDSTransportFailureReason::SocketTransportFailureReason, status);
				*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
				return result;
			}
			if (participant.second.bridge)
			{
				const HRESULT result = participant.second.bridge->result();
				if (FAILED(result))
				{
					const RDSRelaySessionId sessionId = participant.first;
					*status = RdpFailure(L"Local RDP bridge closed", result);
					m_connection->closeSession(sessionId);
					onParticipantDisconnected(sessionId);
					if (m_sharingIdleCloseDeadline != std::chrono::steady_clock::time_point{})
					{
						m_sharingIdleCloseDeadline = {};
						m_sharing.close();
					}
					*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
					return S_OK;
				}
			}
			if (participant.second.fileOnly || participant.second.terminalOnly)
				continue;
			if (participant.second.readiness.hasExpired(now))
			{
				const RDSRelaySessionId sessionId = participant.first;
				m_connection->closeSession(sessionId);
				onParticipantDisconnected(sessionId);
				if (m_sharingIdleCloseDeadline != std::chrono::steady_clock::time_point{})
				{
					m_sharingIdleCloseDeadline = {};
					m_sharing.close();
				}
				*status = ParticipantName(sessionId) + L" [Viewer Failed] Authentication timed out; session closed.";
				*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
				return S_OK;
			}
			if (participant.second.readiness.isViewerReady() && !participant.second.readiness.isStreaming())
			{
				int changedAttendees = 0;
				if (FAILED(m_sharing.setAttendeeControlLevel(
					participant.second.name, CTRL_LEVEL_VIEW, &changedAttendees)))
					continue;
				std::vector<std::uint8_t> payload;
				if (!participant.second.readiness.markStreaming(&payload))
					continue;
				const int sendResult = m_connection->sendTaskMessage(
					RDSRelayMessageType::StreamingRelayMessageType, TRANSPORT_READY_REQUEST_ID,
					participant.first, payload);
				if (sendResult != ERROR_SUCCESS)
				{
					const RDSRelaySessionId sessionId = participant.first;
					m_connection->closeSession(sessionId);
					onParticipantDisconnected(sessionId);
					*status = ParticipantName(sessionId) + L" [Viewer Failed] Streaming acknowledgement failed.";
				}
				else
				{
					*status = participant.second.name + (participant.second.kcpSession
						? L" [Streaming: KCP/AEAD]"
						: L" [Streaming: TLS/TCP]");
					if (!participant.second.peerFingerprint.empty())
					{
						if (!participant.second.deviceAccess
							&& FAILED(RememberTrustedDevice(true, participant.second.peerFingerprint)))
							*status += L" Device trust record could not be saved.";
						participant.second.peerFingerprint.clear();
					}
					if (m_displayOptionsSessionId == RDSRelaySessionId())
						m_displayOptionsSessionId = participant.first;
					sendHostDisplayStatus();
					if (participant.second.deviceAccess)
						settleInitialDeviceControl(participant.first, status, nextButtonLabel);
					else
						*status += L" Authenticated RDP attendee is view-only.";
				}
				*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId()
					? L"Approve request" : L"Revoke control";
				return S_OK;
			}
			if (!participant.second.kcpSession)
				continue;
			const RDSKcpUdpSessionMetrics metrics =
				participant.second.kcpSession->metrics();
			if (metrics.state == participant.second.reportedKcpState)
				continue;
			participant.second.reportedKcpState = metrics.state;
			*status = KcpStateStatus(participant.second.name, metrics);
			*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId()
				? L"Approve request"
				: L"Revoke control";
			return S_OK;
		}
		for (auto &participant : m_participants)
		{
			const auto files = participant.second.fileTasks;
			if (!files)
				continue;
			const HRESULT fileResult = files->pollPreparation(status);
			if (fileResult != S_FALSE)
			{
				*nextButtonLabel = m_controllerSessionId == RDSRelaySessionId() ? L"Approve request" : L"Revoke control";
				return fileResult;
			}
		}
	}
	if (!controlLeaseExpired)
		return pollDirectoryLists(status);

	const auto controller = m_participants.find(m_controllerSessionId);
	if (controller == m_participants.end())
	{
		discardPendingRdpBatch();
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
		m_whiteboard.close();
		m_whiteboardSessionId = RDSRelaySessionId();
		m_sharing.resetWhiteboardAttendee();
		m_sharing.resetDisplayOptionsAttendee();
		return S_FALSE;
	}

	int changedAttendees = 0;
	HRESULT result = m_sharing.setAttendeeControlLevel(
		controller->second.name,
		CTRL_LEVEL_VIEW,
		&changedAttendees);
	if (FAILED(result))
		return result;
	discardPendingRdpBatch();
	const int sendResult = m_connection->sendControlMessage(
		RDSRelayMessageType::ControlRevokedRelayMessageType,
		m_controllerSessionId);
	m_controllerSessionId = RDSRelaySessionId();
	m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	m_whiteboard.close();
	m_whiteboardSessionId = RDSRelaySessionId();
	m_sharing.resetWhiteboardAttendee();
	m_sharing.onControlEnded();
	if (sendResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(sendResult);

	*status = controller->second.name + L" control lease expired; all viewers are view-only.";
	*nextButtonLabel = L"Approve request";
	return S_OK;
}

bool RDSServerSessionController::supportsCommandSubmission() const
{
	return false;
}

HRESULT RDSServerSessionController::submitCommand(
	const std::wstring &command,
	std::wstring *status)
{
	UNREFERENCED_PARAMETER(command);
	UNREFERENCED_PARAMETER(status);
	return E_ACCESSDENIED;
}

HRESULT RDSServerSessionController::chooseFileRecipient(RDSRelaySessionId *recipient, std::wstring *status)
{
	std::vector<RDSRelaySessionId> candidates;
	for (const auto &entry : m_participants)
	{
		const auto &participant = entry.second;
		if (participant.fileTasks && (participant.fileOnly || participant.terminalOnly || participant.readiness.isStreaming()))
			candidates.push_back(entry.first);
	}
	if (candidates.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_CONNECTED);
	if (candidates.size() == 1)
	{
		*recipient = candidates.front();
		return S_OK;
	}
	const HRESULT chosen = withRemoteInputPaused([&]()
	{
		const HWND owner = DialogOwner(m_sessionHost);
		if (owner == nullptr)
			return E_HANDLE;
		const HMENU menu = CreatePopupMenu();
		if (menu == nullptr)
			return E_OUTOFMEMORY;
		AppendMenuW(menu, MF_STRING | MF_DISABLED, 0, L"选择接收设备");
		for (std::size_t index = 0; index < candidates.size(); ++index)
		{
			std::wstring label = ParticipantName(candidates[index]);
			if (candidates[index] == m_controllerSessionId)
				label += L"（正在控制）";
			AppendMenuW(menu, MF_STRING, index + 1, label.c_str());
		}
		POINT position{};
		GetCursorPos(&position);
		const auto selection = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
			position.x, position.y, 0, owner, nullptr);
		DestroyMenu(menu);
		if (selection <= 0 || static_cast<std::size_t>(selection) > candidates.size())
			return S_FALSE;
		*recipient = candidates[static_cast<std::size_t>(selection) - 1];
		return S_OK;
	});
	if (chosen == S_FALSE)
		*status = L"已取消选择文件接收方。";
	return chosen;
}

HRESULT RDSServerSessionController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	RDSRelaySessionId recipient{};
	const HRESULT selected = chooseFileRecipient(&recipient, status);
	if (selected != S_OK)
		return selected;
	const auto participant = m_participants.find(recipient);
	if (participant == m_participants.end() || !participant->second.fileTasks)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	return participant->second.fileTasks->offerFile(path, status);
}

bool RDSServerSessionController::supportsApplicationAction(
	RDSApplicationAction action) const
{
	return action == RDSApplicationAction::CycleSharedDisplayApplicationAction
		|| action == RDSApplicationAction::RefreshSharedDisplayApplicationAction
		|| action == RDSApplicationAction::ToggleRecordingApplicationAction
		|| action == RDSApplicationAction::OfferBackupApplicationAction
		|| action == RDSApplicationAction::CancelFileTasksApplicationAction
		|| action == RDSApplicationAction::CancelExecutionApplicationAction;
}

HRESULT RDSServerSessionController::stopRecording()
{
	if (!m_recordingPending)
		return S_FALSE;
	const HRESULT result = m_screenRecorder.stop();
	m_recordingPending = false;
	AppendTaskAuditRecord(L"server", L"recording-stopped", m_recordingSessionId,
		m_recordingAuditId, SUCCEEDED(result) ? L"completed" : L"failed");
	return result;
}

HRESULT RDSServerSessionController::performApplicationAction(
	RDSApplicationAction action,
	const std::wstring &argument,
	std::wstring *status)
{
	UNREFERENCED_PARAMETER(argument);
	if (status == nullptr)
		return E_POINTER;
	if (action == RDSApplicationAction::CancelExecutionApplicationAction)
	{
		bool stopping = m_executionApproval != nullptr;
		cancelExecutionApproval();
		{
			std::lock_guard<std::mutex> lock(m_commandMutex);
			if (m_commandActive && m_commandCanReply.load())
			{
				m_commandCancelRequested.store(true);
				stopping = true;
			}
		}
		{
			std::lock_guard<std::mutex> lock(m_terminalMutex);
			if (m_terminalActive && m_terminalCanReply.load())
			{
				m_terminalCancelRequested.store(true);
				stopping = true;
			}
		}
		*status = stopping ? L"Stopping the active command or terminal." : L"No active command or terminal.";
		return S_OK;
	}
	if (action == RDSApplicationAction::CancelFileTasksApplicationAction)
	{
		for (auto &participant : m_participants)
		{
			if (participant.second.fileTasks)
				participant.second.fileTasks->cancel(status);
		}
		if (m_participants.empty())
			*status = L"No active file or backup tasks.";
		return S_OK;
	}
	if (action == RDSApplicationAction::OfferBackupApplicationAction)
	{
		const std::size_t separator = argument.find(L'\n');
		if (separator == std::wstring::npos || separator == 0
			|| separator + 1U >= argument.size())
			return E_INVALIDARG;
		const std::wstring sourceDirectory = argument.substr(0, separator);
		const std::wstring archivePath = argument.substr(separator + 1U);
		RDSRelaySessionId recipient{};
		const HRESULT selected = chooseFileRecipient(&recipient, status);
		if (selected != S_OK)
			return selected;
		const auto participant = m_participants.find(recipient);
		if (participant == m_participants.end() || !participant->second.fileTasks)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		return participant->second.fileTasks->offerBackup(sourceDirectory, archivePath, status);
	}
	if (action == RDSApplicationAction::ToggleRecordingApplicationAction)
	{
		if (m_recordingPending)
		{
			const HRESULT result = stopRecording();
			if (FAILED(result))
			{
				*status = L"录屏已中断，无法完成 AVI 文件写入。";
				return result;
			}
			*status = L"录屏已停止，AVI 文件已保存。";
			return S_OK;
		}
		if (argument.empty())
			return E_INVALIDARG;
		if (!confirmLocalAction(
				L"Record the currently shared desktop region to the selected AVI file? "
				L"Recording remains visible in the application status and can be stopped "
				L"from the Tools menu.",
				L"Start visible session recording",
				MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2))
			return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		RECT bounds = {};
		HRESULT result = ensureSharingOpen(false);
		if (SUCCEEDED(result))
			result = m_sharing.getSharedDesktopRect(&bounds);
		if (FAILED(result))
			return result;
		result = m_screenRecorder.start(argument, bounds, 8, true);
		if (FAILED(result))
			return result;
		m_recordingSessionId = m_controllerSessionId;
		++m_recordingAuditId;
		m_recordingPending = true;
		*status = L"正在录制共享桌面，可在工具菜单中停止录屏。";
		AppendTaskAuditRecord(
			L"server",
			L"recording-started",
			m_recordingSessionId,
			m_recordingAuditId,
			L"active");
		return S_OK;
	}
	std::wstring display;
	HRESULT result = E_NOTIMPL;
	if (action == RDSApplicationAction::CycleSharedDisplayApplicationAction)
	{
		result = ensureSharingOpen(false);
		if (SUCCEEDED(result))
			result = m_sharing.selectNextSharedDisplay(&display);
	}
	else if (action == RDSApplicationAction::RefreshSharedDisplayApplicationAction)
	{
		if (!m_sharing.isOpen())
			return S_FALSE;
		result = m_sharing.refreshSharedDisplay(&display);
	}
	if (FAILED(result))
		return result;
	*status = L"Shared desktop region: " + display + L".";
	return S_OK;
}
}
