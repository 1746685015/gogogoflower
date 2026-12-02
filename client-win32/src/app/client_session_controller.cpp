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
#include "remote/invitation_xml.h"
#include "remote/remote_file_browser.h"
#include "remote/task_audit.h"
#include "remote/task_protocol.h"
#include "remote/trusted_device_store.h"

namespace
{
constexpr std::uint64_t KEY_EXCHANGE_REQUEST_ID = 1;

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
	if (m_fileOnlySession)
	{
		m_fileTasks.setManagedDestination([this](std::uint64_t requestId, const RDSFileOffer &offer,
			std::wstring *target)
		{
			const auto expectedKind = m_managedPull.directory ? RDSFileOfferKind::FolderFileOfferKind
				: RDSFileOfferKind::ManagedFileOfferKind;
			if (!m_managedFileSession || requestId != m_managedPullId || offer.kind != expectedKind
				|| offer.scope != m_managedPull.scope || !offer.folder.empty()
				|| offer.fileName != std::filesystem::path(m_managedPull.source).filename().wstring())
			{
				return E_ACCESSDENIED;
			}
			*target = (std::filesystem::path(m_managedPull.destination) / offer.fileName).wstring();
			return S_OK;
		});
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
	if (m_deviceAccessSession && !m_transportReadiness.isStreaming())
		return E_PENDING;

	if (messageType == RDSRelayMessageType::ControlGrantedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = true;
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
		m_controlPending = false;
		m_controlGranted = false;
		resetDisplayOptionState();
		closeWhiteboard();
		notifyViewerOptionsState();
		*status = L"Control request denied; another controller may be active.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ControlRevokedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = false;
		if (m_rdpBatchAwaitingApproval)
			(void)cancelCommandRequest(status);
		resetDisplayOptionState();
		closeWhiteboard();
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
	if (m_deviceAccessSession && !m_fileOnlySession && !m_transportReadiness.isStreaming())
		return E_PENDING;
	if (messageType == RDSRelayMessageType::CommandAcceptRelayMessageType)
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		m_rdpBatchAwaitingApproval = false;
		*status = L"Command task approved by the Server; execution started.";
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
		*status = L"Command task rejected: " + reason;
		AppendTaskAuditRecord(L"client", L"command-rejected", sessionId, requestId, L"rejected");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::CommandOutputRelayMessageType)
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		*status = L"Command output: " + OemOutputToWide(payload);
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
		*status = L"Command task finished with exit code "
			+ std::to_wstring(commandResult.exitCode)
			+ L" and status "
			+ std::to_wstring(static_cast<unsigned int>(commandResult.status))
			+ L".";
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
		*status = L"Approved diagnostic report (review before sharing with an AI tool):\r\n"
			+ report;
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
		*status = L"Diagnostic request was not completed: " + reason;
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
		*status = L"Interactive terminal approved. Enter one command in the command "
			L"box and press Submit for each input; use Tools to close it.";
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
		*status = L"Interactive terminal rejected or failed: " + reason;
		AppendTaskAuditRecord(
			L"client",
			L"terminal-rejected",
			sessionId,
			requestId,
			L"rejected");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::TerminalOutputRelayMessageType)
	{
		if (requestId != m_activeTerminalTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		*status = L"Terminal output: " + OemOutputToWide(payload);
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
		*status = L"Interactive terminal finished with exit code "
			+ std::to_wstring(terminalResult.exitCode) + L" and status "
			+ std::to_wstring(static_cast<unsigned int>(terminalResult.status)) + L".";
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
			|| (m_fileOnlySession && messageType == RDSRelayMessageType::FileCancelRelayMessageType))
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
		&& !m_listingRequested && m_activeFileBrowseTaskId != 0 && (!m_fileOnlySession || requestId == m_activeFileBrowseTaskId))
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
	return m_fileTasks.handleMessage(messageType, requestId, payload, status);
}

void RDSClientSessionController::stop()
{
	if (m_connection != nullptr && m_sessionId != RDSRelaySessionId())
		m_connection->clearSessionTaskCipher(m_sessionId);
	closeWhiteboard();
	m_whiteboardChannelReady = false;
	m_displayOptionsChannelReady = false;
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
	m_activeFileBrowseTaskId = 0;
}

