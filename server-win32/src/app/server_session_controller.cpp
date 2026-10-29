/*
 * File: server_session_controller.cpp
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Implement the Server Relay-backed RDP session lifecycle and control approval.
 * SPDX-License-Identifier: MIT
 */

#include "app/server_session_controller.h"

#include <windows.h>
#include <wrl/client.h>

#include <limits>
#include <string>
#include <vector>

namespace
{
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
}

namespace remote
{
RDSServerSessionController::RDSServerSessionController()
	: m_connection(nullptr)
	, m_sharing()
	, m_stream()
	, m_controlGranted(false)
{
}

RDSServerSessionController::~RDSServerSessionController()
{
	stop();
}

HRESULT RDSServerSessionController::initialize(HWND sessionHost)
{
	return sessionHost == nullptr ? E_INVALIDARG : S_OK;
}

HRESULT RDSServerSessionController::onPaired(RDSRelayConnection *connection)
{
	if (connection == nullptr)
		return E_INVALIDARG;
	stop();
	m_connection = connection;

	HRESULT result = m_sharing.init();
	if (SUCCEEDED(result))
		result = m_sharing.open();
	if (FAILED(result))
	{
		stop();
		return result;
	}

	std::wstring connectionString;
	std::vector<std::uint8_t> invitation;
	result = m_sharing.createInvitation(&connectionString);
	if (SUCCEEDED(result) && !WideToInvitation(connectionString, &invitation))
		result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	ClearSensitiveString(&connectionString);

	m_stream = Microsoft::WRL::Make<RDSRdpTransportStream>(connection);
	if (SUCCEEDED(result) && !m_stream)
		result = E_OUTOFMEMORY;
	if (SUCCEEDED(result))
	{
		result = m_sharing.connectUsingTransportStream(
			m_stream.Get(),
			L"RelayViewers",
			L"RemoteDesktopClient");
	}
	if (SUCCEEDED(result))
	{
		const int sendResult = connection->sendInvitation(invitation);
		if (sendResult != ERROR_SUCCESS)
			result = HRESULT_FROM_WIN32(sendResult);
	}
	ClearSensitiveBytes(&invitation);
	if (FAILED(result))
		stop();
	return result;
}

HRESULT RDSServerSessionController::onInvitation(
	RDSRelayConnection *connection,
	const std::vector<std::uint8_t> &invitation)
{
	UNREFERENCED_PARAMETER(connection);
	UNREFERENCED_PARAMETER(invitation);
	return E_ACCESSDENIED;
}

void RDSServerSessionController::stop()
{
	m_sharing.close();
	if (m_stream)
	{
		m_stream->Close();
		m_stream->detachConnection();
		m_stream.Reset();
	}
	m_connection = nullptr;
	m_controlGranted = false;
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

	const CTRL_LEVEL newLevel = m_controlGranted
		? CTRL_LEVEL_VIEW
		: CTRL_LEVEL_INTERACTIVE;
	int changedAttendees = 0;
	const HRESULT result = m_sharing.setAttendeeControlLevel(
		newLevel,
		&changedAttendees);
	if (FAILED(result))
		return result;

	m_controlGranted = !m_controlGranted;
	if (m_controlGranted)
	{
		*status = L"Keyboard and mouse control approved for connected viewers.";
		*nextButtonLabel = L"Pause control";
	}
	else
	{
		*status = L"Keyboard and mouse control paused; viewers remain view-only.";
		*nextButtonLabel = L"Grant control";
	}
	return changedAttendees > 0 ? S_OK : S_FALSE;
}
}
