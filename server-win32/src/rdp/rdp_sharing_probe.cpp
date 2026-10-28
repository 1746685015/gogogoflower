/*
 * File: rdp_sharing_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Sharing host feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_sharing_probe.h"

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include "remote/scoped_bstr.h"

namespace remote
{
RDSSharingProbe::RDSSharingProbe()
	: m_session()
	, m_isOpen(false)
{
}

RDSSharingProbe::~RDSSharingProbe()
{
	close();
}

HRESULT RDSSharingProbe::init()
{
	if (m_session)
		return S_OK;

	return CoCreateInstance(
		__uuidof(RDPSession),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(m_session.ReleaseAndGetAddressOf()));
}

HRESULT RDSSharingProbe::open()
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	if (m_isOpen)
		return S_OK;

	HRESULT result = m_session->Open();
	if (SUCCEEDED(result))
		m_isOpen = true;
	return result;
}

HRESULT RDSSharingProbe::createInvitation(std::wstring *connectionString)
{
	if (connectionString == nullptr)
		return E_POINTER;
	connectionString->clear();
	if (!m_isOpen)
		return CO_E_NOTINITIALIZED;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitationManager> invitationManager;
	HRESULT result = m_session->get_Invitations(invitationManager.GetAddressOf());
	if (FAILED(result))
		return result;

	RDSScopedBStr authentication(L"RemoteDesktopM0");
	RDSScopedBStr groupName(L"M0Probe");
	RDSScopedBStr password(L"");
	if (!authentication.isValid() || !groupName.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitation> invitation;
	result = invitationManager->CreateInvitation(
		authentication.value(),
		groupName.value(),
		password.value(),
		1,
		invitation.GetAddressOf());
	if (FAILED(result))
		return result;

	RDSScopedBStr invitationText;
	result = invitation->get_ConnectionString(invitationText.receive());
	if (FAILED(result))
		return result;
	if (!invitationText.isValid())
		return E_UNEXPECTED;

	*connectionString = invitationText.string();
	return S_OK;
}

void RDSSharingProbe::close()
{
	if (m_isOpen && m_session)
		m_session->Close();
	m_isOpen = false;
	m_session.Reset();
}

bool RDSSharingProbe::isOpen() const
{
	return m_isOpen;
}
}