void RDSClientSessionController::resize(int width, int height)
{
	m_viewer.resize(width, height);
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
		if (m_rdpBatchAwaitingApproval)
			(void)cancelCommandRequest(status);
		resetDisplayOptionState();
		closeWhiteboard();
		notifyViewerOptionsState();
		*status = L"Control released; this Client remains view-only.";
		*nextButtonLabel = L"Request control";
	}
	else
	{
		m_controlPending = true;
		*status = L"Control requested; waiting for Server approval.";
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
	if (m_transportReadiness.isStreaming())
		m_viewer.refreshCursorHooks();
	*nextButtonLabel = L"Request control";
	const auto now = std::chrono::steady_clock::now();
	if (m_controlGranted && m_displayOptionsChannelReady && m_transportReadiness.isStreaming())
	{
		const bool wantHostHidden = m_viewer.cursorMode() != RDSViewerCursorMode::StandardCursorMode;
		if (wantHostHidden != m_viewer.isHostCursorHidden()
			&& m_hostCursorSyncAttempts < 6U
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
	if (m_remoteWallpaperPending
		&& m_remoteWallpaperDeadline != std::chrono::steady_clock::time_point()
		&& now >= m_remoteWallpaperDeadline)
	{
		m_remoteWallpaperPending = false;
		m_remoteWallpaperDeadline = {};
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"对方未响应壁纸切换，请确认被控端已更新到最新版本。";
		return S_OK;
	}
	if (std::exchange(m_displayQualityRejected, false))
	{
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
		notifyViewerOptionsState();
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
		*status = L"对方未响应模式切换，请确认被控端已更新到最新版本。";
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
		*nextButtonLabel = m_controlGranted ? L"Release control" : L"Request control";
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
	*status = L"Command cancellation requested; waiting for final task status.";
	AppendTaskAuditRecord(L"client", L"command-cancel", m_sessionId, m_activeCommandTaskId, L"requested");
	return S_OK;
}

HRESULT RDSClientSessionController::submitCommand(
	const std::wstring &command,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (m_deviceAccessSession && !m_transportReadiness.isStreaming())
		return E_PENDING;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_activeTerminalTaskId != 0)
	{
		if (!m_terminalReady || command.empty())
			return HRESULT_FROM_WIN32(ERROR_BUSY);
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
		*status = L"Interactive terminal input submitted; waiting for streamed output.";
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
	*status = L"Command task submitted; explicit Server approval is required.";
	AppendTaskAuditRecord(L"client", L"command-offered", m_sessionId, requestId, L"pending");
	return S_OK;
}

HRESULT RDSClientSessionController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	if (m_deviceAccessSession && !(m_fileOnlySession ? m_fileSessionReady : m_transportReadiness.isStreaming()))
		return E_PENDING;
	return m_fileTasks.offerFile(path, status);
}

bool RDSClientSessionController::isListingRequest(const RDSRelaySessionId &sessionId, std::uint64_t requestId) const
{
	return sessionId == m_sessionId && m_listingRequested && requestId != 0 && requestId == m_activeFileBrowseTaskId;
}

bool RDSClientSessionController::supportsManagedFiles() const
{
	return m_fileOnlySession && m_fileSessionReady && m_managedFileSession;
}

RDSFileProgress RDSClientSessionController::fileProgress() const
{
	return m_fileTasks.fileProgress();
}

RDSConnectionCounters RDSClientSessionController::kcpCounters() const
{
	return m_kcpSession ? m_kcpSession->connectionCounters() : RDSConnectionCounters{};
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
	if (action == RDSApplicationAction::ToggleWhiteboardApplicationAction)
		return m_whiteboardChannelReady && m_controlGranted && m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::ClearWhiteboardApplicationAction)
		return m_controlGranted && m_whiteboard.isOpen();
	if (action == RDSApplicationAction::ToggleDotCursorApplicationAction)
		return m_transportReadiness.isStreaming();
	if (action == RDSApplicationAction::CycleColorDepthApplicationAction
		|| action == RDSApplicationAction::ToggleRemoteWallpaperApplicationAction)
		return m_displayOptionsChannelReady && m_controlGranted && m_transportReadiness.isStreaming();
	return action == RDSApplicationAction::RequestDiagnosticsApplicationAction
		|| action == RDSApplicationAction::ToggleTerminalApplicationAction
		|| action == RDSApplicationAction::OfferBackupApplicationAction
		|| action == RDSApplicationAction::CancelFileTasksApplicationAction
		|| action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
		|| action == RDSApplicationAction::DownloadRemoteFileApplicationAction
		|| action == RDSApplicationAction::SubmitRdpBatchApplicationAction;
}

void RDSClientSessionController::resetDisplayOptionState()
{
	m_rdpBatchGeneration = 0;
	m_remoteWallpaperHidden = false;
	m_remoteWallpaperPending = false;
	m_remoteWallpaperDeadline = {};
	m_displayQualityLevel = 32;
	m_displayQualityPending = false;
	m_displayQualityRejected = false;
	m_displayQualityDeadline = {};
	m_hostCursorSyncRetryAt = {};
	m_hostCursorSyncAttempts = 0;
	m_viewer.setHostCursorHidden(false);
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
	const bool wantHostHidden = m_viewer.cursorMode() != RDSViewerCursorMode::StandardCursorMode;
	if (!wantHostHidden)
		m_viewer.setHostCursorHidden(false);
	const HRESULT result = m_viewer.sendDisplayOption(wantHostHidden
		? RDSDisplayOptionOperation::HideHostCursorDisplayOption
		: RDSDisplayOptionOperation::ShowHostCursorDisplayOption);
	++m_hostCursorSyncAttempts;
	m_hostCursorSyncRetryAt = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(SUCCEEDED(result) ? 450 : 250);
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
		const long activeLevel = operation == RDSDisplayOptionOperation::QualityFastDisplayOption
			? 16
			: (operation == RDSDisplayOptionOperation::QualityCrispDisplayOption ? 32 : 24);
		m_displayQualityRejected = m_displayQualityPending && activeLevel == m_displayQualityLevel;
		m_displayQualityPending = false;
		m_displayQualityDeadline = {};
		m_displayQualityLevel = activeLevel;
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
			m_whiteboardDeadline = {};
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
	m_whiteboardDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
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
		*status = L"批处理已通过 RDP 虚拟通道下发，请被控端确认。";
		AppendTaskAuditRecord(L"client", L"rdp-batch-offered", m_sessionId, requestId, L"pending");
		return S_OK;
	}
	if (action == RDSApplicationAction::ToggleWhiteboardApplicationAction
		|| action == RDSApplicationAction::ClearWhiteboardApplicationAction)
	{
		return performWhiteboardAction(action, status);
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
		m_displayQualityDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		const HRESULT result = m_viewer.sendDisplayOption(op);
		if (FAILED(result))
		{
			m_displayQualityPending = false;
			m_displayQualityDeadline = {};
		}
		else
		{
			const wchar_t *mode = next == 16 ? L"流畅" : (next == 24 ? L"均衡" : L"清晰");
			*status = std::wstring(L"等待被控端确认切换为") + mode + L"模式。";
		}
		notifyViewerOptionsState();
		return result;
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
		m_remoteWallpaperDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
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
	if (action == RDSApplicationAction::ToggleDotCursorApplicationAction)
	{
		if (!supportsApplicationAction(action))
			return E_PENDING;
		const RDSViewerCursorMode current = m_viewer.cursorMode();
		RDSViewerCursorMode next = RDSViewerCursorMode::HiddenLocalCursorMode;
		if (current == RDSViewerCursorMode::HiddenLocalCursorMode)
			next = RDSViewerCursorMode::DotCursorMode;
		else if (current == RDSViewerCursorMode::DotCursorMode)
			next = RDSViewerCursorMode::StandardCursorMode;
		m_viewer.setCursorMode(next);
		syncHostCursorVisibility(true);
		m_viewer.focusViewer();
		notifyViewerOptionsState();
		if (next == RDSViewerCursorMode::StandardCursorMode)
			*status = L"已切换为标准 RDP 光标。";
		else if (next == RDSViewerCursorMode::DotCursorMode)
			*status = L"已切换为本地圆点光标。";
		else
			*status = L"已切换为本地跟随光标。";
		return S_OK;
	}
	if (action == RDSApplicationAction::CancelFileTasksApplicationAction)
	{
		m_managedPullId = 0;
		return m_managedFileSession ? m_fileTasks.cancelManagedFile(status) : m_fileTasks.cancel(status);
	}
	if (m_fileOnlySession && action != RDSApplicationAction::BrowseRemoteFilesApplicationAction
		&& action != RDSApplicationAction::DownloadRemoteFileApplicationAction)
	{
		return E_ACCESSDENIED;
	}
	if (m_deviceAccessSession && !(m_fileOnlySession ? m_fileSessionReady : m_transportReadiness.isStreaming()))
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
		const std::wstring wireArgument = supportsManagedFiles() && action == RDSApplicationAction::BrowseRemoteFilesApplicationAction
			? MANAGED_FILE_LIST_PREFIX + argument : argument;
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
			? L"Remote file listing requested; the Server user must authorize one folder."
			: L"Remote file download requested; explicit Server approval is required.";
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
		if (m_activeTerminalTaskId != 0)
		{
			const int closeResult = m_connection->sendTaskMessage(
				RDSRelayMessageType::TerminalCloseRelayMessageType,
				m_activeTerminalTaskId,
				m_sessionId,
				{});
			if (closeResult != ERROR_SUCCESS)
				return HRESULT_FROM_WIN32(closeResult);
			*status = L"Interactive terminal close requested.";
			return S_OK;
		}
		if (m_activeCommandTaskId != 0)
			return HRESULT_FROM_WIN32(ERROR_BUSY);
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
		*status = L"Interactive terminal requested; explicit Server approval is required.";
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
	*status = L"Diagnostic summary requested; the Server user must approve the selected data.";
	AppendTaskAuditRecord(
		L"client",
		L"diagnostic-requested",
		m_sessionId,
		requestId,
		L"pending");
	return S_OK;
}
}
