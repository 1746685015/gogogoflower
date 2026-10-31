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

#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"

namespace
{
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
}

namespace remote
{
RDSClientSessionController::RDSClientSessionController()
	: m_sessionHost(nullptr)
	, m_connection(nullptr)
	, m_sessionId()
	, m_viewer()
	, m_stream()
	, m_controlGranted(false)
	, m_controlPending(false)
	, m_nextTaskId(1)
	, m_activeCommandTaskId(0)
	, m_fileTasks(L"client", false)
{
}

RDSClientSessionController::~RDSClientSessionController()
{
	stop();
}

HRESULT RDSClientSessionController::initialize(HWND sessionHost)
{
	if (sessionHost == nullptr)
		return E_INVALIDARG;
	m_sessionHost = sessionHost;
	return S_OK;
}

HRESULT RDSClientSessionController::onPaired(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId)
{
	if (connection == nullptr || m_sessionHost == nullptr)
		return E_INVALIDARG;
	stop();
	m_connection = connection;
	m_sessionId = sessionId;
	m_fileTasks.initialize(GetParent(m_sessionHost), connection, sessionId);
	m_stream = Microsoft::WRL::Make<RDSRdpTransportStream>(connection, sessionId);
	return m_stream ? S_OK : E_OUTOFMEMORY;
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

	std::wstring connectionString;
	if (!InvitationToWide(invitation, &connectionString))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

	HRESULT result = m_viewer.initHosted(m_sessionHost);
	if (SUCCEEDED(result))
	{
		result = m_viewer.connectUsingTransportStream(
			m_stream.Get(),
			connectionString,
			ParticipantName(m_sessionId));
	}
	ClearSensitiveString(&connectionString);
	return result;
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

	if (messageType == RDSRelayMessageType::ControlGrantedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = true;
		*status = L"Control request approved; this Client is interactive.";
		*nextButtonLabel = L"Release control";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ControlDeniedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = false;
		*status = L"Control request denied; another controller may be active.";
		*nextButtonLabel = L"Request control";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::ControlRevokedRelayMessageType)
	{
		m_controlPending = false;
		m_controlGranted = false;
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
	if (messageType == RDSRelayMessageType::CommandAcceptRelayMessageType)
	{
		if (requestId != m_activeCommandTaskId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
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
		m_activeCommandTaskId = 0;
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
		m_activeCommandTaskId = 0;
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
	return m_fileTasks.handleMessage(messageType, requestId, payload, status);
}

void RDSClientSessionController::stop()
{
	m_fileTasks.stop();
	m_viewer.disconnect();
	if (m_stream)
	{
		m_stream->Close();
		m_stream->detachConnection();
		m_stream.Reset();
	}
	m_connection = nullptr;
	m_sessionId = RDSRelaySessionId();
	m_controlGranted = false;
	m_controlPending = false;
	m_activeCommandTaskId = 0;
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
	if (m_controlPending)
		return HRESULT_FROM_WIN32(ERROR_BUSY);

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

HRESULT RDSClientSessionController::updateControlLease(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	UNREFERENCED_PARAMETER(status);
	UNREFERENCED_PARAMETER(nextButtonLabel);
	return S_FALSE;
}

bool RDSClientSessionController::supportsCommandSubmission() const
{
	return true;
}

HRESULT RDSClientSessionController::submitCommand(
	const std::wstring &command,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_activeCommandTaskId != 0)
	{
		const int cancelResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::CommandCancelRelayMessageType,
			m_activeCommandTaskId,
			m_sessionId,
			{});
		if (cancelResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(cancelResult);
		*status = L"Command cancellation requested; waiting for final task status.";
		AppendTaskAuditRecord(
			L"client",
			L"command-cancel",
			m_sessionId,
			m_activeCommandTaskId,
			L"requested");
		return S_OK;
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
	*status = L"Command task submitted; explicit Server approval is required.";
	AppendTaskAuditRecord(L"client", L"command-offered", m_sessionId, requestId, L"pending");
	return S_OK;
}

HRESULT RDSClientSessionController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	return m_fileTasks.offerFile(path, status);
}
}
