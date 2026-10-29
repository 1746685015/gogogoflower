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

#include <limits>
#include <string>
#include <vector>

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
}

namespace remote
{
RDSClientSessionController::RDSClientSessionController()
	: m_sessionHost(nullptr)
	, m_connection(nullptr)
	, m_viewer()
	, m_stream()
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

HRESULT RDSClientSessionController::onPaired(RDSRelayConnection *connection)
{
	if (connection == nullptr || m_sessionHost == nullptr)
		return E_INVALIDARG;
	stop();
	m_connection = connection;
	m_stream = Microsoft::WRL::Make<RDSRdpTransportStream>(connection);
	return m_stream ? S_OK : E_OUTOFMEMORY;
}

HRESULT RDSClientSessionController::onInvitation(
	RDSRelayConnection *connection,
	const std::vector<std::uint8_t> &invitation)
{
	if (connection == nullptr || connection != m_connection || !m_stream)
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
			L"RemoteDesktopClient");
	}
	ClearSensitiveString(&connectionString);
	return result;
}

void RDSClientSessionController::stop()
{
	m_viewer.disconnect();
	if (m_stream)
	{
		m_stream->Close();
		m_stream->detachConnection();
		m_stream.Reset();
	}
	m_connection = nullptr;
}

void RDSClientSessionController::resize(int width, int height)
{
	m_viewer.resize(width, height);
}

bool RDSClientSessionController::supportsControlToggle() const
{
	return false;
}

HRESULT RDSClientSessionController::toggleControl(
	std::wstring *status,
	std::wstring *nextButtonLabel)
{
	UNREFERENCED_PARAMETER(status);
	UNREFERENCED_PARAMETER(nextButtonLabel);
	return E_NOTIMPL;
}
}
