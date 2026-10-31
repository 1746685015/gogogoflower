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
#include <utility>
#include <vector>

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
}

namespace remote
{
RDSServerSessionController::RDSServerSessionController()
	: m_connection(nullptr)
	, m_sharing()
	, m_participants()
	, m_controllerSessionId()
	, m_controlLeaseDuration(ControlLeaseDuration())
	, m_controlLeaseExpires()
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
	participant.stream = Microsoft::WRL::Make<RDSRdpTransportStream>(
		connection,
		sessionId);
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
	if (controllerDisconnected)
	{
		m_controllerSessionId = RDSRelaySessionId();
		m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	}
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

void RDSServerSessionController::stop()
{
	m_sharing.close();
	for (auto &participant : m_participants)
	{
		if (!participant.second.stream)
			continue;
		participant.second.stream->Close();
		participant.second.stream->detachConnection();
	}
	m_participants.clear();
	m_controllerSessionId = RDSRelaySessionId();
	m_controlLeaseExpires = std::chrono::steady_clock::time_point();
	m_connection = nullptr;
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
}
