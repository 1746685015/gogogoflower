/*
 * File: server_session_controller.cpp
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Manage multi-viewer RDP sessions and single-controller arbitration.
 * SPDX-License-Identifier: MIT
 */

#include "app/server_session_controller.h"

#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"

namespace
{
constexpr unsigned long DEFAULT_CONTROL_LEASE_SECONDS = 300;
constexpr unsigned long MAXIMUM_CONTROL_LEASE_SECONDS = 3600;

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

bool AutoApproveTasks()
{
	std::array<wchar_t, 8> value = {};
	const DWORD length = GetEnvironmentVariableW(
		L"RDS_TASK_AUTO_APPROVE",
		value.data(),
		static_cast<DWORD>(value.size()));
	return length == 1 && value[0] == L'1';
}
}

namespace remote
{
RDSServerSessionController::RDSServerSessionController()
	: m_sessionHost(nullptr)
	, m_connection(nullptr)
	, m_sharing()
	, m_participants()
	, m_controllerSessionId()
	, m_controlLeaseDuration(ControlLeaseDuration())
	, m_controlLeaseExpires()
	, m_commandRunner()
	, m_commandWorker()
	, m_commandCancelRequested(false)
	, m_commandCanReply(false)
	, m_commandMutex()
	, m_commandSessionId()
	, m_commandRequestId(0)
	, m_commandActive(false)
	, m_seenTaskIds()
{
}

RDSServerSessionController::~RDSServerSessionController()
{
	stop();
}

HRESULT RDSServerSessionController::initialize(HWND sessionHost)
{
	if (sessionHost == nullptr)
		return E_INVALIDARG;
	m_sessionHost = sessionHost;
	HRESULT result = m_sharing.init();
	if (SUCCEEDED(result))
		result = m_sharing.open();
	return result;
}

HRESULT RDSServerSessionController::onPaired(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId)
{
	if (connection == nullptr || sessionId == RDSRelaySessionId())
		return E_INVALIDARG;
	if (m_connection != nullptr && m_connection != connection)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_participants.find(sessionId) != m_participants.end())
		return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);

	HRESULT result = S_OK;
	if (!m_sharing.isOpen())
	{
		result = m_sharing.init();
		if (SUCCEEDED(result))
			result = m_sharing.open();
	}
	if (FAILED(result))
		return result;
	m_connection = connection;

	std::wstring connectionString;
	std::vector<std::uint8_t> invitation;
	const std::wstring participantName = ParticipantName(sessionId);
	result = m_sharing.createInvitation(participantName, &connectionString);
	if (SUCCEEDED(result) && !WideToInvitation(connectionString, &invitation))
		result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	ClearSensitiveString(&connectionString);

	RDSServerParticipant participant;
	participant.name = participantName;
	participant.controlPending = false;
	participant.fileTasks = std::make_unique<RDSFileTaskController>(L"server", true);
	if (!participant.fileTasks)
		result = E_OUTOFMEMORY;
	participant.stream = Microsoft::WRL::Make<RDSRdpTransportStream>(
		connection,
		sessionId);
	if (SUCCEEDED(result))
		participant.fileTasks->initialize(GetParent(m_sessionHost), connection, sessionId);
	if (SUCCEEDED(result) && !participant.stream)
		result = E_OUTOFMEMORY;
	if (SUCCEEDED(result))
	{
		result = m_sharing.connectUsingTransportStream(
			participant.stream.Get(),
			participant.name,
			participant.name);
	}
	if (SUCCEEDED(result))
	{
		const int sendResult = connection->sendInvitation(sessionId, invitation);
		if (sendResult != ERROR_SUCCESS)
			result = HRESULT_FROM_WIN32(sendResult);
	}
	ClearSensitiveBytes(&invitation);
	if (FAILED(result))
	{
		if (participant.stream)
		{
			participant.stream->abort(result);
			participant.stream->detachConnection();
		}
		return result;
	}

	m_participants.emplace(sessionId, std::move(participant));
	return S_OK;
}

