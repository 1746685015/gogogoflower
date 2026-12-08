/*
 * File: client_session_controller.cpp
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Implement the Client Relay-backed RDP session lifecycle.
 * SPDX-License-Identifier: MIT
 */

#include "app/client_session_controller.h"

#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "remote/backup_archive.h"
#include "remote/device_access.h"
#include "remote/diagnostics.h"
#include "remote/invitation_xml.h"
#include "remote/remote_file_browser.h"
#include "remote/task_audit.h"
#include "remote/task_protocol.h"
#include "remote/trusted_device_store.h"

namespace
{
constexpr std::uint64_t KEY_EXCHANGE_REQUEST_ID = 1;
constexpr auto CHANNEL_PROBE_TIMEOUT = std::chrono::seconds(8);
constexpr auto CHANNEL_PROBE_INTERVAL = std::chrono::seconds(1);

bool IsKeyExchangeMessage(remote::RDSRelayMessageType messageType)
{
	return messageType == remote::RDSRelayMessageType::KeyCommitRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyRevealRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyConfirmationRelayMessageType
		|| messageType == remote::RDSRelayMessageType::KeyRejectRelayMessageType;
}

bool InvitationToWide(
	const std::vector<std::uint8_t> &invitation,
	std::wstring *connectionString)
{
	if (connectionString == nullptr || invitation.empty()
		|| invitation.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return false;

	const char *text = reinterpret_cast<const char *>(invitation.data());
	const int textLength = static_cast<int>(invitation.size());
	const int requiredSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textLength,
		nullptr,
		0);
	if (requiredSize <= 0)
		return false;

	connectionString->resize(static_cast<std::size_t>(requiredSize));
	return MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textLength,
		connectionString->data(),
		requiredSize) == requiredSize;
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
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

std::wstring OemOutputToWide(const std::vector<std::uint8_t> &output)
{
	if (output.empty()
		|| output.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return std::wstring();
	const int requiredSize = MultiByteToWideChar(
		CP_OEMCP,
		0,
		reinterpret_cast<const char *>(output.data()),
		static_cast<int>(output.size()),
		nullptr,
		0);
	if (requiredSize <= 0)
		return L"[command output could not be decoded]";
	std::wstring value(static_cast<std::size_t>(requiredSize), L'\0');
	if (MultiByteToWideChar(
		CP_OEMCP,
		0,
		reinterpret_cast<const char *>(output.data()),
		static_cast<int>(output.size()),
		value.data(),
		requiredSize) != requiredSize)
		return L"[command output could not be decoded]";
	return value;
}

std::wstring DescribeCommandStatus(const remote::RDSCommandResult &result)
{
	switch (result.status)
	{
	case remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus:
		return L"正常完成（退出码 " + std::to_wstring(result.exitCode) + L"）";
	case remote::RDSCommandCompletionStatus::TimedOutCommandCompletionStatus:
		return L"执行超时已自动终止";
	case remote::RDSCommandCompletionStatus::CancelledCommandCompletionStatus:
		return result.exitCode == ERROR_CANCELLED
			? L"已主动关闭或取消"
			: L"已取消（退出码 " + std::to_wstring(result.exitCode) + L"）";
	case remote::RDSCommandCompletionStatus::FailedCommandCompletionStatus:
	default:
		return L"执行失败（退出码 " + std::to_wstring(result.exitCode) + L"）";
	}
}

std::wstring KcpStateStatus(const remote::RDSKcpUdpSessionMetrics &metrics)
{
	std::wostringstream status;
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
}

namespace remote
{
RDSClientSessionController::RDSClientSessionController()
	: m_sessionHost(nullptr)
	, m_connection(nullptr)
	, m_deviceAccessBinding()
	, m_expectedDeviceId()
	, m_deviceAccessSession(false)
	, m_fileOnlySession(false)
	, m_fileExchangeAuthenticated(false)
	, m_fileSessionReady(false)
	, m_fileHandshakeDeadline()
	, m_sessionId()
	, m_viewer()
	, m_loopback(false)
	, m_bridge()
	, m_kcpSession()
	, m_reportedKcpState(RDSKcpUdpSessionState::StoppedKcpUdpSessionState)
	, m_transportReadiness()
	, m_pendingPeerFingerprint()
	, m_pendingDataOfferSessionId()
	, m_pendingDataOffer()
	, m_hasPendingDataOffer(false)
	, m_keyExchange()
	, m_stream()
	, m_controlGranted(false)
	, m_controlPending(false)
	, m_recovering(false)
	, m_recoveryDeadline()
	, m_nextTaskId(1)
	, m_activeCommandTaskId(0)
	, m_activeDiagnosticTaskId(0)
	, m_activeTerminalTaskId(0)
	, m_terminalReady(false)
	, m_activeFileBrowseTaskId(0)
	, m_fileTasks(L"client", false)
{
}

RDSClientSessionController::~RDSClientSessionController()
{
	stop();
	SecureZeroMemory(m_deviceAccessBinding.data(), m_deviceAccessBinding.size());
}

HRESULT RDSClientSessionController::initialize(HWND sessionHost)
{
	if (sessionHost == nullptr)
		return E_INVALIDARG;
	m_sessionHost = sessionHost;
	return S_OK;
}

void RDSClientSessionController::setDeviceAccess(
	const RDSSha256Digest &binding,
	const std::wstring &expectedId)
{
	SecureZeroMemory(m_deviceAccessBinding.data(), m_deviceAccessBinding.size());
	m_deviceAccessBinding = binding;
	m_expectedDeviceId = expectedId;
}

HRESULT RDSClientSessionController::onPaired(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	RDSRdpBackend backend)
{
	if (connection == nullptr || m_sessionHost == nullptr)
		return E_INVALIDARG;
	const bool hasDataOffer = m_hasPendingDataOffer
		&& m_pendingDataOfferSessionId == sessionId;
	const RDSDataOffer dataOffer = m_pendingDataOffer;
	stop();
	m_deviceAccessSession = m_deviceAccessBinding != RDSSha256Digest{};
	m_fileOnlySession = backend == RDSRdpBackend::FilesOnlyRdpBackend;
	if ((m_fileOnlySession && !m_deviceAccessSession) || (m_deviceAccessSession
		&& ((!m_fileOnlySession && !hasDataOffer) || m_expectedDeviceId.empty())))
	{
		connection->closeSession(sessionId);
		return E_ACCESSDENIED;
	}
	m_connection = connection;
	m_sessionId = sessionId;
	m_loopback = backend == RDSRdpBackend::LoopbackRdpBackend;
	m_fileTasks.initialize(GetParent(m_sessionHost), connection, sessionId);
	m_fileTasks.setManagedDestination([this](std::uint64_t requestId, const RDSFileOffer &offer,
		std::wstring *target)
	{
		const auto expectedKind = m_managedPull.directory ? RDSFileOfferKind::FolderFileOfferKind
			: RDSFileOfferKind::ManagedFileOfferKind;
		if (!supportsManagedFiles() || requestId != m_managedPullId || offer.kind != expectedKind
			|| offer.scope != m_managedPull.scope || !offer.folder.empty()
			|| offer.fileName != std::filesystem::path(m_managedPull.source).filename().wstring())
		{
			return E_ACCESSDENIED;
		}
		*target = (std::filesystem::path(m_managedPull.destination) / offer.fileName).wstring();
		return S_OK;
	});
	if (m_fileOnlySession)
	{
		m_fileHandshakeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(TRANSPORT_READY_TIMEOUT_SECONDS);
		const HRESULT result = beginKeyExchange(connection, sessionId);
		if (FAILED(result))
		{
			connection->closeSession(sessionId);
			stop();
		}
		return result;
	}
	if (hasDataOffer)
	{
		m_pendingDataOfferSessionId = sessionId;
		m_pendingDataOffer = dataOffer;
		m_hasPendingDataOffer = true;
		const HRESULT result = beginKeyExchange(connection, sessionId);
		if (FAILED(result) && m_deviceAccessSession)
		{
			connection->closeSession(sessionId);
			stop();
		}
		return result;
	}
	if (!m_transportReadiness.initTls(sessionId, RDSDataEndpointRole::ClientDataEndpointRole))
		return E_INVALIDARG;
	m_stream = Microsoft::WRL::Make<RDSRdpTransportStream>(connection, sessionId);
	return m_stream ? S_OK : E_OUTOFMEMORY;
}

HRESULT RDSClientSessionController::onDataOffer(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	const RDSDataOffer &offer)
{
	if (connection == nullptr || sessionId == RDSRelaySessionId()
		|| offer.role != RDSDataEndpointRole::ClientDataEndpointRole)
		return E_INVALIDARG;
	m_pendingDataOfferSessionId = sessionId;
	m_pendingDataOffer = offer;
	m_hasPendingDataOffer = true;
	return S_OK;
}

HRESULT RDSClientSessionController::beginKeyExchange(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId)
{
	if (connection == nullptr || (!m_fileOnlySession
		&& (!m_hasPendingDataOffer || m_pendingDataOfferSessionId != sessionId)))
		return E_INVALIDARG;
	m_keyExchange = std::make_unique<RDSKeyExchange>();
	if (!m_keyExchange)
		return E_OUTOFMEMORY;
	std::vector<std::uint8_t> commitMessage;
	RDSKeyExchangeResult result;
	if (m_fileOnlySession)
		result = m_keyExchange->initializeFileSession(sessionId, RDSDataEndpointRole::ClientDataEndpointRole,
			m_deviceAccessBinding, &commitMessage);
	else if (m_deviceAccessSession)
		result = m_keyExchange->initializeWithAccessBinding(sessionId, m_pendingDataOffer, 1, m_deviceAccessBinding, &commitMessage);
	else
		result = m_keyExchange->initialize(sessionId, m_pendingDataOffer, 1, &commitMessage);
	if (result != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const int sendResult = connection->sendTaskMessage(
		RDSRelayMessageType::KeyCommitRelayMessageType,
		KEY_EXCHANGE_REQUEST_ID,
		sessionId,
		commitMessage);
	return sendResult == ERROR_SUCCESS ? S_FALSE : HRESULT_FROM_WIN32(sendResult);
}

HRESULT RDSClientSessionController::handleKeyExchangeMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const std::vector<std::uint8_t> &payload,
	std::wstring *status)
{
	if (connection == nullptr || status == nullptr || !m_keyExchange)
		return E_INVALIDARG;
	if (m_deviceAccessSession && requestId != KEY_EXCHANGE_REQUEST_ID)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	if (messageType == RDSRelayMessageType::KeyRejectRelayMessageType)
	{
		m_keyExchange.reset();
		if (m_deviceAccessSession)
		{
			connection->closeSession(m_sessionId);
			stop();
			*status = L"验证码错误或对方已暂时锁定，请核对后重试。";
			return S_OK;
		}
		*status = L"The Server rejected end-to-end key verification.";
		return S_OK;
	}

	std::vector<std::uint8_t> response;
	if (messageType == RDSRelayMessageType::KeyCommitRelayMessageType)
	{
		const RDSKeyExchangeResult commitResult = m_keyExchange->receiveCommit(payload, &response);
		if (commitResult != RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			if (commitResult == RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult)
			{
				connection->sendTaskMessage(
					RDSRelayMessageType::KeyRejectRelayMessageType,
					requestId,
					m_sessionId,
					{});
				connection->closeSession(m_sessionId);
				stop();
				*status = L"对方版本过旧或不兼容，请将双方升级到最新版本。";
				return S_OK;
			}
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::KeyRevealRelayMessageType,
			requestId,
			m_sessionId,
			response);
		*status = L"Server commitment verified; ephemeral public key revealed.";
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType == RDSRelayMessageType::KeyRevealRelayMessageType)
	{
		const RDSRelaySessionId expectedSessionId = m_sessionId;
		RDSKeyExchange *expectedExchange = m_keyExchange.get();
		std::wstring authenticationCode;
		if (m_keyExchange->receiveReveal(payload, &authenticationCode)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		std::wstring fingerprint;
		if (m_keyExchange->peerIdentityFingerprint(&fingerprint)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		bool accepted = false;
		if (m_deviceAccessSession)
			accepted = DeviceCodeMatchesFingerprint(m_expectedDeviceId, fingerprint);
		else
		{
			RDSTrustedDeviceRecord trustedDevice;
			const bool knownDevice = SUCCEEDED(FindTrustedDevice(
				false,
				fingerprint,
				&trustedDevice));
			const std::wstring prompt = knownDevice
				? L"The Server signature matches a trusted device.\n\nDevice: "
					+ trustedDevice.displayName + L"\nFingerprint: "
					+ FormatTrustedDeviceFingerprint(fingerprint)
					+ L"\nLast connected: "
					+ FormatTrustedDeviceLastSeen(trustedDevice.lastSeenFileTime)
					+ L"\nSession code: " + authenticationCode
					+ L"\n\nContinue with this known device?"
				: L"A new Server device identity is requesting trust.\n\nFingerprint: "
					+ FormatTrustedDeviceFingerprint(fingerprint)
					+ L"\nSession code: " + authenticationCode
					+ L"\n\nCompare the code through a trusted channel. Approving pins this "
						L"device identity for future change detection.";
			accepted = MessageBoxW(
				GetParent(m_sessionHost),
				prompt.c_str(),
				L"Verify end-to-end encryption",
				MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
			// The modal message loop may process a disconnect or a peer rejection.
			if (m_connection != connection || m_sessionId != expectedSessionId
				|| m_keyExchange.get() != expectedExchange)
			{
				return HRESULT_FROM_WIN32(ERROR_CANCELLED);
			}
		}
		if (!accepted)
		{
			m_keyExchange->confirmAuthenticationCode(false, &response);
			connection->sendTaskMessage(
				RDSRelayMessageType::KeyRejectRelayMessageType,
				requestId,
				m_sessionId,
				response);
			m_keyExchange.reset();
			*status = L"End-to-end key verification rejected locally.";
			if (m_deviceAccessSession)
			{
				connection->closeSession(m_sessionId);
				stop();
				*status = L"The signed Server identity does not match the entered Device ID. Session closed.";
			}
			return S_OK;
		}
		if (m_keyExchange->confirmAuthenticationCode(true, &response)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::KeyConfirmationRelayMessageType,
			requestId,
			m_sessionId,
			response);
		if (sendResult == ERROR_SUCCESS
			&& m_keyExchange->state() == RDSKeyExchangeState::ReadyKeyExchangeState)
		{
			return completeKeyExchange(status);
		}
		*status = L"Local verification accepted; waiting for the Server confirmation.";
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType == RDSRelayMessageType::KeyConfirmationRelayMessageType)
	{
		if (m_keyExchange->receiveConfirmation(payload)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		if (m_keyExchange->state() != RDSKeyExchangeState::ReadyKeyExchangeState)
		{
			*status = L"Peer confirmation authenticated; waiting for local verification.";
			return S_OK;
		}
		return completeKeyExchange(status);
	}
	return E_UNEXPECTED;
}

HRESULT RDSClientSessionController::completeKeyExchange(std::wstring *status)
{
	if (status == nullptr || !m_keyExchange || (!m_fileOnlySession && !m_hasPendingDataOffer))
		return E_INVALIDARG;
	if (m_fileOnlySession)
	{
		RDSAeadKeyMaterial fileKeyMaterial;
		if (m_keyExchange->takeKeyMaterial(&fileKeyMaterial)
			!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		}
		const int cipherResult = m_connection != nullptr
			? m_connection->setSessionTaskCipher(m_sessionId, fileKeyMaterial)
			: ERROR_INVALID_STATE;
		fileKeyMaterial.clear();
		if (cipherResult != ERROR_SUCCESS)
		{
			if (m_connection != nullptr)
				m_connection->closeSession(m_sessionId);
			stop();
			return HRESULT_FROM_WIN32(cipherResult);
		}
		m_keyExchange.reset();
		m_fileExchangeAuthenticated = true;
		*status = L"Device identity verified; end-to-end file encryption ready.";
		return S_OK;
	}
	std::wstring peerFingerprint;
	if (m_keyExchange->peerIdentityFingerprint(&peerFingerprint)
		!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	if (m_terminalOnlySession && m_deviceAccessSession)
	{
		m_keyExchange.reset();
		m_pendingDataOfferSessionId = RDSRelaySessionId();
		m_hasPendingDataOffer = false;
		m_pendingPeerFingerprint = peerFingerprint;
		m_transportReadiness = RDSTransportReadiness();
		m_transportReadiness.initTls(m_sessionId, RDSDataEndpointRole::ClientDataEndpointRole);
		const std::vector<std::uint8_t> termReady(TERMINAL_ONLY_READY_TAG.begin(), TERMINAL_ONLY_READY_TAG.end());
		const int sendResult = m_connection != nullptr
			? m_connection->sendTaskMessage(
				RDSRelayMessageType::ViewerReadyRelayMessageType,
				TRANSPORT_READY_REQUEST_ID,
				m_sessionId,
				termReady)
			: ERROR_INVALID_STATE;
		if (sendResult != ERROR_SUCCESS)
		{
			if (m_connection != nullptr)
				m_connection->closeSession(m_sessionId);
			stop();
			return HRESULT_FROM_WIN32(sendResult);
		}
		m_terminalOnlyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		*status = L"设备身份已验证，正在建立纯 TLS 加密终端／AI 排障通道（无需 RDP 与 UDP）…";
		return S_OK;
	}
	RDSAeadKeyMaterial keyMaterial;
	if (m_keyExchange->takeKeyMaterial(&keyMaterial)
		!= RDSKeyExchangeResult::SuccessKeyExchangeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	std::unique_ptr<RDSKcpUdpSession> session =
		std::make_unique<RDSKcpUdpSession>();
	if (!session)
		return E_OUTOFMEMORY;
	if (!m_transportReadiness.init(m_sessionId, m_pendingDataOffer, keyMaterial.keyEpoch()))
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	const int startResult = session->start(
		m_pendingDataOffer,
		std::move(keyMaterial));
	if (startResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(startResult);
	m_kcpSession = std::move(session);
	m_reportedKcpState = RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
	m_stream = Microsoft::WRL::Make<RDSRdpTransportStream>(m_kcpSession.get());
	if (!m_stream)
	{
		m_kcpSession->stop();
		m_kcpSession.reset();
		return E_OUTOFMEMORY;
	}
	m_keyExchange.reset();
	m_pendingDataOfferSessionId = RDSRelaySessionId();
	m_hasPendingDataOffer = false;
	m_pendingPeerFingerprint = peerFingerprint;
	*status = L"Device identity verified; waiting for both authenticated KCP transports before RDP startup.";
	return S_OK;
}

bool RDSClientSessionController::onParticipantDisconnected(
	const RDSRelaySessionId &sessionId)
{
	if (sessionId == m_sessionId)
		stop();
	return false;
}

HRESULT RDSClientSessionController::onInvitation(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	if (connection == nullptr || connection != m_connection
		|| sessionId != m_sessionId || !m_stream)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_kcpSession && (!m_transportReadiness.isReady()
		|| m_kcpSession->state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState))
	{
		return HRESULT_FROM_WIN32(ERROR_NOT_READY);
	}
	if (!m_transportReadiness.beginViewerStartup())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);

	std::wstring connectionString;
	if (!InvitationToWide(invitation, &connectionString))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

	HRESULT result = m_viewer.initHosted(m_sessionHost);
	if (SUCCEEDED(result))
	{
		m_whiteboardChannelReady = SUCCEEDED(m_viewer.enableWhiteboard([this](long sender, const RDSWhiteboardMessage &message)
		{
			receiveWhiteboard(sender, message);
		}));
		m_displayOptionsChannelReady = SUCCEEDED(m_viewer.enableDisplayOptions([this](long sender, RDSDisplayOptionOperation operation)
		{
			receiveDisplayOption(sender, operation);
		}, [this](long sender, RDSRdpBatchMessage message)
		{
			receiveRdpBatchGrant(sender, std::move(message));
		}, [this](long sender, RDSDisplayTelemetryMessage telemetry)
		{
			receiveDisplayTelemetry(sender, std::move(telemetry));
		}));
		m_audioChannelReady = SUCCEEDED(m_viewer.enableAudio([this](long sender, const RDSAudioChannelMessage &message)
		{
			receiveAudio(sender, message);
		}));
		resetDisplayOptionState();
		if (m_loopback)
		{
			m_bridge = std::make_unique<RDSLoopbackBridge>();
			result = m_bridge->listen(m_stream.Get());
			std::wstring localInvitation;
			if (SUCCEEDED(result))
				result = RewriteInvitationForLoopback(connectionString, m_bridge->port(), &localInvitation);
			if (SUCCEEDED(result))
				result = m_viewer.connect(localInvitation, ParticipantName(m_sessionId));
			ClearSensitiveString(&localInvitation);
		}
		else
		{
			result = m_viewer.setTransportStream(m_stream.Get());
			if (SUCCEEDED(result))
			{
				result = m_viewer.connect(connectionString, ParticipantName(m_sessionId));
			}
			else
			{
				m_viewer.disconnect();
				if (result == E_NOINTERFACE || result == E_NOTIMPL
					|| result == DISP_E_MEMBERNOTFOUND || result == DISP_E_UNKNOWNNAME)
					result = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
			}
		}
	}
	ClearSensitiveString(&connectionString);
	if (FAILED(result))
	{
		if (IsMissingRdpComponent(result) && m_deviceAccessSession && m_connection != nullptr)
		{
			if (m_bridge)
			{
				m_bridge->stop();
				m_bridge.reset();
			}
			if (m_stream)
			{
				m_stream->shutdown();
				m_stream.Reset();
			}
			if (m_kcpSession)
			{
				m_kcpSession->stop();
				m_kcpSession.reset();
			}
			m_terminalOnlySession = true;
			m_rdpDegradedFallback = true;
			m_terminalOnlyDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			const std::vector<std::uint8_t> termReady(TERMINAL_ONLY_READY_TAG.begin(), TERMINAL_ONLY_READY_TAG.end());
			if (m_connection->sendTaskMessage(
				RDSRelayMessageType::ViewerReadyRelayMessageType,
				TRANSPORT_READY_REQUEST_ID,
				m_sessionId,
				termReady) == ERROR_SUCCESS)
			{
				notifyViewerOptionsState();
				return S_FALSE;
			}
		}
		connection->closeSession(sessionId);
		stop();
		return result;
	}
	return S_FALSE;
}

HRESULT RDSClientSessionController::onControlMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId,
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (connection == nullptr || connection != m_connection
		|| sessionId != m_sessionId || status == nullptr
		|| nextButtonLabel == nullptr)
		return E_INVALIDARG;
	if (m_fileOnlySession)
		return E_ACCESSDENIED;
	if (m_deviceAccessSession && !m_terminalOnlyReady && !m_transportReadiness.isStreaming())
		return E_PENDING;

	if (messageType == RDSRelayMessageType::ControlGrantedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = true;
		m_controlDeniedAfterRequest = false;
		m_flashBanner = {};
		m_flashBannerExpiresAt = {};
		syncViewerControlCursorState();
		m_viewer.refreshCursorHooks();
		syncHostCursorVisibility(true);
		m_viewer.focusViewer();
		notifyViewerOptionsState();
		*status = m_deviceAccessSession
			? L"Keyboard and mouse control granted."
			: L"Control request approved; this Client is interactive.";
		*nextButtonLabel = L"Release control";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ControlDeniedRelayMessageType)
	{
		const bool wasExplicitRequest = m_controlPending;
		m_controlPending = false;
		m_controlGranted = false;
		m_controlDeniedAfterRequest = wasExplicitRequest;
		resetControlBoundDisplayState();
		closeWhiteboard();
		const int reason = controlViewOnlyReasonCode();
		const wchar_t *bannerText =
			reason == 1 ? L"当前为仅观看模式（被控端需本机同意），点击工具栏「请求控制」可申请键鼠权限。"
			: (reason == 2 ? L"当前为仅观看模式（已有其他控制端正在控制），稍后可点击「请求控制」。"
			: (reason == 3 ? L"被控端已拒绝本次键鼠控制请求，当前保持仅观看模式。"
			: L"当前为仅观看模式（被控端需本机同意或已有其他控制端），点击工具栏「请求控制」可申请键鼠权限。"));
		setFlashBanner(
			reason == 3 ? RDSBannerTone::AmberBannerTone : RDSBannerTone::BlueBannerTone,
			bannerText,
			std::chrono::seconds(8));
		notifyViewerOptionsState();
		*status = L"Control request denied; another controller may be active.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ControlRevokedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = false;
		m_controlDeniedAfterRequest = false;
		if (m_rdpBatchAwaitingApproval)
			(void)cancelCommandRequest(status);
		resetControlBoundDisplayState();
		closeWhiteboard();
		setFlashBanner(
			RDSBannerTone::AmberBannerTone,
			L"被控端已收回键鼠控制权，当前为仅观看模式（如需继续操作可点击「请求控制」）。",
			std::chrono::seconds(6));
		notifyViewerOptionsState();
		*status = L"Server revoked control; this Client remains view-only.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	return E_UNEXPECTED;
}

HRESULT RDSClientSessionController::onTaskMessage(
	RDSRelayConnection *connection,
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload,
	std::wstring *status)
{
	if (connection == nullptr || connection != m_connection || status == nullptr
		|| sessionId != m_sessionId || requestId == 0)
		return E_INVALIDARG;
	if (messageType == RDSRelayMessageType::DataLeaseRelayMessageType)
	{
		if (!m_kcpSession)
			return E_PENDING;
		const int result = m_kcpSession->renewLease(payload);
		return result == ERROR_SUCCESS ? S_FALSE : HRESULT_FROM_WIN32(result);
	}
	if (IsKeyExchangeMessage(messageType))
	{
		const HRESULT result = handleKeyExchangeMessage(
			connection,
			messageType,
			requestId,
			payload,
			status);
		if (FAILED(result) && m_deviceAccessSession && m_keyExchange && m_sessionId == sessionId)
		{
			connection->closeSession(sessionId);
			stop();
			*status = L"Device access proof failed. Session closed.";
			return S_OK;
		}
		return result;
	}
	if (m_fileOnlySession)
	{
		if (messageType == RDSRelayMessageType::StreamingRelayMessageType)
		{
			const bool managed = std::equal(payload.begin(), payload.end(),
				FILE_SESSION_MANAGED_TAG.begin(), FILE_SESSION_MANAGED_TAG.end());
			if (!m_fileExchangeAuthenticated || requestId != TRANSPORT_READY_REQUEST_ID
				|| (!managed && !std::equal(payload.begin(), payload.end(),
					FILE_SESSION_READY_TAG.begin(), FILE_SESSION_READY_TAG.end())))
			{
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			}
			m_fileSessionReady = true;
			m_managedFileSession = m_managedFileSession || managed;
			*status = L"Remote files connected.";
			return S_OK;
		}
		if (!IsFileSessionTask(messageType))
			return E_ACCESSDENIED;
		if (!m_fileSessionReady)
			return E_PENDING;
	}
	if (messageType == RDSRelayMessageType::TransportReadyRelayMessageType)
	{
		if (m_terminalOnlySession || m_terminalOnlyReady)
			return S_FALSE;
		if (requestId != TRANSPORT_READY_REQUEST_ID
			|| !m_transportReadiness.receivePeerReady(payload))
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		*status = L"Server KCP readiness validated; waiting for the RDP invitation.";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::StreamingRelayMessageType)
	{
		const bool isTermReady = requestId == TRANSPORT_READY_REQUEST_ID
			&& payload.size() == TERMINAL_ONLY_READY_TAG.size()
			&& std::equal(payload.begin(), payload.end(), TERMINAL_ONLY_READY_TAG.begin());
		const bool isRdpDegraded = requestId == TRANSPORT_READY_REQUEST_ID
			&& payload.size() == RDP_DEGRADED_TERM_TAG.size()
			&& std::equal(payload.begin(), payload.end(), RDP_DEGRADED_TERM_TAG.begin());
		if (isTermReady || isRdpDegraded)
		{
			if (m_bridge)
			{
				m_bridge->stop();
				m_bridge.reset();
			}
			if (m_stream)
			{
				m_stream->shutdown();
				m_stream.Reset();
			}
			if (m_kcpSession)
			{
				m_kcpSession->stop();
				m_kcpSession.reset();
			}
			m_terminalOnlySession = true;
			m_terminalOnlyReady = true;
			m_rdpDegradedFallback = m_rdpDegradedFallback || isRdpDegraded;
			m_terminalOnlyDeadline = {};
			m_fileSessionReady = true;
			m_managedFileSession = true;
			notifyViewerOptionsState();
			*status = m_rdpDegradedFallback
				? L"RDP 桌面组件不可用，已自动切换为「无桌面纯终端 + AI 诊断 + 文件传输」应急通道。"
				: L"纯 TLS 加密终端／AI 排障通道已就绪（无需 RDP 与 UDP）。可点击「开终端」或「AI诊断」。";
			return S_OK;
		}
		if (requestId != TRANSPORT_READY_REQUEST_ID || !m_transportReadiness.receiveStreaming(payload))
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		*status = m_kcpSession
			? L"RDP Viewer connected; [Streaming: KCP/AEAD]"
			: L"RDP Viewer connected; [Streaming: TLS/TCP]";
		if (m_deviceAccessSession)
		{
			m_controlPending = true;
			*status += L" Waiting for keyboard and mouse access.";
		}
		else
		{
			*status += L" Server confirmed view-only access.";
		}
		if (!m_pendingPeerFingerprint.empty())
		{
			if (!m_deviceAccessSession && FAILED(RememberTrustedDevice(false, m_pendingPeerFingerprint)))
				*status += L" Device trust record could not be saved.";
			m_pendingPeerFingerprint.clear();
		}
		return S_OK;
	}
	if (m_deviceAccessSession && !m_fileOnlySession && !m_terminalOnlyReady && !m_transportReadiness.isStreaming())
		return E_PENDING;
	if (messageType == RDSRelayMessageType::CommandAcceptRelayMessageType)
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		m_rdpBatchAwaitingApproval = false;
		m_commandAwaitingApproval = false;
		notifyViewerOptionsState();
		*status = L"被控端已批准命令，正在执行…";
		AppendTaskAuditRecord(L"client", L"command-accepted", sessionId, requestId, L"running");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::CommandRejectRelayMessageType
		|| (messageType == RDSRelayMessageType::TaskErrorRelayMessageType
			&& requestId == m_activeCommandTaskId))
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		std::wstring reason;
		if (DecodeTaskText(payload, &reason)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		clearCommandTask();
		notifyViewerOptionsState();
		*status = L"远程命令已被拒绝或中止：" + reason + L"。";
		AppendTaskAuditRecord(L"client", L"command-rejected", sessionId, requestId, L"rejected");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::CommandOutputRelayMessageType)
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		*status = OemOutputToWide(payload);
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::CommandResultRelayMessageType)
	{
		RDSCommandResult commandResult;
		if (requestId != m_activeCommandTaskId
			|| DecodeCommandResult(payload, &commandResult)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		clearCommandTask();
		notifyViewerOptionsState();
		*status = L"远程命令结束：" + DescribeCommandStatus(commandResult) + L"。";
		AppendTaskAuditRecord(
			L"client",
			L"command-finished",
			sessionId,
			requestId,
			std::to_wstring(static_cast<unsigned int>(commandResult.status)));
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::DiagnosticResultRelayMessageType)
	{
		if (requestId != m_activeDiagnosticTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		std::wstring report;
		if (DecodeTaskText(payload, &report)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_activeDiagnosticTaskId = 0;
		notifyViewerOptionsState();
		*status = L"已收到被控端诊断摘要：\r\n" + report;
		AppendTaskAuditRecord(
			L"client",
			L"diagnostic-received",
			sessionId,
			requestId,
			L"review-required");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TaskErrorRelayMessageType
		&& requestId == m_activeDiagnosticTaskId)
	{
		std::wstring reason;
		if (DecodeTaskText(payload, &reason)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_activeDiagnosticTaskId = 0;
		notifyViewerOptionsState();
		*status = L"诊断信息采集未完成：" + reason + L"。";
		AppendTaskAuditRecord(
			L"client",
			L"diagnostic-rejected",
			sessionId,
			requestId,
			L"rejected");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalAcceptRelayMessageType)
	{
		if (requestId != m_activeTerminalTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		m_terminalReady = true;
		m_terminalState = RDSTerminalState::ReadyTerminalState;
		m_terminalRequestDeadline = {};
		m_terminalCloseDeadline = {};
		syncViewerControlCursorState();
		setFlashBanner(RDSBannerTone::GreenBannerTone,
			L"✓ 交互终端已就绪：请直接在下方输入框键入指令按回车发送（点击「关终端」可结束）。",
			std::chrono::seconds(5));
		notifyViewerOptionsState();
		*status = L"交互终端已就绪！请直接在下方输入框输入命令并按回车（如 dir / ipconfig / ver）；点击「关终端」可结束会话。";
		AppendTaskAuditRecord(
			L"client",
			L"terminal-accepted",
			sessionId,
			requestId,
			L"active");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalRejectRelayMessageType
		|| (messageType == RDSRelayMessageType::TaskErrorRelayMessageType
			&& requestId == m_activeTerminalTaskId))
	{
		if (requestId != m_activeTerminalTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		std::wstring reason;
		if (DecodeTaskText(payload, &reason)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_activeTerminalTaskId = 0;
		m_terminalReady = false;
		m_terminalState = RDSTerminalState::IdleTerminalState;
		m_terminalRequestDeadline = {};
		m_terminalCloseDeadline = {};
		syncViewerControlCursorState();
		const bool isTimeout = reason.find(L"超时") != std::wstring::npos;
		const bool isCancelled = reason.find(L"取消") != std::wstring::npos;
		if (isTimeout)
		{
			setFlashBanner(RDSBannerTone::RedBannerTone,
				L"✕ 交互终端申请已超时（被控端 30 秒内未点击允许），可重新点击「开终端」发起。",
				std::chrono::seconds(6));
		}
		else if (!isCancelled)
		{
			setFlashBanner(RDSBannerTone::RedBannerTone,
				L"✕ 交互终端申请未获批准：" + reason + L"。",
				std::chrono::seconds(6));
		}
		notifyViewerOptionsState();
		*status = isTimeout ? L"交互终端申请已超时：" + reason + L"。"
			: L"交互终端未开启：" + reason + L"。";
		AppendTaskAuditRecord(
			L"client",
			isTimeout ? L"terminal-timeout" : L"terminal-rejected",
			sessionId,
			requestId,
			isTimeout ? L"timeout" : L"rejected");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalOutputRelayMessageType)
	{
		if (requestId != m_activeTerminalTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		*status = OemOutputToWide(payload);
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalResultRelayMessageType)
	{
		RDSCommandResult terminalResult;
		if (requestId != m_activeTerminalTaskId
			|| DecodeCommandResult(payload, &terminalResult)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_activeTerminalTaskId = 0;
		m_terminalReady = false;
		m_terminalState = RDSTerminalState::IdleTerminalState;
		m_terminalRequestDeadline = {};
		m_terminalCloseDeadline = {};
		syncViewerControlCursorState();
		notifyViewerOptionsState();
		*status = L"交互终端已关闭：" + DescribeCommandStatus(terminalResult) + L"。";
		AppendTaskAuditRecord(
			L"client",
			L"terminal-finished",
			sessionId,
			requestId,
			std::to_wstring(static_cast<unsigned int>(terminalResult.status)));
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileListResultRelayMessageType)
	{
		if (!isListingRequest(sessionId, requestId))
			return S_FALSE;
		m_activeFileBrowseTaskId = 0;
		std::wstring listing;
		if (DecodeTaskText(payload, &listing)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		*status = L"Remote file listing (D=folder, F=size):\r\n" + listing
			+ L"Enter a relative file path in the command box, then choose "
				L"Tools > Download listed remote file.";
		AppendTaskAuditRecord(
			L"client",
			L"file-list-received",
			sessionId,
			requestId,
			L"displayed");
		return S_OK;
	}
	if ((messageType == RDSRelayMessageType::TaskErrorRelayMessageType
			|| (supportsManagedFiles() && messageType == RDSRelayMessageType::FileCancelRelayMessageType))
		&& m_activeFileBrowseTaskId != 0 && requestId == m_activeFileBrowseTaskId)
	{
		m_activeFileBrowseTaskId = 0;
		std::wstring reason;
		if (DecodeTaskText(payload, &reason)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		*status = L"Remote file request denied or failed: " + reason;
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileOfferRelayMessageType
		&& !m_listingRequested && m_activeFileBrowseTaskId != 0 && (!supportsManagedFiles() || requestId == m_activeFileBrowseTaskId))
		m_activeFileBrowseTaskId = 0;
	if (m_managedPullId != 0 && requestId == m_managedPullId && messageType == RDSRelayMessageType::FileOfferRelayMessageType)
	{
		RDSFileOffer offer;
		if (DecodeFileOffer(payload, &offer) != RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| offer.kind == RDSFileOfferKind::LegacyFileOfferKind)
		{
			m_managedPullId = 0;
			return m_fileTasks.cancelManagedFile(status);
		}
	}
	const HRESULT fileResult = m_fileTasks.handleMessage(messageType, requestId, payload, status);
	syncViewerControlCursorState();
	notifyViewerOptionsState();
	return fileResult;
}

void RDSClientSessionController::stop()
{
	(void)stopRecording();
	if (m_connection != nullptr && m_sessionId != RDSRelaySessionId())
		m_connection->clearSessionTaskCipher(m_sessionId);
	closeWhiteboard();
	m_whiteboardChannelReady = false;
	m_displayOptionsChannelReady = false;
	m_audioChannelReady = false;
	resetDisplayOptionState();
	m_fileTasks.stop();
	if (m_bridge)
		m_bridge->stop();
	m_bridge.reset();
	if (m_stream)
		m_stream->shutdown();
	m_viewer.disconnect();
	m_stream.Reset();
	if (m_kcpSession)
	{
		m_kcpSession->stop();
		m_kcpSession.reset();
	}
	m_keyExchange.reset();
	m_pendingDataOfferSessionId = RDSRelaySessionId();
	m_pendingDataOffer = RDSDataOffer();
	m_hasPendingDataOffer = false;
	m_reportedKcpState = RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
	m_transportReadiness = RDSTransportReadiness();
	m_pendingPeerFingerprint.clear();
	m_connection = nullptr;
	m_deviceAccessSession = false;
	m_fileOnlySession = false;
	m_terminalOnlyReady = false;
	m_rdpDegradedFallback = false;
	m_terminalOnlyDeadline = {};
	m_fileExchangeAuthenticated = false;
	m_fileSessionReady = false;
	m_managedFileSession = false;
	m_managedPullId = 0;
	m_managedPull = {};
	m_fileHandshakeDeadline = {};
	m_sessionId = RDSRelaySessionId();
	m_controlGranted = false;
	m_controlPending = false;
	clearCommandTask();
	m_recovering = false;
	m_recoveryDeadline = std::chrono::steady_clock::time_point();
	m_activeDiagnosticTaskId = 0;
	m_activeTerminalTaskId = 0;
	m_terminalReady = false;
	m_terminalState = RDSTerminalState::IdleTerminalState;
	m_terminalRequestDeadline = {};
	m_terminalCloseDeadline = {};
	m_activeFileBrowseTaskId = 0;
}

void RDSClientSessionController::resize(int width, int height)
{
	m_viewer.resize(width, height);
	m_whiteboard.syncToSurface();
}

bool RDSClientSessionController::supportsControlToggle() const
{
	return true;
}

HRESULT RDSClientSessionController::toggleControl(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (status == nullptr || nextButtonLabel == nullptr)
		return E_POINTER;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (!m_transportReadiness.isStreaming())
	{
		if (!m_deviceAccessSession)
			return E_PENDING;
		*status = L"Waiting for the authenticated desktop connection.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (m_controlPending)
	{
		if (!m_deviceAccessSession)
			return HRESULT_FROM_WIN32(ERROR_BUSY);
		*status = L"Waiting for keyboard and mouse access.";
		*nextButtonLabel = L"Request pending";
		return S_OK;
	}

	const RDSRelayMessageType messageType = m_controlGranted
		? RDSRelayMessageType::ControlReleaseRelayMessageType
		: RDSRelayMessageType::ControlRequestRelayMessageType;
	const int result = m_connection->sendControlMessage(messageType, m_sessionId);
	if (result != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(result);

	if (m_controlGranted)
	{
		m_controlGranted = false;
		m_controlPending = false;
		m_controlDeniedAfterRequest = false;
		if (m_rdpBatchAwaitingApproval)
			(void)cancelCommandRequest(status);
		resetControlBoundDisplayState();
		closeWhiteboard();
		notifyViewerOptionsState();
		*status = L"Control released; this Client remains view-only.";
		*nextButtonLabel = L"Request control";
	}
	else
	{
		m_controlPending = true;
		notifyViewerOptionsState();
		*status = L"已请求键鼠控制权，请在被控端电脑弹出的确认框中点击「是」允许控制。";
		*nextButtonLabel = L"Request pending";
	}
	return S_OK;
}

HRESULT RDSClientSessionController::recoverTransport(
	RDSTransportFailureReason reason,
	std::wstring *status)
{
	RDSRelayConnection *connection = m_connection;
	const RDSRelaySessionId sessionId = m_sessionId;
	// Stop the old writer before asking the Relay to publish a new session.
	const bool requireDeviceProof = m_deviceAccessSession;
	stop();
	if (requireDeviceProof)
	{
		connection->closeSession(sessionId);
		*status = L"[Transport Failed] 桌面数据通道未连通。请检查两端到中继的 UDP 端口，然后重新连接。独立远程文件使用 TCP，可单独连接。";
		return S_OK;
	}
	const int result = connection->requestTlsFallback(sessionId, reason);
	if (result != ERROR_SUCCESS)
	{
		connection->closeSession(sessionId);
		*status = L"[Transport Failed] KCP failed; fallback unavailable or disabled; session closed.";
		return S_OK;
	}
	m_connection = connection;
	m_sessionId = sessionId;
	m_recovering = true;
	m_recoveryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	*status = L"[Recovering] KCP stopped; requesting a fresh TLS/TCP session with view-only permissions.";
	return S_OK;
}

HRESULT RDSClientSessionController::updateControlLease(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (status == nullptr || nextButtonLabel == nullptr)
		return E_POINTER;
	*nextButtonLabel = L"Request control";
	const auto now = std::chrono::steady_clock::now();
	if (m_transportReadiness.isStreaming()
		&& (m_nextCursorHookRefreshAt == std::chrono::steady_clock::time_point{}
			|| now >= m_nextCursorHookRefreshAt))
	{
		m_viewer.refreshCursorHooks();
		m_nextCursorHookRefreshAt = now + std::chrono::milliseconds(500);
	}
	if (m_recordingPending && !m_screenRecorder.isRecording())
	{
		const HRESULT stopped = stopRecording();
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = FAILED(stopped)
			? L"录屏已中断，请检查磁盘空间和写入权限。错误码 " + std::to_wstring(static_cast<unsigned long>(stopped))
			: (L"录屏已完成保存（已达单文件安全上限）：" + m_recordingPath);
		return FAILED(stopped) ? stopped : S_OK;
	}
	syncViewerControlCursorState();
	pollLatencyProbe(now);
	bool congested = false;
	if (!m_fileOnlySession && m_transportReadiness.isStreaming() && m_kcpSession)
	{
		const RDSConnectionCounters wheelCounters = m_kcpSession->connectionCounters();
		int pendingProbeMs = 0;
		if (m_pendingProbeSeq != 0)
		{
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
				now - m_pendingProbeSentAt).count();
			pendingProbeMs = static_cast<int>((std::min<long long>)(ms, 60000LL));
		}
		const std::uint64_t bridgeBlockedMs = m_bridge ? m_bridge->currentSendBlockedMilliseconds() : 0ULL;
		congested = pendingProbeMs >= 250
			|| m_channelProbeTimedOut
			|| m_measuredChannelRttMs >= 250
			|| wheelCounters.pendingReceiveBytes >= 32U * 1024U
			|| bridgeBlockedMs >= 100ULL;
	}
	const bool legacyHost = m_hasHostDisplayStatus && !m_hostModernCapture;
	const bool legacyViewerFallback = m_hasHostDisplayStatus && m_hostModernCapture
		&& !m_viewer.supportsGfxDecoding();
	const bool coalesceWheel = legacyHost || legacyViewerFallback || congested;
	const UINT wheelWindowMs = legacyHost
		? (congested ? 230U : 150U)
		: (legacyViewerFallback ? (congested ? 120U : 50U) : 45U);
	m_viewer.setWheelCoalescing(coalesceWheel, wheelWindowMs);
	if (m_terminalState == RDSTerminalState::RequestingTerminalState
		&& m_activeTerminalTaskId != 0
		&& m_terminalRequestDeadline != std::chrono::steady_clock::time_point{}
		&& now >= m_terminalRequestDeadline)
	{
		if (m_connection != nullptr && m_sessionId != RDSRelaySessionId())
		{
			(void)m_connection->sendTaskMessage(
				RDSRelayMessageType::TerminalCloseRelayMessageType,
				m_activeTerminalTaskId,
				m_sessionId,
				{});
		}
		m_activeTerminalTaskId = 0;
		m_terminalReady = false;
		m_terminalState = RDSTerminalState::IdleTerminalState;
		m_terminalRequestDeadline = {};
		syncViewerControlCursorState();
		setFlashBanner(RDSBannerTone::RedBannerTone,
			L"✕ 交互终端申请已超时（30 秒内未收到被控端批准），可重新点击「开终端」发起。",
			std::chrono::seconds(6));
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"交互终端申请已超时（被控端未在 30 秒内确认）。";
		return S_OK;
	}
	if (m_terminalState == RDSTerminalState::ClosingTerminalState
		&& m_terminalCloseDeadline != std::chrono::steady_clock::time_point{}
		&& now >= m_terminalCloseDeadline)
	{
		m_activeTerminalTaskId = 0;
		m_terminalReady = false;
		m_terminalState = RDSTerminalState::IdleTerminalState;
		m_terminalCloseDeadline = {};
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"交互终端关闭等待超时，已重置本地终端状态。";
		return S_OK;
	}
	if (m_controlGranted && m_displayOptionsChannelReady && m_transportReadiness.isStreaming())
	{
		const bool wantHostHidden = m_viewerWindowActive
			&& !isAwaitingHostLocalApproval()
			&& (m_viewer.cursorMode() != RDSViewerCursorMode::HiddenLocalCursorMode);
		if (wantHostHidden != m_viewer.isHostCursorHidden()
			&& now >= m_hostCursorSyncRetryAt)
		{
			syncHostCursorVisibility(false);
		}
	}
	const bool whiteboardTimedOut = m_whiteboardDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_whiteboardDeadline;
	if (whiteboardTimedOut || m_whiteboard.sendFailed())
	{
		m_viewer.sendWhiteboard({RDSWhiteboardOperation::CloseWhiteboardOperation, {}});
		closeWhiteboard();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = whiteboardTimedOut ? L"对方没有开启白板。请确认双方使用支持白板的版本。" : L"白板同步中断。";
		return S_OK;
	}
	if (m_remoteAudioEnabled && !m_remoteAudioConfirmed
		&& m_remoteAudioHandshakeDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_remoteAudioHandshakeDeadline)
	{
		(void)m_viewer.sendAudioControl(RDSAudioChannelMessageKind::DisableAudio);
		stopRemoteAudio();
		const std::wstring text = L"被控端未响应远程声音通道（请确认两端已更新并重启新版程序）。";
		setFlashBanner(RDSBannerTone::AmberBannerTone, text, std::chrono::seconds(5));
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = text;
		return S_OK;
	}
	if (m_remoteWallpaperPending
		&& m_remoteWallpaperDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_remoteWallpaperDeadline)
	{
		m_remoteWallpaperPending = false;
		m_remoteWallpaperDeadline = {};
		const auto counters = kcpCounters();
		const bool highQueue = counters.channelProbeTimedOut || counters.channelProbeWaitMilliseconds >= 500
			|| counters.channelRttMilliseconds >= 500;
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = highQueue
			? L"壁纸切换确认超时（当前 RDP 通道排队较高，或被控端暂不支持该项切换）。"
			: L"对方未响应壁纸切换（请稍后重试，或确认被控端版本支持该功能）。";
		return S_OK;
	}
	if (std::exchange(m_displayQualityRejected, false))
	{
		if (m_weakNetworkAutoDowngraded && !m_weakNetworkAutoDowngradeConfirmed)
		{
			m_weakNetworkAutoDowngraded = false;
			notifyViewerOptionsState();
		}
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"被控端未应用显示模式，继续使用当前模式。";
		return S_OK;
	}
	if (m_displayQualityPending
		&& m_displayQualityDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_displayQualityDeadline)
	{
		m_displayQualityPending = false;
		m_displayQualityDeadline = {};
		if (m_weakNetworkAutoDowngraded && !m_weakNetworkAutoDowngradeConfirmed)
			m_weakNetworkAutoDowngraded = false;
		const auto counters = kcpCounters();
		const bool highQueue = counters.channelProbeTimedOut || counters.channelProbeWaitMilliseconds >= 500
			|| counters.channelRttMilliseconds >= 500;
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = highQueue
			? L"模式切换确认超时（当前 RDP 通道排队较高，或旧系统不支持该项切换）。"
			: L"对方未响应模式切换（请稍后重试，或确认被控端已更新）。";
		return S_OK;
	}
	if (m_fileOnlySession)
	{
		if (!m_fileSessionReady && now >= m_fileHandshakeDeadline)
		{
			m_connection->closeSession(m_sessionId);
			stop();
			*status = L"Remote file authentication timed out.";
			return S_OK;
		}
		return m_fileTasks.pollPreparation(status);
	}
	if (m_terminalOnlySession)
	{
		if (!m_terminalOnlyReady && m_terminalOnlyDeadline != std::chrono::steady_clock::time_point{}
			&& now >= m_terminalOnlyDeadline)
		{
			m_connection->closeSession(m_sessionId);
			stop();
			*status = L"纯终端通道握手超时，请确认被控端已更新至最新版本。";
			return S_OK;
		}
		return m_fileTasks.pollPreparation(status);
	}
	if (m_recovering)
	{
		if (now < m_recoveryDeadline)
			return S_FALSE;
		m_connection->closeSession(m_sessionId);
		stop();
		*status = L"[Recovery Failed] TLS/TCP session restart timed out; session closed.";
		return S_OK;
	}
	if (m_kcpSession && (m_kcpSession->state() == RDSKcpUdpSessionState::FailedKcpUdpSessionState
		|| (!m_transportReadiness.isReady() && m_transportReadiness.hasExpired(now))))
	{
		return recoverTransport(RDSTransportFailureReason::TimeoutTransportFailureReason, status);
	}
	const RDSViewerConnectionState viewerState = m_viewer.connectionState();
	if (m_connection != nullptr && (m_transportReadiness.hasExpired(std::chrono::steady_clock::now())
		|| (m_bridge && FAILED(m_bridge->result()))
		|| viewerState == RDSViewerConnectionState::FailedViewerConnectionState
		|| viewerState == RDSViewerConnectionState::ClosedViewerConnectionState))
	{
		m_connection->closeSession(m_sessionId);
		stop();
		*status = L"[Viewer Failed] RDP authentication failed, timed out, or disconnected; session closed.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (viewerState == RDSViewerConnectionState::AuthenticatedViewerConnectionState
		&& !m_transportReadiness.isViewerReady())
	{
		std::vector<std::uint8_t> payload;
		if (!m_transportReadiness.markViewerReady(&payload))
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		const int result = m_connection->sendTaskMessage(
			RDSRelayMessageType::ViewerReadyRelayMessageType, TRANSPORT_READY_REQUEST_ID, m_sessionId, payload);
		if (result != ERROR_SUCCESS)
		{
			m_connection->closeSession(m_sessionId);
			stop();
			*status = L"[Viewer Failed] Viewer-ready notification failed; session closed.";
		}
		else
		{
			*status = L"[Viewer Ready] RDP authenticated; waiting for the Server streaming acknowledgement.";
		}
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (m_kcpSession)
	{
		const RDSKcpUdpSessionMetrics metrics = m_kcpSession->metrics();
		if (metrics.state == RDSKcpUdpSessionState::ActiveKcpUdpSessionState
			&& !m_transportReadiness.isLocalReady())
		{
			std::vector<std::uint8_t> payload;
			if (!m_transportReadiness.markLocalReady(&payload))
				return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
			const int result = m_connection->sendTaskMessage(
				RDSRelayMessageType::TransportReadyRelayMessageType,
				TRANSPORT_READY_REQUEST_ID,
				m_sessionId,
				payload);
			if (result != ERROR_SUCCESS)
			{
				m_connection->closeSession(m_sessionId);
				stop();
				*status = L"[Transport Failed] Ready notification failed; session closed.";
				*nextButtonLabel = L"Request control";
				return S_OK;
			}
		}
		if (metrics.state != m_reportedKcpState)
		{
			m_reportedKcpState = metrics.state;
			*status = KcpStateStatus(metrics);
			*nextButtonLabel = m_controlGranted
				? L"Release control"
				: (m_controlPending ? L"Request pending" : L"Request control");
			return S_OK;
		}
	}
	if (m_commandCancellationDeadline != std::chrono::steady_clock::time_point{}
		&& now >= m_commandCancellationDeadline)
	{
		clearCommandTask();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"未收到被控端的取消确认。请在被控端核对命令状态。";
		return S_OK;
	}
	if (m_rdpBatchAwaitingApproval && now >= m_rdpBatchApprovalDeadline
		&& m_commandCancellationDeadline == std::chrono::steady_clock::time_point{})
	{
		const HRESULT result = cancelCommandRequest(status);
		if (FAILED(result))
			*status = L"批处理审批超时，无法发送取消。";
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		return S_OK;
	}
	const HRESULT fileResult = m_fileTasks.pollPreparation(status);
	if (fileResult != S_FALSE)
	{
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
	}
	return fileResult;
}

bool RDSClientSessionController::supportsCommandSubmission() const
{
	return true;
}

void RDSClientSessionController::clearCommandTask()
{
	m_activeCommandTaskId = 0;
	m_rdpBatchAwaitingApproval = false;
	m_commandAwaitingApproval = false;
	m_rdpBatchApprovalDeadline = {};
	m_commandCancellationDeadline = {};
}

HRESULT RDSClientSessionController::cancelCommandRequest(std::wstring *status)
{
	if (m_commandCancellationDeadline != std::chrono::steady_clock::time_point{})
	{
		*status = L"正在等待被控端确认取消。";
		return S_FALSE;
	}
	m_commandCancellationDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	const int result = m_connection->sendTaskMessage(RDSRelayMessageType::CommandCancelRelayMessageType,
		m_activeCommandTaskId, m_sessionId, {});
	if (result != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(result);
	*status = L"已请求中止当前远程命令，正在等待被控端确认…";
	AppendTaskAuditRecord(L"client", L"command-cancel", m_sessionId, m_activeCommandTaskId, L"requested");
	return S_OK;
}

HRESULT RDSClientSessionController::submitCommand(
	const std::wstring &command,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (m_deviceAccessSession && !m_terminalOnlyReady && !m_transportReadiness.isStreaming())
		return E_PENDING;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_activeTerminalTaskId != 0)
	{
		if (!m_terminalReady)
		{
			// Clicking the action button while awaiting terminal approval cancels the pending request.
			return performApplicationAction(RDSApplicationAction::ToggleTerminalApplicationAction, L"", status);
		}
		if (command.empty())
		{
			*status = L"请在输入框中键入指令（如 dir / ipconfig / ver）后按回车发送。";
			return S_FALSE;
		}
		std::vector<std::uint8_t> input;
		if (EncodeTaskText(command, &input)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return E_INVALIDARG;
		const int inputResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::TerminalInputRelayMessageType,
			m_activeTerminalTaskId,
			m_sessionId,
			input);
		if (inputResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(inputResult);
		*status = L"> " + command;
		AppendTaskAuditRecord(
			L"client",
			L"terminal-input",
			m_sessionId,
			m_activeTerminalTaskId,
			L"submitted");
		return S_OK;
	}
	if (m_activeCommandTaskId != 0)
		return cancelCommandRequest(status);
	if (command.empty())
	{
		*status = L"请先在输入框中键入要执行的命令。";
		return S_FALSE;
	}

	RDSCommandOffer offer;
	offer.command = command;
	std::vector<std::uint8_t> payload;
	if (EncodeCommandOffer(offer, &payload)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return E_INVALIDARG;
	const std::uint64_t requestId = m_nextTaskId++;
	const int sendResult = m_connection->sendTaskMessage(
		RDSRelayMessageType::CommandOfferRelayMessageType,
		requestId,
		m_sessionId,
		payload);
	if (sendResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(sendResult);
	m_activeCommandTaskId = requestId;
	m_commandAwaitingApproval = true;
	notifyViewerOptionsState();
	*status = L"已提交单条命令「" + command + L"」，等待被控端本机点击「允许」（确认期间远程键鼠已暂停）。";
	AppendTaskAuditRecord(L"client", L"command-offered", m_sessionId, requestId, L"pending");
	return S_OK;
}

HRESULT RDSClientSessionController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	if (m_deviceAccessSession
		&& !(m_fileOnlySession ? m_fileSessionReady : (m_terminalOnlyReady || m_transportReadiness.isStreaming())))
		return E_PENDING;
	const HRESULT result = m_fileTasks.offerFile(path, status);
	notifyViewerOptionsState();
	return result;
}

bool RDSClientSessionController::isListingRequest(const RDSRelaySessionId &sessionId, std::uint64_t requestId) const
{
	return sessionId == m_sessionId && m_listingRequested && requestId != 0 && requestId == m_activeFileBrowseTaskId;
}

void RDSClientSessionController::setFileRequireHostAuth(bool requireHostAuth)
{
	m_fileRequireHostAuth = requireHostAuth;
}

void RDSClientSessionController::setTerminalOnlyMode(bool terminalOnly)
{
	m_terminalOnlySession = terminalOnly;
}

bool RDSClientSessionController::isTerminalOnlyMode() const
{
	return m_terminalOnlySession;
}

bool RDSClientSessionController::isRdpDegradedFallback() const
{
	return m_rdpDegradedFallback;
}

bool RDSClientSessionController::supportsManagedFiles() const
{
	return (m_fileOnlySession && m_fileSessionReady && m_managedFileSession)
		|| m_terminalOnlyReady
		|| (!m_fileOnlySession && m_transportReadiness.isStreaming());
}

RDSFileProgress RDSClientSessionController::fileProgress() const
{
	return m_fileTasks.fileProgress();
}

RDSConnectionCounters RDSClientSessionController::kcpCounters() const
{
	RDSConnectionCounters counters = m_kcpSession ? m_kcpSession->connectionCounters() : RDSConnectionCounters{};
	if (m_pendingProbeSeq != 0)
	{
		const auto pendingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - m_pendingProbeSentAt).count();
		counters.channelProbeWaitMilliseconds = static_cast<int>((std::min<long long>)(pendingMs, 60000LL));
	}
	counters.channelRttMilliseconds = m_measuredChannelRttMs;
	counters.peakChannelRttMilliseconds = m_peakChannelRttMs;
	counters.channelProbeTimedOut = m_channelProbeTimedOut;
	counters.hostQueueMilliseconds = m_hostReportedQueueMs;
	counters.hostPendingKb = m_hostReportedPendingKb;
	counters.clientBridgeBlockedMs = m_bridge
		? static_cast<int>((std::min<std::uint64_t>)(m_bridge->currentSendBlockedMilliseconds(), 60000ULL))
		: 0;
	counters.hasViewerPaintCounter = m_viewer.hasPaintCounter();
	counters.viewerPaintFrames = m_viewer.paintFrameCount();
	counters.hostDisplaySummary = buildHostDisplaySummary();
	return counters;
}

HWND RDSClientSessionController::viewerSurface() const
{
	return m_transportReadiness.isStreaming() ? m_viewer.surfaceWindow() : nullptr;
}

bool RDSClientSessionController::isWhiteboardOpening() const
{
	return m_whiteboardDeadline != std::chrono::steady_clock::time_point();
}

long RDSClientSessionController::viewerColorDepth() const
{
	return m_displayQualityLevel;
}

bool RDSClientSessionController::isRemoteWallpaperHidden() const
{
	return m_remoteWallpaperHidden;
}

RDSViewerCursorMode RDSClientSessionController::cursorMode() const
{
	return m_viewer.cursorMode();
}

bool RDSClientSessionController::isDotCursorEnabled() const
{
	return m_viewer.isDotCursorEnabled();
}

RDSViewerScaleMode RDSClientSessionController::scaleMode() const
{
	return m_viewer.scaleMode();
}

bool RDSClientSessionController::isTerminalPending() const
{
	return m_terminalState == RDSTerminalState::RequestingTerminalState;
}

bool RDSClientSessionController::isTerminalReady() const
{
	return m_terminalState == RDSTerminalState::ReadyTerminalState;
}

RDSTerminalState RDSClientSessionController::terminalState() const
{
	return m_terminalState;
}

bool RDSClientSessionController::isAwaitingHostLocalApproval() const
{
	return m_fileTasks.isWaitingForApproval()
		|| m_terminalState == RDSTerminalState::RequestingTerminalState
		|| m_rdpBatchAwaitingApproval
		|| m_commandAwaitingApproval
		|| (m_activeFileBrowseTaskId != 0 && m_fileRequireHostAuth)
		|| m_activeDiagnosticTaskId != 0;
}

void RDSClientSessionController::syncViewerControlCursorState()
{
	m_viewer.setControlGranted(m_controlGranted && !isAwaitingHostLocalApproval());
}

void RDSClientSessionController::setFlashBanner(
	RDSBannerTone tone, std::wstring text, std::chrono::seconds duration)
{
	m_flashBanner.tone = tone;
	m_flashBanner.text = std::move(text);
	m_flashBannerExpiresAt = std::chrono::steady_clock::now() + duration;
}

std::wstring RDSClientSessionController::buildHostDisplaySummary() const
{
	std::wstring summary;
	if (m_hasHostDisplayStatus)
	{
		const bool viewerSupportsGfx = m_viewer.supportsGfxDecoding();
		const bool viewerSupportsAvc = m_viewer.supportsAvcDecoding();
		const long effectiveDepth = (m_hostModernCapture && viewerSupportsGfx)
			? 32
			: ((m_hostModernCapture && !viewerSupportsGfx && m_viewer.colorDepth() > 0)
				? (std::min)(m_hostColorDepth, m_viewer.colorDepth())
				: m_hostColorDepth);
		summary = m_hostModernCapture ? L"Win10/11 " : L"Win7/8 ";
		summary += std::to_wstring(effectiveDepth) + L"位色";
		if (m_hostModernCapture)
			summary += viewerSupportsAvc ? L" AVC" : (viewerSupportsGfx ? L" GFX" : L" 位图回退");
		summary += m_hostAnimationsSuppressed ? L" · 已关动画" : L" · 保留动画";
		summary += m_hostPacingSupported ? L" · 支持动态限速" : L" · 不支持采集限速";
	}
	if (!m_fileOnlySession && m_transportReadiness.isStreaming())
	{
		if (!summary.empty())
			summary += L" · ";
		summary += m_viewer.isHardwareModeEnabled() ? L"GPU渲染" : L"GDI渲染";
		if (m_viewer.isSmartSizingActive())
			summary += L" · 缩放(Smart)";
		else if (m_viewer.appliedZoomLevel() != 100UL)
			summary += L" · 缩放(" + std::to_wstring(m_viewer.appliedZoomLevel()) + L"%)";
		else
			summary += L" · 真1:1";
	}
	return summary;
}

void RDSClientSessionController::pollLatencyProbe(std::chrono::steady_clock::time_point now)
{
	if (!m_displayOptionsChannelReady || !m_transportReadiness.isStreaming())
		return;
	if (now >= m_nextWeakNetworkSampleAt)
	{
		m_nextWeakNetworkSampleAt = now + CHANNEL_PROBE_INTERVAL;
		updateWeakNetworkStatus(now);
	}
	if (m_pendingProbeSeq != 0)
	{
		if (now - m_pendingProbeSentAt < CHANNEL_PROBE_TIMEOUT)
			return;
		m_pendingProbeSeq = 0;
		m_pendingProbeSentAt = {};
		m_channelProbeTimedOut = true;
	}
	if (now < m_nextProbeAt)
		return;
	RDSDisplayTelemetryMessage probe;
	probe.operation = RDSDisplayTelemetryOperation::LatencyProbeDisplayTelemetry;
	probe.sequence = m_nextLatencyProbeSeq++;
	if (m_channelProbeTimedOut)
	{
		probe.clientLagMs = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(CHANNEL_PROBE_TIMEOUT).count());
	}
	else if (m_measuredChannelRttMs > 0
		&& m_lastProbeReplyAt != std::chrono::steady_clock::time_point{}
		&& (now - m_lastProbeReplyAt) <= std::chrono::seconds(5))
	{
		probe.clientLagMs = static_cast<std::uint64_t>(m_measuredChannelRttMs);
	}
	if (SUCCEEDED(m_viewer.sendDisplayTelemetry(probe)))
	{
		m_pendingProbeSeq = probe.sequence;
		m_pendingProbeSentAt = now;
		m_nextProbeAt = now + CHANNEL_PROBE_INTERVAL;
	}
	else
	{
		m_nextProbeAt = now + std::chrono::milliseconds(500);
	}
}

void RDSClientSessionController::updateWeakNetworkStatus(std::chrono::steady_clock::time_point now)
{
	if (!m_transportReadiness.isStreaming() || !m_kcpSession)
		return;
	const RDSConnectionCounters counters = kcpCounters();
	double lossPct = 0.0;
	if (counters.lossDenominator > m_lastWeakNetLossDen
		&& counters.lossNumerator >= m_lastWeakNetLossNum)
	{
		const double num = static_cast<double>(counters.lossNumerator - m_lastWeakNetLossNum);
		const double den = static_cast<double>(counters.lossDenominator - m_lastWeakNetLossDen);
		if (den >= 8.0)
			lossPct = (std::min)(100.0, num * 100.0 / den);
	}
	m_lastWeakNetLossNum = counters.lossNumerator;
	m_lastWeakNetLossDen = counters.lossDenominator;

	const int rttMs = counters.rttMilliseconds;
	const int recentRtt = now - m_lastProbeReplyAt < 2 * CHANNEL_PROBE_INTERVAL
		? counters.channelRttMilliseconds : -1;
	const int lagMs = (std::max)(recentRtt, counters.channelProbeWaitMilliseconds);
	const bool severeNow = (rttMs >= 240) || (lossPct >= 8.0) || (lagMs >= 1000) || counters.channelProbeTimedOut;
	if (severeNow)
		++m_severeNetworkStreak;
	else
		m_severeNetworkStreak = 0;

	// Connection Details shows probe results without resizing the RDP viewport.
	if (m_severeNetworkStreak < 4U || m_weakNetworkAutoDowngraded
		|| m_displayQualityPending || m_displayQualityLevel <= 16)
		return;
	const RDSDisplayOptionOperation operation = m_displayQualityLevel >= 32
		? RDSDisplayOptionOperation::QualityBalancedDisplayOption
		: RDSDisplayOptionOperation::QualityFastDisplayOption;
	if (SUCCEEDED(m_viewer.sendDisplayOption(operation)))
	{
		m_weakNetworkAutoDowngraded = true;
		m_weakNetworkAutoDowngradeConfirmed = false;
		m_displayQualityPending = true;
		m_displayQualityDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		notifyViewerOptionsState();
	}
}

HRESULT RDSClientSessionController::stopRecording()
{
	if (!m_recordingPending)
		return S_FALSE;
	const HRESULT result = m_screenRecorder.stop();
	m_recordingPending = false;
	AppendTaskAuditRecord(L"client", L"recording-stopped", m_sessionId, 0,
		SUCCEEDED(result) ? L"completed" : L"failed");
	return result;
}

RDSViewerBanner RDSClientSessionController::viewerBanner() const
{
	const auto now = std::chrono::steady_clock::now();
	// 1. Highest priority: host-side local approval pause notices (Amber — remote input paused!).
	if (m_fileTasks.isWaitingForApproval())
	{
		return {RDSBannerTone::AmberBannerTone, m_fileTasks.bannerSummary(m_remoteReceiveFolder)};
	}
	if (m_terminalState == RDSTerminalState::RequestingTerminalState)
	{
		int remaining = 30;
		if (m_terminalRequestDeadline != std::chrono::steady_clock::time_point{})
		{
			const auto ms = m_terminalRequestDeadline > now
				? std::chrono::duration_cast<std::chrono::milliseconds>(m_terminalRequestDeadline - now).count()
				: 0LL;
			remaining = (std::min)(30, static_cast<int>((ms + 999LL) / 1000LL));
		}
		return {RDSBannerTone::AmberBannerTone,
			L"等待被控端本机批准交互终端（剩余 " + std::to_wstring(remaining)
			+ L" 秒，确认期间远程键鼠已暂停）——点击「取消申请」可中止。"};
	}
	if (m_rdpBatchAwaitingApproval || m_commandAwaitingApproval)
	{
		return {RDSBannerTone::AmberBannerTone,
			L"等待被控端本机确认执行命令——确认期间远程键鼠已暂停，请在被控端电脑点击「允许」或「拒绝」。"};
	}
	if (m_controlPending && m_transportReadiness.isStreaming() && !m_controlGranted)
	{
		return {RDSBannerTone::AmberBannerTone,
			L"已发送控制权请求，请在被控端电脑弹出的「确认远程控制请求」窗口中点击「是」允许控制。"};
	}
	if (m_activeFileBrowseTaskId != 0 && m_fileRequireHostAuth)
	{
		return {RDSBannerTone::AmberBannerTone,
			L"等待被控端本机确认目录／文件授权——确认期间远程键鼠已暂停，请在被控端电脑操作。"};
	}
	if (m_activeDiagnosticTaskId != 0)
	{
		return {RDSBannerTone::AmberBannerTone,
			L"等待被控端本机确认采集诊断摘要——确认期间远程键鼠已暂停，请在被控端电脑操作。"};
	}
	// 2. Active file transfer progress or verification / recent completion result.
	const RDSFileBannerStage fileStage = m_fileTasks.bannerStage();
	if (fileStage != RDSFileBannerStage::NoneFileBannerStage)
	{
		RDSBannerTone tone = RDSBannerTone::BlueBannerTone;
		if (fileStage == RDSFileBannerStage::CompletedFileBannerStage)
			tone = RDSBannerTone::GreenBannerTone;
		else if (fileStage == RDSFileBannerStage::FailedFileBannerStage)
			tone = RDSBannerTone::RedBannerTone;
		return {tone, m_fileTasks.bannerSummary(m_remoteReceiveFolder)};
	}
	// 3. Active recording indicator stays in the top toolbar / fullscreen pill so no bottom
	//    red banner squeezes the viewport or forces 16bpp GDI StretchBlt in fullscreen.
	// 4. Terminal closing notice.
	if (m_terminalState == RDSTerminalState::ClosingTerminalState)
	{
		return {RDSBannerTone::BlueBannerTone, L"正在关闭远程交互终端，请稍候…"};
	}
	// 5. Short-lived confirmation/error flash banner (terminal ready / timeout / rejected).
	if (m_flashBanner.tone != RDSBannerTone::NoneBannerTone
		&& !m_flashBanner.text.empty()
		&& now < m_flashBannerExpiresAt)
	{
		return m_flashBanner;
	}
	// 6. RDP-missing automatic degraded fallback or explicit Pure Terminal / AI mode banner.
	if (m_rdpDegradedFallback)
	{
		return {RDSBannerTone::AmberBannerTone,
			L"检测到 RDP 桌面组件不可用，已自动降级为纯 TLS 终端／AI 排障与文件传输应急通道（点击「远程终端」或「AI 诊断」开始）"};
	}
	if (m_terminalOnlySession)
	{
		if (m_terminalOnlyReady)
		{
			return {RDSBannerTone::BlueBannerTone,
				L"纯 TLS 加密终端／AI 排障通道已就绪 —— 请先点左上角「开终端」一次授权进入持久交互 CMD（原样显示盘符与目录）；或点「AI诊断」「传文件」"};
		}
		return {RDSBannerTone::BlueBannerTone,
			L"正在建立纯 TLS 加密终端／AI 排障通道（无需 RDP 与 UDP）…"};
	}
	return {};
}

std::wstring RDSClientSessionController::hostApprovalBannerText() const
{
	return viewerBanner().text;
}

void RDSClientSessionController::setViewerWindowActive(bool active)
{
	if (m_viewerWindowActive == active)
		return;
	m_viewerWindowActive = active;
	if (m_viewer.cursorMode() != RDSViewerCursorMode::HiddenLocalCursorMode)
		syncHostCursorVisibility(true);
}

bool RDSClientSessionController::focusViewerInput()
{
	m_viewer.focusViewer();
	return m_viewer.surfaceWindow() != nullptr;
}

HRESULT RDSClientSessionController::beginFileJob(const RDSFileJob &job, std::uint64_t *requestId, std::wstring *status)
{
	if (requestId == nullptr || status == nullptr)
		return E_POINTER;
	if (!supportsManagedFiles() || !IsFileDirectoryScope(job.scope))
		return E_ACCESSDENIED;
	const auto progress = m_fileTasks.fileProgress();
	if (progress.state == RDSFileProgressState::WaitingFileProgressState
		|| progress.state == RDSFileProgressState::TransferringFileProgressState)
	{
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	}
	const auto kind = job.directory ? RDSFileOfferKind::FolderFileOfferKind : RDSFileOfferKind::ManagedFileOfferKind;
	if (job.upload)
	{
		RDSFileOffer placement;
		placement.kind = kind;
		placement.fileName = std::filesystem::path(job.source).filename().wstring();
		placement.scope = job.scope;
		placement.folder = job.destination;
		m_managedPullId = 0;
		return m_fileTasks.offerManagedFile(job.source, placement, 0, requestId, status);
	}
	if (!IsSafeRemoteRelativePath(job.source, false) || !HasSafePathComponents(job.destination, false))
		return E_ACCESSDENIED;
	const std::wstring command = std::wstring(MANAGED_FILE_PULL_PREFIX)
		+ (job.directory ? L"D\n" : L"F\n") + job.scope + L"\n" + job.source;
	std::vector<std::uint8_t> payload;
	if (EncodeTaskText(command, &payload) != RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return E_INVALIDARG;
	const std::uint64_t id = m_nextTaskId++;
	const int result = m_connection->sendTaskMessage(RDSRelayMessageType::FilePullRequestRelayMessageType, id, m_sessionId, payload);
	if (result != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(result);
	m_managedPull = job;
	m_managedPullId = id;
	m_fileTasks.expectManagedFile(id);
	*requestId = id;
	return S_OK;
}

bool RDSClientSessionController::supportsApplicationAction(
	RDSApplicationAction action) const
{
	if (action == RDSApplicationAction::ToggleRecordingApplicationAction)
		return !m_fileOnlySession && !m_terminalOnlySession;
	if (action == RDSApplicationAction::ToggleWhiteboardApplicationAction)
		return !m_terminalOnlySession && m_whiteboardChannelReady && m_controlGranted && m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::ClearWhiteboardApplicationAction)
		return !m_terminalOnlySession && m_controlGranted && m_whiteboard.isOpen();
	if (action == RDSApplicationAction::ToggleDotCursorApplicationAction
		|| action == RDSApplicationAction::CycleScaleModeApplicationAction)
		return !m_terminalOnlySession && m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::CycleColorDepthApplicationAction
		|| action == RDSApplicationAction::ToggleRemoteWallpaperApplicationAction
		|| action == RDSApplicationAction::CycleSharedDisplayApplicationAction)
		return !m_terminalOnlySession && !m_fileOnlySession && m_displayOptionsChannelReady && m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::ToggleRemoteAudioApplicationAction)
		return !m_terminalOnlySession && !m_fileOnlySession && m_audioChannelReady && m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::SubmitRdpBatchApplicationAction)
		return !m_terminalOnlySession;
	return action == RDSApplicationAction::RequestDiagnosticsApplicationAction
		|| action == RDSApplicationAction::ToggleTerminalApplicationAction
		|| action == RDSApplicationAction::OfferBackupApplicationAction
		|| action == RDSApplicationAction::CancelFileTasksApplicationAction
		|| action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
		|| action == RDSApplicationAction::DownloadRemoteFileApplicationAction;
}

void RDSClientSessionController::resetControlBoundDisplayState()
{
	// Releasing/revoking control preserves viewing quality mode, wallpaper setting,
	// and host telemetry; only control-bound batch & cursor hide states are cleared.
	m_rdpBatchGeneration = 0;
	m_hostCursorSyncRetryAt = {};
	m_nextCursorHookRefreshAt = {};
	m_hostCursorSyncAttempts = 0;
	m_viewer.setControlGranted(false);
	m_viewer.setHostCursorHidden(false);
}

void RDSClientSessionController::resetDisplayOptionState()
{
	resetControlBoundDisplayState();
	stopRemoteAudio();
	m_remoteWallpaperHidden = false;
	m_remoteWallpaperPending = false;
	m_remoteWallpaperDeadline = {};
	m_displayQualityLevel = 32;
	m_displayQualityPending = false;
	m_displayQualityRejected = false;
	m_displayQualityDeadline = {};
	m_hasHostDisplayStatus = false;
	m_hostModernCapture = true;
	m_hostPacingSupported = true;
	m_hostColorDepth = 32;
	m_hostAnimationsSuppressed = false;
	m_hostMirrorCursorSupported = false;
	m_viewerCapabilitySent = false;
	m_lastRequestedColorDepth = 0;
	m_hasHostControlPolicy = false;
	m_hostRequiresControlApproval = false;
	m_hostControlOccupied = false;
	m_controlDeniedAfterRequest = false;
	m_remoteReceiveFolder.clear();
	m_nextLatencyProbeSeq = 1;
	m_pendingProbeSeq = 0;
	m_pendingProbeSentAt = {};
	m_nextProbeAt = {};
	m_lastProbeReplyAt = {};
	m_nextWeakNetworkSampleAt = {};
	m_measuredChannelRttMs = -1;
	m_peakChannelRttMs = -1;
	m_channelProbeTimedOut = false;
	m_hostReportedQueueMs = -1;
	m_hostReportedPendingKb = 0;
	m_lastWeakNetLossNum = 0;
	m_lastWeakNetLossDen = 0;
	m_severeNetworkStreak = 0;
	m_weakNetworkAutoDowngraded = false;
	m_weakNetworkAutoDowngradeConfirmed = false;
	m_flashBanner = {};
	m_flashBannerExpiresAt = {};
	m_viewer.setHostCursorKind(RDSHostCursorKind::UnknownHostCursorKind);
}

void RDSClientSessionController::syncHostCursorVisibility(bool resetAttempts)
{
	if (resetAttempts)
	{
		m_hostCursorSyncAttempts = 0;
		m_hostCursorSyncRetryAt = {};
	}
	if (!m_controlGranted || !m_displayOptionsChannelReady || !m_transportReadiness.isStreaming())
		return;
	const bool wantHostHidden = m_viewerWindowActive
		&& !isAwaitingHostLocalApproval()
		&& (m_viewer.cursorMode() != RDSViewerCursorMode::HiddenLocalCursorMode);
	if (!wantHostHidden)
		m_viewer.setHostCursorHidden(false);
	const HRESULT result = m_viewer.sendDisplayOption(wantHostHidden
		? RDSDisplayOptionOperation::HideHostCursorDisplayOption
		: RDSDisplayOptionOperation::ShowHostCursorDisplayOption);
	if (m_hostCursorSyncAttempts < 6U)
		++m_hostCursorSyncAttempts;
	const int retryMs = m_hostCursorSyncAttempts < 6U
		? (SUCCEEDED(result) ? 450 : 250)
		: 2500;
	m_hostCursorSyncRetryAt = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(retryMs);
}

void RDSClientSessionController::stopRemoteAudio()
{
	m_remoteAudioEnabled = false;
	m_remoteAudioConfirmed = false;
	m_remoteAudioHandshakeDeadline = {};
	m_audioPlayer.stop();
	m_audioDecodeBuffer.clear();
}

void RDSClientSessionController::receiveAudio(long sender, const RDSAudioChannelMessage &message)
{
	if (sender != CONST_ATTENDEE_ID_HOST || !m_transportReadiness.isStreaming())
		return;
	switch (message.kind)
	{
	case RDSAudioChannelMessageKind::AudioData:
		if (m_remoteAudioEnabled
			&& DecodeImaAdpcmStereoPacket(
				message.payload.data(),
				message.payload.size(),
				&m_audioDecodeBuffer))
		{
			const bool newlyConfirmed = !m_remoteAudioConfirmed;
			m_remoteAudioConfirmed = true;
			m_remoteAudioHandshakeDeadline = {};
			if (newlyConfirmed)
				notifyViewerOptionsState();
			m_audioPlayer.pushPcmStereo24k(
				m_audioDecodeBuffer.data(),
				m_audioDecodeBuffer.size() / 2U);
			if (m_recordingPending)
			{
				m_screenRecorder.pushAudioPcm(
					m_audioDecodeBuffer.data(),
					m_audioDecodeBuffer.size() / 2U);
			}
		}
		break;
	case RDSAudioChannelMessageKind::StateStarted:
		if (m_remoteAudioEnabled)
		{
			m_remoteAudioConfirmed = true;
			m_remoteAudioHandshakeDeadline = {};
			notifyViewerOptionsState();
		}
		break;
	case RDSAudioChannelMessageKind::StateStopped:
		if (m_remoteAudioEnabled)
		{
			stopRemoteAudio();
			notifyViewerOptionsState();
		}
		break;
	case RDSAudioChannelMessageKind::StateError:
	{
		stopRemoteAudio();
		std::wstring text;
		if (message.errorCode == L"nodevice")
			text = L"✕ 被控端未检测到可用音频播放设备（请检查虚拟机声卡或输出设备）。";
		else if (message.errorCode == L"noservice")
			text = L"✕ 被控端 Windows Audio 服务未运行，无法采集声音。";
		else if (message.errorCode == L"inuse")
			text = L"✕ 被控端音频设备正被独占占用，无法共享声音。";
		else if (message.errorCode == L"unsupported")
			text = L"✕ 被控端音频混音格式暂不受支持。";
		else if (message.errorCode == L"sendfail")
			text = L"✕ 远程声音发送连续失败，已自动关闭（可重新点击「声音:关」开启）。";
		else
			text = L"✕ 被控端无法开启音频共享（" + message.errorCode + L"）。";
		setFlashBanner(RDSBannerTone::RedBannerTone, text, std::chrono::seconds(6));
		notifyViewerOptionsState();
		break;
	}
	default:
		break;
	}
}

void RDSClientSessionController::receiveDisplayTelemetry(long sender, RDSDisplayTelemetryMessage message)
{
	if (sender != CONST_ATTENDEE_ID_HOST || !m_transportReadiness.isStreaming())
		return;
	if (message.operation == RDSDisplayTelemetryOperation::HostStatusDisplayTelemetry)
	{
		const bool mirrorChanged = !m_hasHostDisplayStatus
			|| (m_hostMirrorCursorSupported != message.mirrorCursorSupported);
		m_hasHostDisplayStatus = true;
		m_hostModernCapture = message.modernCapture;
		m_hostPacingSupported = message.pacingSupported;
		m_hostColorDepth = message.colorDepth;
		m_hostAnimationsSuppressed = message.animationsSuppressed;
		m_hostMirrorCursorSupported = message.mirrorCursorSupported;
		const bool viewerSupportsGfx = m_viewer.supportsGfxDecoding();
		const bool legacyBitmapPair = !m_hostModernCapture || !viewerSupportsGfx;
		// Tell Win10/11 hosts whether this viewer can decode RDP8+ GFX/AVC. Legacy Win7 viewers
		// (mstscax 7.0/7.1) fall back to bitmap tiles where pre-Open 16bpp + tuned pacing are needed;
		// Win8/8.1/10/11 viewers negotiate GPU RDPGFX/AVC cleanly.
		if (m_hostModernCapture && !m_viewerCapabilitySent)
		{
			const RDSDisplayOptionOperation capOp = viewerSupportsGfx
				? RDSDisplayOptionOperation::ViewerModernDisplayOption
				: RDSDisplayOptionOperation::ViewerLegacyDisplayOption;
			if (SUCCEEDED(m_viewer.sendDisplayOption(capOp)))
				m_viewerCapabilitySent = true;
		}
		if (!m_displayQualityPending)
		{
			m_displayQualityLevel = message.qualityMode == 0 ? 16
				: (message.qualityMode == 1 ? 24 : 32);
		}
		long desiredViewerDepth = m_hostColorDepth;
		if (m_hostModernCapture && !viewerSupportsGfx && m_lastRequestedColorDepth == 0 && desiredViewerDepth > 16)
			desiredViewerDepth = 16;
		if (legacyBitmapPair
			&& (desiredViewerDepth == 16 || desiredViewerDepth == 24 || desiredViewerDepth == 32)
			&& m_viewer.colorDepth() != desiredViewerDepth
			&& m_lastRequestedColorDepth != desiredViewerDepth)
		{
			m_lastRequestedColorDepth = desiredViewerDepth;
			(void)m_viewer.requestColorDepth(desiredViewerDepth);
		}
		else if (m_hostModernCapture && viewerSupportsGfx && m_viewer.colorDepth() != 32
			&& m_lastRequestedColorDepth != 32)
		{
			m_lastRequestedColorDepth = 32;
			(void)m_viewer.requestColorDepth(32);
		}
		const long effectiveDepth = (m_hostModernCapture && viewerSupportsGfx)
			? 32
			: ((m_hostModernCapture && !viewerSupportsGfx && m_viewer.colorDepth() > 0)
				? (std::min)(m_hostColorDepth, m_viewer.colorDepth())
				: m_hostColorDepth);
		// Both 16bpp (~70 ms) and 24bpp (~23 ms) incur heavy CPU GDI StretchBlt penalties vs 1:1 BitBlt
		// (~4.1 ms / ~1.7 ms); skip tiny 101%-115% upscale on legacy bitmap sessions.
		m_viewer.setAvoidSmallUpscale(legacyBitmapPair && effectiveDepth <= 24);
		if (mirrorChanged && m_controlGranted)
			syncHostCursorVisibility(true);
		notifyViewerOptionsState();
		return;
	}
	if (message.operation == RDSDisplayTelemetryOperation::LatencyReplyDisplayTelemetry)
	{
		if (m_pendingProbeSeq == 0 || message.sequence != m_pendingProbeSeq)
			return;
		const auto now = std::chrono::steady_clock::now();
		const auto elapsed = now - m_pendingProbeSentAt;
		m_pendingProbeSeq = 0;
		m_pendingProbeSentAt = {};
		m_channelProbeTimedOut = elapsed >= CHANNEL_PROBE_TIMEOUT;
		if (m_channelProbeTimedOut)
			return;
		m_lastProbeReplyAt = now;
		m_measuredChannelRttMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
		m_peakChannelRttMs = (std::max)(m_peakChannelRttMs, m_measuredChannelRttMs);
		m_hostReportedQueueMs = static_cast<int>((std::min<std::uint64_t>)(message.hostQueueMs, 60000ULL));
		m_hostReportedPendingKb = static_cast<std::size_t>(message.hostPendingKb);
		return;
	}
	if (message.operation == RDSDisplayTelemetryOperation::ReceiveFolderDisplayTelemetry)
	{
		m_remoteReceiveFolder = std::move(message.text);
		notifyViewerOptionsState();
		return;
	}
	if (message.operation == RDSDisplayTelemetryOperation::SharedDisplayStatusDisplayTelemetry)
	{
		const std::wstring banner = L"当前共享屏幕：" + message.text;
		setFlashBanner(RDSBannerTone::BlueBannerTone, banner, std::chrono::seconds(4));
		m_viewer.resize(0, 0);
		m_whiteboard.syncToSurface();
		notifyViewerOptionsState();
		return;
	}
	if (message.operation == RDSDisplayTelemetryOperation::ControlPolicyDisplayTelemetry)
	{
		const bool changed = !m_hasHostControlPolicy
			|| m_hostRequiresControlApproval != message.requireControlApproval
			|| m_hostControlOccupied != message.controlOccupied;
		m_hasHostControlPolicy = true;
		m_hostRequiresControlApproval = message.requireControlApproval;
		m_hostControlOccupied = message.controlOccupied;
		if (changed)
		{
			if (!m_controlGranted && !m_controlPending && !m_controlDeniedAfterRequest
				&& m_flashBanner.tone == RDSBannerTone::BlueBannerTone
				&& m_flashBanner.text.find(L"当前为仅观看模式") == 0
				&& m_flashBannerExpiresAt > std::chrono::steady_clock::now())
			{
				const int reason = controlViewOnlyReasonCode();
				if (reason == 1)
					m_flashBanner.text = L"当前为仅观看模式（被控端需本机同意），点击工具栏「请求控制」可申请键鼠权限。";
				else if (reason == 2)
					m_flashBanner.text = L"当前为仅观看模式（已有其他控制端正在控制），稍后可点击「请求控制」。";
			}
			notifyViewerOptionsState();
		}
	}
}

int RDSClientSessionController::controlViewOnlyReasonCode() const
{
	if (m_controlGranted)
		return 0;
	if (m_hasHostControlPolicy && m_hostControlOccupied)
		return 2;
	if (m_controlDeniedAfterRequest)
		return 3;
	if (m_hasHostControlPolicy && m_hostRequiresControlApproval)
		return 1;
	return 0;
}

void RDSClientSessionController::receiveDisplayOption(long sender, RDSDisplayOptionOperation operation)
{
	if (sender != CONST_ATTENDEE_ID_HOST || !m_transportReadiness.isStreaming())
		return;
	switch (operation)
	{
	case RDSDisplayOptionOperation::HideHostCursorDisplayOption:
		m_viewer.setHostCursorHidden(true);
		m_hostCursorSyncAttempts = 0;
		return;
	case RDSDisplayOptionOperation::ShowHostCursorDisplayOption:
		m_viewer.setHostCursorHidden(false);
		m_hostCursorSyncAttempts = 0;
		// When Win7 auto-restored its cursor due to local physical mouse activity,
		// give a brief grace window before re-requesting smooth local tracking.
		if (!m_hostMirrorCursorSupported && m_viewer.cursorMode() != RDSViewerCursorMode::HiddenLocalCursorMode)
			m_hostCursorSyncRetryAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(1800);
		return;
	case RDSDisplayOptionOperation::HostCursorArrowDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::ArrowHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorIBeamDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::IBeamHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorHandDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::HandHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::SizeWEHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::SizeNSHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::SizeNWSEHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::SizeNESWHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorWaitDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::WaitHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::SizeAllHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorCrossDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::CrossHostCursorKind);
		return;
	case RDSDisplayOptionOperation::HostCursorOtherDisplayOption:
		m_viewer.setHostCursorKind(RDSHostCursorKind::OtherHostCursorKind);
		return;
	default:
		break;
	}
	if (operation == RDSDisplayOptionOperation::HideWallpaperDisplayOption
		|| operation == RDSDisplayOptionOperation::RestoreWallpaperDisplayOption
		|| operation == RDSDisplayOptionOperation::WallpaperFailedDisplayOption)
	{
		m_remoteWallpaperPending = false;
		m_remoteWallpaperDeadline = {};
		if (operation == RDSDisplayOptionOperation::HideWallpaperDisplayOption)
			m_remoteWallpaperHidden = true;
		else if (operation == RDSDisplayOptionOperation::RestoreWallpaperDisplayOption)
			m_remoteWallpaperHidden = false;
	}
	else if (operation == RDSDisplayOptionOperation::QualityFastDisplayOption
		|| operation == RDSDisplayOptionOperation::QualityBalancedDisplayOption
		|| operation == RDSDisplayOptionOperation::QualityCrispDisplayOption)
	{
		const long previousLevel = m_displayQualityLevel;
		const long activeLevel = operation == RDSDisplayOptionOperation::QualityFastDisplayOption
			? 16
			: (operation == RDSDisplayOptionOperation::QualityCrispDisplayOption ? 32 : 24);
		m_displayQualityRejected = m_displayQualityPending && activeLevel == previousLevel;
		m_displayQualityPending = false;
		m_displayQualityDeadline = {};
		m_displayQualityLevel = activeLevel;
		if (m_displayQualityRejected && m_weakNetworkAutoDowngraded && !m_weakNetworkAutoDowngradeConfirmed)
		{
			m_weakNetworkAutoDowngraded = false;
		}
		else if (!m_displayQualityRejected && m_weakNetworkAutoDowngraded && activeLevel < previousLevel)
		{
			m_weakNetworkAutoDowngradeConfirmed = true;
		}
		else if (activeLevel >= 32)
		{
			m_weakNetworkAutoDowngraded = false;
			m_weakNetworkAutoDowngradeConfirmed = false;
		}
	}
	notifyViewerOptionsState();
}

void RDSClientSessionController::receiveRdpBatchGrant(long sender, RDSRdpBatchMessage message)
{
	if (sender == CONST_ATTENDEE_ID_HOST && message.operation == RDSRdpBatchOperation::GrantRdpBatchOperation
		&& message.controlGeneration > m_rdpBatchGeneration)
		m_rdpBatchGeneration = message.controlGeneration;
}

void RDSClientSessionController::notifyViewerOptionsState()
{
	if (const HWND window = GetAncestor(m_sessionHost, GA_ROOT))
		PostMessageW(window, VIEWER_OPTIONS_CHANGED_MESSAGE, 0, 0);
}

void RDSClientSessionController::receiveWhiteboard(long sender, const RDSWhiteboardMessage &message)
{
	if (sender != CONST_ATTENDEE_ID_HOST || !m_controlGranted || !m_transportReadiness.isStreaming())
		return;
	if (message.operation == RDSWhiteboardOperation::OpenWhiteboardOperation && isWhiteboardOpening())
	{
		const HWND surface = m_viewer.surfaceWindow();
		if (surface != nullptr && m_whiteboard.open(GetAncestor(surface, GA_ROOT), surface,
			[this](const RDSWhiteboardMessage &update) { return m_viewer.sendWhiteboard(update); }))
		{
			m_whiteboard.setSurfaceGeometryQuery([this](RECT *clipBounds, RECT *desktopBounds)
			{
				return m_viewer.queryWhiteboardGeometry(clipBounds, desktopBounds);
			});
			m_whiteboardDeadline = {};
			// Keep client vector preview persistent until clear()/close() (0 ms = no auto-expiry):
			// coordinates are pixel-locked to UIContainerClass, and retiring early caused strokes
			// to briefly disappear before slow Win7 RDP video frames echoed back.
			m_whiteboard.setPreviewHoldMilliseconds(0U);
			notifyWhiteboardState();
		}
	}
	else if (message.operation == RDSWhiteboardOperation::CloseWhiteboardOperation)
	{
		closeWhiteboard();
	}
}

HRESULT RDSClientSessionController::performWhiteboardAction(RDSApplicationAction action, std::wstring *status)
{
	if (!supportsApplicationAction(action))
		return E_ACCESSDENIED;
	if (action == RDSApplicationAction::ClearWhiteboardApplicationAction)
	{
		const HRESULT result = m_viewer.sendWhiteboard({RDSWhiteboardOperation::ClearWhiteboardOperation, {}});
		if (SUCCEEDED(result))
		{
			m_whiteboard.clear();
			*status = L"白板已清空。";
		}
		return result;
	}
	if (isWhiteboardOpening())
		return S_FALSE;
	if (m_whiteboard.isOpen())
	{
		const HRESULT result = m_viewer.sendWhiteboard({RDSWhiteboardOperation::CloseWhiteboardOperation, {}});
		closeWhiteboard();
		*status = L"已结束白板演示。";
		return result;
	}
	m_whiteboardDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	const HRESULT result = m_viewer.sendWhiteboard({RDSWhiteboardOperation::OpenWhiteboardOperation, {}});
	if (FAILED(result))
		closeWhiteboard();
	else
		*status = L"正在开启白板。";
	return result;
}

void RDSClientSessionController::closeWhiteboard()
{
	const bool stateChanged = isWhiteboardOpening() || m_whiteboard.isOpen();
	m_whiteboardDeadline = {};
	m_whiteboard.close();
	if (stateChanged)
		notifyWhiteboardState();
}

void RDSClientSessionController::notifyWhiteboardState()
{
	if (const HWND window = GetAncestor(m_sessionHost, GA_ROOT))
		PostMessageW(window, WHITEBOARD_STATE_CHANGED_MESSAGE, 0, 0);
}

HRESULT RDSClientSessionController::performApplicationAction(
	RDSApplicationAction action,
	const std::wstring &argument,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (action == RDSApplicationAction::ToggleRecordingApplicationAction)
	{
		if (m_recordingPending)
		{
			const HRESULT stopped = stopRecording();
			notifyViewerOptionsState();
			if (FAILED(stopped))
			{
				*status = L"录屏已中断，无法完成视频文件写入。";
				return stopped;
			}
			setFlashBanner(RDSBannerTone::GreenBannerTone,
				L"✓ 录屏已保存至：" + m_recordingPath,
				std::chrono::seconds(5));
			notifyViewerOptionsState();
			*status = L"录屏已停止，视频已保存：" + m_recordingPath;
			return S_OK;
		}
		if (!m_transportReadiness.isStreaming())
		{
			*status = L"请等待远程桌面画面连接成功后再开始录屏。";
			return E_PENDING;
		}
		if (argument.empty())
			return E_INVALIDARG;
		const HWND surface = m_viewer.surfaceWindow();
		const HWND captureTarget = (surface != nullptr && IsWindowVisible(surface)) ? surface : m_sessionHost;
		RECT bounds{};
		if (captureTarget == nullptr || !GetWindowRect(captureTarget, &bounds)
			|| bounds.right <= bounds.left || bounds.bottom <= bounds.top)
		{
			*status = L"当前远程桌面窗口未可见，无法开始录屏。";
			return HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE);
		}
		const std::size_t dot = argument.find_last_of(L'.');
		const bool isMp4 = dot != std::wstring::npos
			&& (_wcsicmp(argument.c_str() + dot, L".mp4") == 0
				|| _wcsicmp(argument.c_str() + dot, L".m4v") == 0);
		const unsigned int targetFps = isMp4 ? 15U : 8U;
		const HRESULT started = m_screenRecorder.start(argument, bounds, targetFps, !isMp4, captureTarget, isMp4);
		if (FAILED(started))
		{
			*status = isMp4
				? L"启动 MP4 (H.264) 录屏失败（当前系统可能缺少 Media Foundation 组件或磁盘空间不足），可在保存对话框改选 AVI 格式。"
				: L"启动录屏失败，请检查目标磁盘空间和写入权限。";
			return started;
		}
		m_recordingPath = argument;
		m_recordingPending = true;
		notifyViewerOptionsState();
		if (isMp4)
		{
			if (m_screenRecorder.isAudioEnabled())
			{
				*status = m_remoteAudioEnabled
					? L"已开始录屏（15 fps H.264 + AAC 远程声音 MP4，自动排除本机工具栏与连接详情），再次点击「停止录屏」保存。"
					: L"已开始录屏（15 fps H.264 + AAC MP4；当前声音已关，点「声音:关」开启后即可同步录入远端声音），再次点击「停止录屏」保存。";
			}
			else
			{
				*status = L"已开始录屏（15 fps H.264 MP4，当前系统缺少 AAC 编码器已回退为无音频），再次点击「停止录屏」保存。";
			}
		}
		else
		{
			*status = L"已开始录屏（8 fps 压缩 AVI，无音频，跟随远端视图窗口），再次点击「停止录屏」保存。";
		}
		AppendTaskAuditRecord(L"client", L"recording-started", m_sessionId, 0, L"active");
		return S_OK;
	}
	if (action == RDSApplicationAction::SubmitRdpBatchApplicationAction)
	{
		if (!m_controlGranted || !m_transportReadiness.isStreaming())
		{
			*status = L"批处理需要先连接远程桌面并取得控制权。";
			return E_ACCESSDENIED;
		}
		if (!m_displayOptionsChannelReady || m_rdpBatchGeneration == 0)
		{
			*status = L"对端未报告支持 RDP 批处理。请确认两端版本与虚拟通道状态。";
			return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
		}
		if (m_activeCommandTaskId != 0 || m_activeTerminalTaskId != 0)
		{
			*status = L"请先结束当前命令或交互终端。";
			return HRESULT_FROM_WIN32(ERROR_BUSY);
		}
		const std::uint64_t requestId = m_nextTaskId++;
		const HRESULT result = m_viewer.sendBatch({RDSRdpBatchOperation::SubmitRdpBatchOperation,
			m_rdpBatchGeneration, requestId, argument});
		if (FAILED(result))
		{
			*status = result == E_INVALIDARG ? L"请在命令栏输入一行批处理命令，长度须符合虚拟通道限制。"
				: L"RDP 虚拟通道发送失败。";
			return result;
		}
		m_activeCommandTaskId = requestId;
		m_rdpBatchAwaitingApproval = true;
		m_rdpBatchApprovalDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
		notifyViewerOptionsState();
		*status = L"批处理已通过 RDP 虚拟通道下发，请被控端本机确认（确认期间远程键鼠已暂停）。";
		AppendTaskAuditRecord(L"client", L"rdp-batch-offered", m_sessionId, requestId, L"pending");
		return S_OK;
	}
	if (action == RDSApplicationAction::ToggleWhiteboardApplicationAction
		|| action == RDSApplicationAction::ClearWhiteboardApplicationAction)
	{
		return performWhiteboardAction(action, status);
	}
	if (action == RDSApplicationAction::CycleSharedDisplayApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_ACCESSDENIED;
		const HRESULT result = m_viewer.sendDisplayOption(RDSDisplayOptionOperation::CycleSharedDisplayOption);
		if (SUCCEEDED(result))
		{
			*status = L"已请求被控端切换共享显示器（将在单屏与全部显示器之间循环）。";
			setFlashBanner(RDSBannerTone::BlueBannerTone, L"正在切换被控端共享显示器…", std::chrono::seconds(2));
		}
		else
		{
			*status = L"发送切屏请求失败，请确认两端已更新至支持远程切屏的版本。";
		}
		notifyViewerOptionsState();
		return result;
	}
	if (action == RDSApplicationAction::CycleColorDepthApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_ACCESSDENIED;
		if (m_displayQualityPending)
		{
			*status = L"正在等待被控端切换显示模式…";
			return S_FALSE;
		}
		const long next = m_displayQualityLevel == 32 ? 24 : (m_displayQualityLevel == 24 ? 16 : 32);
		const RDSDisplayOptionOperation op = next == 16
			? RDSDisplayOptionOperation::QualityFastDisplayOption
			: (next == 32
				? RDSDisplayOptionOperation::QualityCrispDisplayOption
				: RDSDisplayOptionOperation::QualityBalancedDisplayOption);
		m_displayQualityPending = true;
		m_displayQualityDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		const HRESULT result = m_viewer.sendDisplayOption(op);
		if (FAILED(result))
		{
			m_displayQualityPending = false;
			m_displayQualityDeadline = {};
		}
		else
		{
			if (next > m_displayQualityLevel)
				m_weakNetworkAutoDowngradeConfirmed = false;
			const wchar_t *mode = next == 16 ? L"流畅" : (next == 24 ? L"均衡" : L"清晰");
			if (m_hasHostDisplayStatus && !m_hostModernCapture)
			{
				const std::wstring depthLabel = std::to_wstring(m_hostColorDepth) + L" 位色深";
				const wchar_t *effect = next == 16
					? L" · 关闭窗口动画 · 优先流畅；等待对端确认）"
					: (next == 24 ? L" · 关闭窗口动画 · 均衡传输；等待对端确认）"
						: L" · 恢复窗口动画；等待对端确认）");
				*status = std::wstring(L"已请求被控端切换为") + mode + L"模式（Win7：" + depthLabel + effect + L"。";
			}
			else
			{
				*status = std::wstring(L"等待被控端确认切换为") + mode + L"模式。";
			}
		}
		notifyViewerOptionsState();
		return result;
	}
	if (action == RDSApplicationAction::ToggleRemoteAudioApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_PENDING;
		if (m_remoteAudioEnabled)
		{
			(void)m_viewer.sendAudioControl(RDSAudioChannelMessageKind::DisableAudio);
			stopRemoteAudio();
			*status = L"已关闭远程声音。";
			notifyViewerOptionsState();
			return S_OK;
		}
		std::wstring localError;
		if (!m_audioPlayer.start(&localError))
		{
			const std::wstring banner = localError == L"nodevice"
				? L"✕ 本机未检测到可用音频播放设备，无法播放远程声音。"
				: (L"✕ 本机音频播放初始化失败（" + localError + L"）。");
			setFlashBanner(RDSBannerTone::RedBannerTone, banner, std::chrono::seconds(6));
			*status = banner;
			notifyViewerOptionsState();
			return E_FAIL;
		}
		const HRESULT sent = m_viewer.sendAudioControl(RDSAudioChannelMessageKind::EnableAudio);
		if (FAILED(sent))
		{
			m_audioPlayer.stop();
			*status = L"无法向被控端发送开启声音请求（对端可能是未支持音频通道的旧版本）。";
			setFlashBanner(RDSBannerTone::AmberBannerTone, *status, std::chrono::seconds(5));
			notifyViewerOptionsState();
			return sent;
		}
		m_remoteAudioEnabled = true;
		m_remoteAudioConfirmed = false;
		m_remoteAudioHandshakeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		*status = L"正在开启远程声音（24 kHz 立体声）…";
		notifyViewerOptionsState();
		return S_OK;
	}
	if (action == RDSApplicationAction::ToggleRemoteWallpaperApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_ACCESSDENIED;
		if (m_remoteWallpaperPending)
		{
			*status = L"正在等待被控端响应壁纸切换…";
			return S_FALSE;
		}
		const bool requestHide = !m_remoteWallpaperHidden;
		m_remoteWallpaperPending = true;
		m_remoteWallpaperDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		const HRESULT result = m_viewer.sendDisplayOption(requestHide
			? RDSDisplayOptionOperation::HideWallpaperDisplayOption
			: RDSDisplayOptionOperation::RestoreWallpaperDisplayOption);
		if (FAILED(result))
		{
			m_remoteWallpaperPending = false;
			m_remoteWallpaperDeadline = {};
		}
		else
		{
			*status = requestHide ? L"已请求被控端临时隐藏壁纸以提升刷新速度（断开自动恢复）。"
				: L"已请求被控端恢复原桌面壁纸。";
		}
		notifyViewerOptionsState();
		return result;
	}
	if (action == RDSApplicationAction::CycleScaleModeApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_PENDING;
		const RDSViewerScaleMode current = m_viewer.scaleMode();
		RDSViewerScaleMode next = RDSViewerScaleMode::SmartFillScaleMode;
		if (current == RDSViewerScaleMode::SmartFillScaleMode)
			next = RDSViewerScaleMode::NativePixelScaleMode;
		else if (current == RDSViewerScaleMode::NativePixelScaleMode)
			next = RDSViewerScaleMode::StretchFillScaleMode;
		m_viewer.setScaleMode(next);
		m_whiteboard.syncToSurface();
		m_viewer.focusViewer();
		notifyViewerOptionsState();
		if (next == RDSViewerScaleMode::SmartFillScaleMode)
			*status = L"已切换为「自适应」：远端更小时原生等比放大铺满，更大时自动缩放到窗口内完整显示。";
		else if (next == RDSViewerScaleMode::NativePixelScaleMode)
			*status = m_viewer.isViewportSmallerThanDesktop()
				? L"已切换为「1:1 极速」：当前非全屏窗口小于远端分辨率，底部任务栏需拖动滚动条查看，点「进入全屏」可完整显示。"
				: L"已切换为「1:1 极速」：关闭拉伸，直接按远端原像素居中绘制（零 CPU 缩放开销）。";
		else
			*status = L"已切换为「铺满」：缩小时拉伸去黑边，放大时按最大无裁剪比例原生填满视口。";
		return S_OK;
	}
	if (action == RDSApplicationAction::ToggleDotCursorApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_PENDING;
		const RDSViewerCursorMode current = m_viewer.cursorMode();
		RDSViewerCursorMode next = RDSViewerCursorMode::StandardCursorMode;
		if (current == RDSViewerCursorMode::StandardCursorMode)
			next = RDSViewerCursorMode::DotCursorMode;
		else if (current == RDSViewerCursorMode::DotCursorMode)
			next = RDSViewerCursorMode::HiddenLocalCursorMode;
		m_viewer.setCursorMode(next);
		syncHostCursorVisibility(true);
		m_viewer.focusViewer();
		notifyViewerOptionsState();
		if (next == RDSViewerCursorMode::StandardCursorMode)
		{
			*status = m_hostMirrorCursorSupported
				? L"已切换为标准本地指针（已请求隐藏远端采集光标，切窗或网页自定义指针时可能出现短暂过渡；被控端同步显示防录屏提示光标）。"
				: L"已切换为标准本地指针（已请求隐藏远端采集光标，切窗或网页自定义指针时可能出现短暂过渡；被控端物理鼠标移动或释放控制立即恢复）。";
		}
		else if (next == RDSViewerCursorMode::DotCursorMode)
		{
			*status = L"已切换为圆点本地指针（已请求隐藏远端采集光标，切窗或自定义指针时可能出现短暂过渡；被控端物理鼠标移动或释放控制自动恢复）。";
		}
		else
		{
			*status = L"已切换为远端原画光标（保留被控端本机采集指针并隐藏本地指针；跟手度取决于远端画面帧率与通道滞后）。";
		}
		return S_OK;
	}
	if (action == RDSApplicationAction::CancelFileTasksApplicationAction)
	{
		m_managedPullId = 0;
		return supportsManagedFiles() ? m_fileTasks.cancelManagedFile(status) : m_fileTasks.cancel(status);
	}
	if (m_fileOnlySession && action != RDSApplicationAction::BrowseRemoteFilesApplicationAction
		&& action != RDSApplicationAction::DownloadRemoteFileApplicationAction)
	{
		return E_ACCESSDENIED;
	}
	if (m_deviceAccessSession
		&& !(m_fileOnlySession ? m_fileSessionReady : (m_terminalOnlyReady || m_transportReadiness.isStreaming())))
		return E_PENDING;
	if (action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
		|| action == RDSApplicationAction::DownloadRemoteFileApplicationAction)
	{
		if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		if (m_activeFileBrowseTaskId != 0)
			return HRESULT_FROM_WIN32(ERROR_BUSY);
		if (action == RDSApplicationAction::DownloadRemoteFileApplicationAction
			&& argument.empty())
			return E_INVALIDARG;
		std::vector<std::uint8_t> request;
		const wchar_t *listPrefix = m_fileRequireHostAuth
			? MANAGED_FILE_LIST_PREFIX
			: MANAGED_FILE_LIST_DIRECT_PREFIX;
		const std::wstring wireArgument = supportsManagedFiles() && action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
			? std::wstring(listPrefix) + argument : argument;
		if (EncodeTaskText(wireArgument, &request) != RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return E_INVALIDARG;
		const std::uint64_t requestId = m_nextTaskId++;
		const int sendResult = m_connection->sendTaskMessage(
			action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
				? RDSRelayMessageType::FileListRequestRelayMessageType
				: RDSRelayMessageType::FilePullRequestRelayMessageType,
			requestId,
			m_sessionId,
			request);
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		m_activeFileBrowseTaskId = requestId;
		m_listingRequested = action == RDSApplicationAction::BrowseRemoteFilesApplicationAction;
		*status = action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
			? (m_fileRequireHostAuth
				? L"正在请求被控端授权共享目录…"
				: L"正在读取远程磁盘目录…")
			: L"正在请求下载远程文件…";
		AppendTaskAuditRecord(
			L"client",
			action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
				? L"file-list-requested" : L"file-pull-requested",
			m_sessionId,
			requestId,
			L"pending");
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
		return m_fileTasks.offerBackup(sourceDirectory, archivePath, status);
	}
	if (action == RDSApplicationAction::ToggleTerminalApplicationAction)
	{
		if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		if (m_terminalState == RDSTerminalState::ClosingTerminalState)
		{
			*status = L"远程交互终端正在关闭，请稍候…";
			return S_FALSE;
		}
		if (m_activeTerminalTaskId != 0)
		{
			const bool wasPending = m_terminalState == RDSTerminalState::RequestingTerminalState;
			const int closeResult = m_connection->sendTaskMessage(
				RDSRelayMessageType::TerminalCloseRelayMessageType,
				m_activeTerminalTaskId,
				m_sessionId,
				{});
			if (closeResult != ERROR_SUCCESS)
				return HRESULT_FROM_WIN32(closeResult);
			if (wasPending)
			{
				m_activeTerminalTaskId = 0;
				m_terminalReady = false;
				m_terminalState = RDSTerminalState::IdleTerminalState;
				m_terminalRequestDeadline = {};
				syncViewerControlCursorState();
				setFlashBanner(RDSBannerTone::BlueBannerTone,
					L"已取消交互终端申请，可随时点击「开终端」重新发起。",
					std::chrono::seconds(4));
			}
			else
			{
				m_terminalReady = false;
				m_terminalState = RDSTerminalState::ClosingTerminalState;
				m_terminalCloseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
			}
			notifyViewerOptionsState();
			*status = wasPending ? L"已取消交互终端申请。" : L"已发送关闭交互终端请求，等待被控端结束会话…";
			return S_OK;
		}
		if (m_activeCommandTaskId != 0)
		{
			*status = L"当前有正在执行的单条命令，请先等待其结束或点击停止。";
			return HRESULT_FROM_WIN32(ERROR_BUSY);
		}
		std::vector<std::uint8_t> openPayload;
		if (EncodeTerminalOpen(TASK_DEFAULT_TERMINAL_TIMEOUT_SECONDS, &openPayload)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return E_UNEXPECTED;
		const std::uint64_t requestId = m_nextTaskId++;
		const int openResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::TerminalOpenRelayMessageType,
			requestId,
			m_sessionId,
			openPayload);
		if (openResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(openResult);
		m_activeTerminalTaskId = requestId;
		m_terminalReady = false;
		m_terminalState = RDSTerminalState::RequestingTerminalState;
		m_terminalRequestDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(33);
		m_terminalCloseDeadline = {};
		syncViewerControlCursorState();
		notifyViewerOptionsState();
		*status = L"已请求开启交互终端，正在等待被控端本机点击「允许」（确认期间远程键鼠已暂停，30 秒超时）。";
		AppendTaskAuditRecord(
			L"client",
			L"terminal-requested",
			m_sessionId,
			requestId,
			L"pending");
		return S_OK;
	}
	if (action != RDSApplicationAction::RequestDiagnosticsApplicationAction)
		return E_NOTIMPL;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_activeDiagnosticTaskId != 0)
		return HRESULT_FROM_WIN32(ERROR_BUSY);

	std::vector<std::uint8_t> payload;
	if (EncodeDiagnosticRequest(TASK_DIAGNOSTIC_ALL, &payload)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return E_UNEXPECTED;
	const std::uint64_t requestId = m_nextTaskId++;
	const int sendResult = m_connection->sendTaskMessage(
		RDSRelayMessageType::DiagnosticRequestRelayMessageType,
		requestId,
		m_sessionId,
		payload);
	if (sendResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(sendResult);
	m_activeDiagnosticTaskId = requestId;
	notifyViewerOptionsState();
	*status = L"已请求采集诊断摘要，请被控端本机确认。";
	AppendTaskAuditRecord(
		L"client",
		L"diagnostic-requested",
		m_sessionId,
		requestId,
		L"pending");
	return S_OK;
}
}
