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

#include <oaidl.h>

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
	return createInvitation(L"M0Probe", connectionString);
}

HRESULT RDSSharingProbe::createInvitation(
	const std::wstring &groupName,
	std::wstring *connectionString)
{
	if (connectionString == nullptr)
		return E_POINTER;
	connectionString->clear();
	if (!m_isOpen)
		return CO_E_NOTINITIALIZED;
	if (groupName.empty())
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitationManager> invitationManager;
	HRESULT result = m_session->get_Invitations(invitationManager.GetAddressOf());
	if (FAILED(result))
		return result;

	const std::wstring authenticationName = L"RemoteDesktop-" + groupName;
	RDSScopedBStr authentication(authenticationName.c_str());
	RDSScopedBStr group(groupName.c_str());
	RDSScopedBStr password(L"");
	if (!authentication.isValid() || !group.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	Microsoft::WRL::ComPtr<IRDPSRAPIInvitation> invitation;
	result = invitationManager->CreateInvitation(
		authentication.value(),
		group.value(),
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

HRESULT RDSSharingProbe::connectUsingTransportStream(
	IRDPSRAPITransportStream *stream,
	const std::wstring &groupName,
	const std::wstring &attendeeName)
{
	if (stream == nullptr || groupName.empty() || attendeeName.empty())
		return E_INVALIDARG;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;

	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession2> session2;
	HRESULT result = m_session.As(&session2);
	if (FAILED(result))
		return result;

	RDSScopedBStr group(groupName.c_str());
	RDSScopedBStr attendee(attendeeName.c_str());
	if (!group.isValid() || !attendee.isValid())
		return E_OUTOFMEMORY;
	return session2->ConnectUsingTransportStream(
		stream,
		group.value(),
		attendee.value());
}

HRESULT RDSSharingProbe::setAttendeeControlLevel(
	const std::wstring &attendeeName,
	CTRL_LEVEL controlLevel,
	int *changedAttendees)
{
	if (changedAttendees == nullptr)
		return E_POINTER;
	*changedAttendees = 0;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const bool validControlLevel = controlLevel == CTRL_LEVEL_VIEW
		|| controlLevel == CTRL_LEVEL_INTERACTIVE;
	if (attendeeName.empty() || !validControlLevel)
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPIAttendeeManager> manager;
	HRESULT result = m_session->get_Attendees(manager.GetAddressOf());
	if (FAILED(result))
		return result;

	Microsoft::WRL::ComPtr<IUnknown> unknownEnumerator;
	result = manager->get__NewEnum(unknownEnumerator.GetAddressOf());
	if (FAILED(result))
		return result;
	Microsoft::WRL::ComPtr<IEnumVARIANT> enumerator;
	result = unknownEnumerator.As(&enumerator);
	if (FAILED(result))
		return result;

	while (true)
	{
		VARIANT item;
		VariantInit(&item);
		ULONG fetched = 0;
		result = enumerator->Next(1, &item, &fetched);
		if (result != S_OK || fetched != 1)
		{
			VariantClear(&item);
			break;
		}

		Microsoft::WRL::ComPtr<IRDPSRAPIAttendee> attendee;
		if (item.vt == VT_DISPATCH && item.pdispVal != nullptr)
			item.pdispVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		else if (item.vt == VT_UNKNOWN && item.punkVal != nullptr)
			item.punkVal->QueryInterface(IID_PPV_ARGS(attendee.GetAddressOf()));
		if (attendee)
		{
			RDSScopedBStr remoteName;
			result = attendee->get_RemoteName(remoteName.receive());
			if (SUCCEEDED(result) && remoteName.string() == attendeeName)
			{
				result = attendee->put_ControlLevel(controlLevel);
				if (SUCCEEDED(result))
					++(*changedAttendees);
			}
		}
		VariantClear(&item);
		if (FAILED(result))
			return result;
	}

	if (*changedAttendees == 0)
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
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