bool RDSServerSessionController::onParticipantDisconnected(
	const RDSRelaySessionId &sessionId)
{
	const auto participant = m_participants.find(sessionId);
	if (participant == m_participants.end())
		return false;
	const bool controllerDisconnected = m_controllerSessionId == sessionId;
	if (participant->second.stream)
	{
		participant->second.stream->abort(
			HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
		participant->second.stream->detachConnection();
	}
	if (participant->second.fileTasks)
		participant->second.fileTasks->stop();
	if (controllerDisconnected)
	{
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	}
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		if (m_commandActive && m_commandSessionId == sessionId)
		{
			m_commandCancelRequested.store(true);
			m_commandCanReply.store(false);
		}
	}
	m_seenTaskIds.erase(sessionId);
	m_participants.erase(participant);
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

	if (messageType == RDSRelayMessageType::ControlRequestRelayMessageType)
	{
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
			m_controlLeaseExpires = std::chrono::steady_clock::now()
				+ m_controlLeaseDuration;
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
		*status = participant->second.name + L" requested control; approval is required.";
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
			m_controllerSessionId = RDSRelaySessionId();
			m_controlLeaseExpires = std::chrono::steady_clock::time_point();
		}
		*status = participant->second.name + L" released control and remains view-only.";
		*nextButtonLabel = L"Approve request";
		return S_OK;
	}
	return E_UNEXPECTED;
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
		|| requestId == 0 || m_participants.find(sessionId) == m_participants.end())
		return E_INVALIDARG;
	if (messageType == RDSRelayMessageType::CommandCancelRelayMessageType)
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		if (!m_commandActive || m_commandRequestId != requestId
			|| m_commandSessionId != sessionId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		m_commandCancelRequested.store(true);
		*status = L"The remote user requested cancellation of command task "
			+ std::to_wstring(requestId) + L".";
		AppendTaskAuditRecord(L"server", L"command-cancel", sessionId, requestId, L"requested");
		return S_OK;
	}
	if (messageType != RDSRelayMessageType::CommandOfferRelayMessageType)
	{
		const auto participant = m_participants.find(sessionId);
		if (participant == m_participants.end() || !participant->second.fileTasks)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		return participant->second.fileTasks->handleMessage(
			messageType,
			requestId,
			payload,
			status);
	}

	RDSCommandOffer offer;
	if (DecodeCommandOffer(payload, &offer)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	if (!m_seenTaskIds[sessionId].insert(requestId).second)
	{
		std::vector<std::uint8_t> reason;
		EncodeTaskText(L"duplicate request ID", &reason);
		connection->sendTaskMessage(
			RDSRelayMessageType::CommandRejectRelayMessageType,
			requestId,
			sessionId,
			reason);
		return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
	}
	{
		std::lock_guard<std::mutex> lock(m_commandMutex);
		if (m_commandActive)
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

	const std::wstring prompt = L"A connected Viewer requests this command:\n\n"
		+ offer.command
		+ L"\n\nRun it for at most "
		+ std::to_wstring(offer.timeoutSeconds)
		+ L" seconds? The result will be audited.";
	const bool approved = AutoApproveTasks()
		|| MessageBoxW(
			GetParent(m_sessionHost),
			prompt.c_str(),
			L"Approve remote command",
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
	if (!approved)
	{
		std::vector<std::uint8_t> reason;
		EncodeTaskText(L"the Server user denied this command", &reason);
		const int sendResult = connection->sendTaskMessage(
			RDSRelayMessageType::CommandRejectRelayMessageType,
			requestId,
			sessionId,
			reason);
		*status = L"Command task denied by the local Server user.";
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
	AppendTaskAuditRecord(L"server", L"command-approved", sessionId, requestId, L"running");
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
		std::lock_guard<std::mutex> lock(m_commandMutex);
		m_commandCanReply.store(false);
		m_commandActive = false;
		m_commandSessionId = RDSRelaySessionId();
		m_commandRequestId = 0;
		return E_OUTOFMEMORY;
	}
	*status = L"Command task approved and visibly running in the task channel.";
	return S_OK;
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

void RDSServerSessionController::stop()
{
	m_commandCancelRequested.store(true);
	m_commandCanReply.store(false);
	if (m_commandWorker.joinable())
		m_commandWorker.join();
	m_sharing.close();
	for (auto &participant : m_participants)
	{
		if (participant.second.fileTasks)
			participant.second.fileTasks->stop();
		if (!participant.second.stream)
			continue;
		participant.second.stream->Close();
		participant.second.stream->detachConnection();
	}
	m_participants.clear();
	m_controllerSessionId = RDSRelaySessionId();
	m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	m_connection = nullptr;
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
			m_controllerSessionId = RDSRelaySessionId();
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		}
		int changedAttendees = 0;
		HRESULT result = m_sharing.setAttendeeControlLevel(
			controller->second.name,
			CTRL_LEVEL_VIEW,
			&changedAttendees);
		if (FAILED(result))
			return result;
		const int sendResult = m_connection->sendControlMessage(
			RDSRelayMessageType::ControlRevokedRelayMessageType,
			m_controllerSessionId);
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		*status = controller->second.name + L" control revoked; all viewers are view-only.";
		*nextButtonLabel = L"Approve request";
		return S_OK;
	}

	for (auto &participant : m_participants)
	{
		if (!participant.second.controlPending)
			continue;
		int changedAttendees = 0;
		HRESULT result = m_sharing.setAttendeeControlLevel(
			participant.second.name,
			CTRL_LEVEL_INTERACTIVE,
			&changedAttendees);
		if (FAILED(result))
			return result;
		const int sendResult = m_connection->sendControlMessage(
			RDSRelayMessageType::ControlGrantedRelayMessageType,
			participant.first);
		if (sendResult != ERROR_SUCCESS)
		{
			int revertedAttendees = 0;
			m_sharing.setAttendeeControlLevel(
				participant.second.name,
				CTRL_LEVEL_VIEW,
				&revertedAttendees);
			return HRESULT_FROM_WIN32(sendResult);
		}
		participant.second.controlPending = false;
		m_controllerSessionId = participant.first;
		m_controlLeaseExpires = std::chrono::steady_clock::now()
			+ m_controlLeaseDuration;
		*status = participant.second.name + L" is the only interactive controller.";
		*nextButtonLabel = L"Revoke control";
		return S_OK;
	}
	return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

HRESULT RDSServerSessionController::updateControlLease(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	if (status == nullptr || nextButtonLabel == nullptr)
		return E_POINTER;
	if (m_controllerSessionId == RDSRelaySessionId()
		|| std::chrono::steady_clock::now() < m_controlLeaseExpires)
		return S_FALSE;

	const auto controller = m_participants.find(m_controllerSessionId);
	if (controller == m_participants.end())
	{
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
		return S_FALSE;
	}

	int changedAttendees = 0;
	HRESULT result = m_sharing.setAttendeeControlLevel(
		controller->second.name,
		CTRL_LEVEL_VIEW,
		&changedAttendees);
	if (FAILED(result))
		return result;
	const int sendResult = m_connection->sendControlMessage(
		RDSRelayMessageType::ControlRevokedRelayMessageType,
		m_controllerSessionId);
	m_controllerSessionId = RDSRelaySessionId();
	m_controlLeaseExpires = std::chrono::steady_clock::time_point();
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

HRESULT RDSServerSessionController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (m_participants.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_CONNECTED);
	auto participant = m_controllerSessionId == RDSRelaySessionId()
		? m_participants.begin()
		: m_participants.find(m_controllerSessionId);
	if (participant == m_participants.end() || !participant->second.fileTasks)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	return participant->second.fileTasks->offerFile(path, status);
}
}
