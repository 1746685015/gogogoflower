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

#include <algorithm>
#include <sstream>
#include <utility>
#include <vector>

#include "remote/scoped_bstr.h"
#include "remote/scoped_display_dpi.h"

namespace remote
{
namespace
{
constexpr long DEFAULT_CAPTURE_INTERVAL_MS = 33;

struct RDSDisplayInformation
{
	std::wstring device;
	RECT bounds;
	bool primary;
};

BOOL CALLBACK AddDisplay(
	HMONITOR monitor,
	HDC,
	LPRECT,
	LPARAM parameter)
{
	std::vector<RDSDisplayInformation> *displays =
		reinterpret_cast<std::vector<RDSDisplayInformation> *>(parameter);
	MONITORINFOEXW information = {};
	information.cbSize = sizeof(information);
	if (displays == nullptr || !GetMonitorInfoW(monitor, &information))
		return TRUE;
	RDSDisplayInformation display;
	display.device = information.szDevice;
	display.bounds = information.rcMonitor;
	display.primary = (information.dwFlags & MONITORINFOF_PRIMARY) != 0;
	displays->push_back(display);
	return TRUE;
}

std::vector<RDSDisplayInformation> EnumerateDisplays()
{
	const remote::RDSScopedDisplayDpi displayDpi;
	std::vector<RDSDisplayInformation> displays;
	EnumDisplayMonitors(
		nullptr,
		nullptr,
		&AddDisplay,
		reinterpret_cast<LPARAM>(&displays));
	return displays;
}

std::wstring DisplayDescription(const RDSDisplayInformation &display)
{
	std::wostringstream description;
	description << display.device << L" "
		<< display.bounds.right - display.bounds.left << L"x"
		<< display.bounds.bottom - display.bounds.top;
	if (display.primary)
		description << L" (primary)";
	return description.str();
}
}

RDSSharingProbe::RDSSharingProbe()
	: m_session()
	, m_sharedDisplayDevice()
	, m_isOpen(false)
	, m_captureIntervalMs(DEFAULT_CAPTURE_INTERVAL_MS)
	, m_capturePacingSupported(true)
	, m_lastCapturePressure()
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

HRESULT RDSSharingProbe::checkTransportStreamSupport() const
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPISharingSession2> session2;
	return m_session.As(&session2);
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
				{
					++(*changedAttendees);
					long id = CONST_ATTENDEE_ID_HOST;
					if (m_whiteboardChannel.isOpen() && SUCCEEDED(attendee->get_Id(&id)) && id > CONST_ATTENDEE_ID_HOST)
					{
						if (controlLevel == CTRL_LEVEL_INTERACTIVE)
						{
							if (m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST && m_whiteboardAttendee != id)
								m_whiteboardChannel.setAccess(m_whiteboardAttendee, false);
							m_whiteboardAttendee = SUCCEEDED(m_whiteboardChannel.setAccess(id, true)) ? id : CONST_ATTENDEE_ID_HOST;
						}
						else if (controlLevel == CTRL_LEVEL_VIEW && m_whiteboardAttendee == id)
						{
							m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
							m_whiteboardChannel.setAccess(id, false);
						}
					}
				}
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

HRESULT RDSSharingProbe::selectNextSharedDisplay(std::wstring *description)
{
	if (description == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const std::vector<RDSDisplayInformation> displays = EnumerateDisplays();
	if (displays.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

	auto current = std::find_if(
		displays.begin(),
		displays.end(),
		[this](const RDSDisplayInformation &display) {
			return display.device == m_sharedDisplayDevice;
		});
	if (m_sharedDisplayDevice.empty())
		m_sharedDisplayDevice = displays.front().device;
	else if (current == displays.end() || ++current == displays.end())
		m_sharedDisplayDevice.clear();
	else
		m_sharedDisplayDevice = current->device;
	return refreshSharedDisplay(description);
}

HRESULT RDSSharingProbe::refreshSharedDisplay(std::wstring *description)
{
	if (description == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const std::vector<RDSDisplayInformation> displays = EnumerateDisplays();
	if (displays.empty())
		return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

	RECT bounds = {};
	if (m_sharedDisplayDevice.empty())
	{
		bounds.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
		bounds.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
		bounds.right = bounds.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
		bounds.bottom = bounds.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
		*description = L"All displays "
			+ std::to_wstring(bounds.right - bounds.left) + L"x"
			+ std::to_wstring(bounds.bottom - bounds.top);
	}
	else
	{
		const auto selected = std::find_if(
			displays.begin(),
			displays.end(),
			[this](const RDSDisplayInformation &display) {
				return display.device == m_sharedDisplayDevice;
			});
		if (selected == displays.end())
		{
			m_sharedDisplayDevice.clear();
			return refreshSharedDisplay(description);
		}
		bounds = selected->bounds;
		*description = DisplayDescription(*selected);
	}
	return setSharedDesktopRect(bounds);
}

HRESULT RDSSharingProbe::setSharedDesktopRect(const RECT &bounds)
{
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	if (IsRectEmpty(&bounds))
		return E_INVALIDARG;
	const RDSScopedDisplayDpi displayDpi;
	return m_session->SetDesktopSharedRect(bounds.left, bounds.top, bounds.right, bounds.bottom);
}

HRESULT RDSSharingProbe::getSharedDesktopRect(RECT *bounds) const
{
	if (bounds == nullptr)
		return E_POINTER;
	if (!m_isOpen || !m_session)
		return CO_E_NOTINITIALIZED;
	const RDSScopedDisplayDpi displayDpi;
	return m_session->GetDesktopSharedRect(
		&bounds->left,
		&bounds->top,
		&bounds->right,
		&bounds->bottom);
}

HRESULT RDSSharingProbe::enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_session->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result) ? m_whiteboardChannel.open(m_session.Get(), manager.Get(), std::move(receive)) : result;
}

HRESULT RDSSharingProbe::sendWhiteboard(const RDSWhiteboardMessage &message)
{
	return m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST
		? m_whiteboardChannel.send(m_whiteboardAttendee, message) : E_ACCESSDENIED;
}

bool RDSSharingProbe::isWhiteboardAttendee(long attendee) const
{
	return attendee > CONST_ATTENDEE_ID_HOST && attendee == m_whiteboardAttendee;
}

void RDSSharingProbe::close()
{
	m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
	m_whiteboardChannel.close();
	if (m_isOpen && m_session)
		m_session->Close();
	m_isOpen = false;
	m_captureIntervalMs = DEFAULT_CAPTURE_INTERVAL_MS;
	m_capturePacingSupported = true;
	m_lastCapturePressure = {};
	m_sharedDisplayDevice.clear();
	m_session.Reset();
}

HRESULT RDSSharingProbe::updateCapturePacing(std::uint64_t queuedMilliseconds)
{
	if (!m_isOpen || !m_capturePacingSupported)
		return S_FALSE;
	// Let RDP coalesce desktop changes before encoding when the link falls behind.
	long interval = DEFAULT_CAPTURE_INTERVAL_MS;
	if (queuedMilliseconds >= 350)
		interval = 125;
	else if (queuedMilliseconds >= 100)
		interval = 66;
	const auto now = std::chrono::steady_clock::now();
	if (interval >= m_captureIntervalMs)
		m_lastCapturePressure = now;
	if (interval == m_captureIntervalMs
		|| (interval < m_captureIntervalMs && now - m_lastCapturePressure < std::chrono::seconds(2)))
	{
		return S_FALSE;
	}

	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	HRESULT result = m_session->get_Properties(properties.GetAddressOf());
	if (FAILED(result))
		return result;
	RDSScopedBStr name(L"FrameCaptureIntervalInMs");
	if (!name.isValid())
		return E_OUTOFMEMORY;
	VARIANT value{};
	value.vt = VT_I4;
	value.lVal = interval;
	result = properties->put_Property(name.value(), value);
	if (SUCCEEDED(result))
		m_captureIntervalMs = interval;
	else if (m_captureIntervalMs == DEFAULT_CAPTURE_INTERVAL_MS
		&& (result == E_NOTIMPL || result == DISP_E_MEMBERNOTFOUND || result == DISP_E_UNKNOWNNAME
			|| result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)))
		m_capturePacingSupported = false;
	return result;
}

bool RDSSharingProbe::isOpen() const
{
	return m_isOpen;
}
}
