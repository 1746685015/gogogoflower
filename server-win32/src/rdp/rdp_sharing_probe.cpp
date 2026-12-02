/*
 * File: rdp_sharing_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Sharing host feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_sharing_probe.h"

#include <windows.h>
#include <VersionHelpers.h>
#include <rdpencomapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <oaidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <utility>
#include <vector>

#include "remote/scoped_bstr.h"
#include "remote/scoped_display_dpi.h"

namespace remote
{
namespace
{
constexpr long DEFAULT_CAPTURE_INTERVAL_MS = 8;
constexpr long LEGACY_CAPTURE_INTERVAL_MS = 33;
constexpr long DEFAULT_HOST_COLOR_DEPTH = 32;
// Standard Win32 OCR_* cursor IDs (session-memory only; SPI_SETCURSORS restores all from user scheme).
constexpr std::array<DWORD, 13> HOST_SYSTEM_CURSOR_IDS = {
	32512U, // OCR_NORMAL      (IDC_ARROW)
	32513U, // OCR_IBEAM       (IDC_IBEAM)
	32514U, // OCR_WAIT        (IDC_WAIT)
	32515U, // OCR_CROSS       (IDC_CROSS)
	32516U, // OCR_UP          (IDC_UPARROW)
	32642U, // OCR_SIZENWSE    (IDC_SIZENWSE)
	32643U, // OCR_SIZENESW    (IDC_SIZENESW)
	32644U, // OCR_SIZEWE      (IDC_SIZEWE)
	32645U, // OCR_SIZENS      (IDC_SIZENS)
	32646U, // OCR_SIZEALL     (IDC_SIZEALL)
	32648U, // OCR_NO          (IDC_NO)
	32649U, // OCR_HAND        (IDC_HAND)
	32650U  // OCR_APPSTARTING (IDC_APPSTARTING)
};

std::atomic<bool> g_hostSystemCursorsHidden{false};
std::atomic<bool> g_hostCursorRestoreRegistered{false};
LPTOP_LEVEL_EXCEPTION_FILTER g_previousExceptionFilter = nullptr;

void RestoreHostSystemCursorsIfHidden()
{
	if (g_hostSystemCursorsHidden.exchange(false, std::memory_order_acq_rel))
		SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

LONG WINAPI HostCursorCrashRestoreFilter(EXCEPTION_POINTERS *exceptionInfo)
{
	RestoreHostSystemCursorsIfHidden();
	if (g_previousExceptionFilter != nullptr)
		return g_previousExceptionFilter(exceptionInfo);
	return EXCEPTION_CONTINUE_SEARCH;
}

void EnsureHostCursorRestoreHooks()
{
	if (!g_hostCursorRestoreRegistered.exchange(true, std::memory_order_acq_rel))
	{
		std::atexit(&RestoreHostSystemCursorsIfHidden);
		g_previousExceptionFilter = SetUnhandledExceptionFilter(&HostCursorCrashRestoreFilter);
	}
}

HCURSOR CreateHostTransparentCursor()
{
	int size = GetSystemMetrics(SM_CXCURSOR);
	if (size < 32 || size > 128)
		size = 32;
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = size;
	info.bmiHeader.biHeight = -size;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;

	void *bits = nullptr;
	const HDC screen = GetDC(nullptr);
	const HBITMAP colorBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	if (screen != nullptr)
		ReleaseDC(nullptr, screen);
	if (colorBitmap == nullptr || bits == nullptr)
	{
		if (colorBitmap != nullptr)
			DeleteObject(colorBitmap);
		return nullptr;
	}
	std::memset(bits, 0, static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4U);

	const int maskStride = ((size + 15) / 16) * 2;
	std::vector<std::uint8_t> maskBytes(static_cast<std::size_t>(maskStride * size), 0xFFU);
	const HBITMAP maskBitmap = CreateBitmap(size, size, 1, 1, maskBytes.data());
	HCURSOR cursor = nullptr;
	if (maskBitmap != nullptr)
	{
		ICONINFO iconInfo{};
		iconInfo.fIcon = FALSE;
		iconInfo.xHotspot = 0;
		iconInfo.yHotspot = 0;
		iconInfo.hbmMask = maskBitmap;
		iconInfo.hbmColor = colorBitmap;
		cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&iconInfo));
		DeleteObject(maskBitmap);
	}
	DeleteObject(colorBitmap);
	return cursor;
}

struct RDSCapturePacingProfile
{
	long baseMs;
	long moderateMs;
	long heavyMs;
	long severeMs;
};

RDSDisplayOptionOperation ClassifyHostCursor(HCURSOR active)
{
	if (active == nullptr)
		return RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
	if (active == LoadCursorW(nullptr, IDC_ARROW)
		|| active == LoadCursorW(nullptr, IDC_APPSTARTING))
	{
		return RDSDisplayOptionOperation::HostCursorArrowDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_IBEAM))
	{
		return RDSDisplayOptionOperation::HostCursorIBeamDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_HAND))
	{
		return RDSDisplayOptionOperation::HostCursorHandDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZEWE))
	{
		return RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENS))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENWSE))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZENESW))
	{
		return RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_WAIT))
	{
		return RDSDisplayOptionOperation::HostCursorWaitDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_SIZEALL))
	{
		return RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption;
	}
	if (active == LoadCursorW(nullptr, IDC_CROSS))
	{
		return RDSDisplayOptionOperation::HostCursorCrossDisplayOption;
	}

	ICONINFO iconInfo{};
	if (!GetIconInfo(active, &iconInfo))
	{
		return RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
	}
	bool isOpaqueArrow = false;
	if (iconInfo.hbmColor != nullptr)
	{
		BITMAP bitmap{};
		if (GetObjectW(iconInfo.hbmColor, sizeof(bitmap), &bitmap) == sizeof(bitmap)
			&& bitmap.bmWidth > 0 && bitmap.bmHeight > 0)
		{
			const DWORD margin = (std::max)(4UL, static_cast<DWORD>(bitmap.bmWidth / 6));
			isOpaqueArrow = iconInfo.xHotspot <= margin && iconInfo.yHotspot <= margin;
		}
	}
	if (iconInfo.hbmMask != nullptr)
		DeleteObject(iconInfo.hbmMask);
	if (iconInfo.hbmColor != nullptr)
		DeleteObject(iconInfo.hbmColor);
	return isOpaqueArrow
		? RDSDisplayOptionOperation::HostCursorArrowDisplayOption
		: RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
}

RDSCapturePacingProfile PacingProfileForMode(RDSDisplayQualityMode mode)
{
	switch (mode)
	{
	case RDSDisplayQualityMode::Fast:
		return {50, 75, 110, 160};
	case RDSDisplayQualityMode::Balanced:
		return {33, 50, 75, 115};
	case RDSDisplayQualityMode::Crisp:
	default:
		return {DEFAULT_CAPTURE_INTERVAL_MS, 16, 28, 50};
	}
}

void ApplySessionBoolProperty(
	IRDPSRAPISessionProperties *properties,
	const wchar_t *name,
	bool enabled)
{
	if (properties == nullptr || name == nullptr)
		return;
	RDSScopedBStr propertyName(name);
	if (!propertyName.isValid())
		return;
	VARIANT value{};
	value.vt = VT_BOOL;
	value.boolVal = enabled ? VARIANT_TRUE : VARIANT_FALSE;
	(void)properties->put_Property(propertyName.value(), value);
}

void ApplySessionIntProperty(
	IRDPSRAPISessionProperties *properties,
	const wchar_t *name,
	long propertyValue)
{
	if (properties == nullptr || name == nullptr)
		return;
	RDSScopedBStr propertyName(name);
	if (!propertyName.isValid())
		return;
	VARIANT value{};
	value.vt = VT_I4;
	value.lVal = propertyValue;
	(void)properties->put_Property(propertyName.value(), value);
}

void ConfigureHighRefreshSessionProperties(IRDPSRAPISharingSession *session)
{
	if (session == nullptr)
		return;
	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	if (FAILED(session->get_Properties(properties.GetAddressOf())) || !properties)
		return;
	// Enable Windows 10/11 RDP8 full-screen AVC/H.264 hardware-accelerated graphics pipeline
	// and preserve native DWM composition for smooth minimize/maximize window animations.
	// Older Windows versions (e.g. Win7) safely ignore unsupported properties.
	ApplySessionBoolProperty(properties.Get(), L"EnableAvcCodecFullScreenMode", true);
	ApplySessionIntProperty(properties.Get(), L"AvcHwEncodeMode", 1);
	ApplySessionBoolProperty(properties.Get(), L"ForceScaleOptimization", true);
	ApplySessionBoolProperty(properties.Get(), L"EnableOcclusionRemoval", true);
	ApplySessionBoolProperty(properties.Get(), L"DisableDWMConfiguration", true);
	ApplySessionIntProperty(properties.Get(), L"MaxCompressionLevel", 3);
}

bool IsCapturePacingUnsupportedResult(HRESULT result)
{
	return result == E_NOTIMPL
		|| result == DISP_E_MEMBERNOTFOUND
		|| result == DISP_E_UNKNOWNNAME
		|| result == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

HRESULT ApplyFrameCaptureInterval(
	IRDPSRAPISharingSession *session,
	long intervalMs)
{
	if (session == nullptr)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	HRESULT result = session->get_Properties(properties.GetAddressOf());
	if (FAILED(result))
		return result;
	RDSScopedBStr name(L"FrameCaptureIntervalInMs");
	if (!name.isValid())
		return E_OUTOFMEMORY;
	VARIANT value{};
	value.vt = VT_I4;
	value.lVal = intervalMs;
	return properties->put_Property(name.value(), value);
}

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
	, m_qualityMode(RDSDisplayQualityMode::Crisp)
	, m_minimumCaptureIntervalMs(DEFAULT_CAPTURE_INTERVAL_MS)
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

	const RDSScopedDisplayDpi displayDpi;
	// Let legacy RDP Sharing open with the system defaults. Apply pacing later,
	// when a viewer deliberately selects a mode or the send queue grows.
	const bool modernCapture = IsWindows10OrGreater() != FALSE;
	m_minimumCaptureIntervalMs = modernCapture ? DEFAULT_CAPTURE_INTERVAL_MS : LEGACY_CAPTURE_INTERVAL_MS;
	m_captureIntervalMs = m_minimumCaptureIntervalMs;
	m_capturePacingSupported = true;
	if (modernCapture)
	{
		(void)m_session->put_ColorDepth(DEFAULT_HOST_COLOR_DEPTH);
		ConfigureHighRefreshSessionProperties(m_session.Get());
		(void)ApplyFrameCaptureInterval(m_session.Get(), DEFAULT_CAPTURE_INTERVAL_MS);
	}
	const HRESULT result = m_session->Open();
	if (SUCCEEDED(result))
	{
		m_isOpen = true;
		// Keep Windows native minimize/maximize/open/close DWM animations enabled in Balanced and Crisp
		// modes; only suppress animations when the viewer explicitly selects Fast (weak-network) mode.
		if (m_qualityMode == RDSDisplayQualityMode::Fast)
			suppressWindowAnimations();
		if (modernCapture)
			(void)applyCaptureInterval(DEFAULT_CAPTURE_INTERVAL_MS);
	}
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
	return setAttendeeControlLevel(attendeeName, controlLevel, true, changedAttendees);
}

HRESULT RDSSharingProbe::setAttendeeInputLevel(const std::wstring &attendeeName, CTRL_LEVEL controlLevel)
{
	int changedAttendees = 0;
	return setAttendeeControlLevel(attendeeName, controlLevel, false, &changedAttendees);
}

HRESULT RDSSharingProbe::setAttendeeControlLevel(
	const std::wstring &attendeeName,
	CTRL_LEVEL controlLevel,
	bool updateChannelAccess,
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
		HRESULT controlResult = S_OK;
		if (attendee)
		{
			RDSScopedBStr remoteName;
			if (SUCCEEDED(attendee->get_RemoteName(remoteName.receive()))
				&& remoteName.string() == attendeeName)
			{
				controlResult = attendee->put_ControlLevel(controlLevel);
				if (SUCCEEDED(controlResult))
				{
					++(*changedAttendees);
					long id = CONST_ATTENDEE_ID_HOST;
					if (updateChannelAccess && SUCCEEDED(attendee->get_Id(&id)) && id > CONST_ATTENDEE_ID_HOST)
					{
						if (m_whiteboardChannel.isOpen())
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
						if (m_displayOptionsChannel.isOpen())
						{
							if (controlLevel == CTRL_LEVEL_INTERACTIVE)
							{
								if (m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST && m_displayOptionsAttendee != id)
									m_displayOptionsChannel.setAccess(m_displayOptionsAttendee, false);
								m_displayOptionsAttendee = SUCCEEDED(m_displayOptionsChannel.setAccess(id, true))
									? id : CONST_ATTENDEE_ID_HOST;
								m_hasSentHostCursor = false;
							}
							else if (controlLevel == CTRL_LEVEL_VIEW && m_displayOptionsAttendee == id)
							{
								m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
								m_hasSentHostCursor = false;
								m_displayOptionsChannel.setAccess(id, false);
								(void)setHostCursorHidden(false);
								(void)setWallpaperHidden(false);
							}
						}
					}
				}
			}
		}
		VariantClear(&item);
		if (FAILED(controlResult))
			return controlResult;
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

	if (!m_sharedDisplayDevice.empty())
	{
		const auto selected = std::find_if(
			displays.begin(),
			displays.end(),
			[this](const RDSDisplayInformation &display) {
				return display.device == m_sharedDisplayDevice;
			});
		if (selected != displays.end())
		{
			*description = DisplayDescription(*selected);
			return setSharedDesktopRect(selected->bounds);
		}
		m_sharedDisplayDevice.clear();
	}
	RECT bounds{};
	for (const auto &display : displays)
		UnionRect(&bounds, &bounds, &display.bounds);
	*description = L"All displays "
		+ std::to_wstring(bounds.right - bounds.left) + L"x"
		+ std::to_wstring(bounds.bottom - bounds.top);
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

void RDSSharingProbe::resetWhiteboardAttendee()
{
	if (m_whiteboardAttendee > CONST_ATTENDEE_ID_HOST && m_whiteboardChannel.isOpen())
		m_whiteboardChannel.setAccess(m_whiteboardAttendee, false);
	m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
}

HRESULT RDSSharingProbe::enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
	RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch)
{
	if (!m_session)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_session->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result)
		? m_displayOptionsChannel.open(m_session.Get(), manager.Get(), std::move(receive), std::move(receiveBatch))
		: result;
}

HRESULT RDSSharingProbe::sendDisplayOption(RDSDisplayOptionOperation operation)
{
	return m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST
		? m_displayOptionsChannel.send(m_displayOptionsAttendee, operation)
		: E_ACCESSDENIED;
}

HRESULT RDSSharingProbe::sendBatchGrant(std::uint64_t controlGeneration)
{
	return m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST
		? m_displayOptionsChannel.sendBatch(m_displayOptionsAttendee,
			{RDSRdpBatchOperation::GrantRdpBatchOperation, controlGeneration, 0, {}})
		: E_ACCESSDENIED;
}

bool RDSSharingProbe::isDisplayOptionsAttendee(long attendee) const
{
	return attendee > CONST_ATTENDEE_ID_HOST && attendee == m_displayOptionsAttendee;
}

void RDSSharingProbe::resetDisplayOptionsAttendee()
{
	if (m_displayOptionsAttendee > CONST_ATTENDEE_ID_HOST && m_displayOptionsChannel.isOpen())
		m_displayOptionsChannel.setAccess(m_displayOptionsAttendee, false);
	m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	m_hasSentHostCursor = false;
	(void)setHostCursorHidden(false);
	(void)setWallpaperHidden(false);
	if (setDisplayQualityMode(RDSDisplayQualityMode::Crisp) != S_OK)
		restoreWindowAnimations();
}

void RDSSharingProbe::suppressWindowAnimations()
{
	// Update session memory only (flags=0) so user registry preferences are never modified.
	if (!m_savedAnimationValid)
	{
		ANIMATIONINFO info{};
		info.cbSize = sizeof(info);
		if (SystemParametersInfoW(SPI_GETANIMATION, info.cbSize, &info, 0) && info.iMinAnimate != 0)
		{
			ANIMATIONINFO disabled = info;
			disabled.iMinAnimate = 0;
			if (SystemParametersInfoW(SPI_SETANIMATION, disabled.cbSize, &disabled, 0))
			{
				m_savedAnimation = info;
				m_savedAnimationValid = true;
			}
		}
	}
	// Windows 10/11 DWM fade/zoom animations emit 10+ intermediate full-screen blended frames
	// during window open/minimize; disabling client-area, menu, and full-window-drag effects
	// in session memory cuts window-transition traffic dramatically.
	if (!m_savedClientAreaAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETCLIENTAREAANIMATION, 0, nullptr, 0))
			{
				m_savedClientAreaAnimation = enabled;
				m_savedClientAreaAnimationValid = true;
			}
		}
	}
	if (!m_savedDragFullWindowsValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETDRAGFULLWINDOWS, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETDRAGFULLWINDOWS, FALSE, nullptr, 0))
			{
				m_savedDragFullWindows = enabled;
				m_savedDragFullWindowsValid = true;
			}
		}
	}
	if (!m_savedMenuAnimationValid)
	{
		BOOL enabled = FALSE;
		if (SystemParametersInfoW(SPI_GETMENUANIMATION, 0, &enabled, 0) && enabled != FALSE)
		{
			if (SystemParametersInfoW(SPI_SETMENUANIMATION, 0, nullptr, 0))
			{
				m_savedMenuAnimation = enabled;
				m_savedMenuAnimationValid = true;
			}
		}
	}
}

HRESULT RDSSharingProbe::setWallpaperHidden(bool hidden)
{
	if (hidden == m_wallpaperHidden)
		return S_OK;
	if (hidden)
	{
		// Prefer IDesktopWallpaper::Enable(FALSE) on Windows 8/10/11: works cleanly with
		// Windows Spotlight, slideshows, and multi-monitor setups without touching registry paths.
		Microsoft::WRL::ComPtr<IDesktopWallpaper> desktopWallpaper;
		if (SUCCEEDED(CoCreateInstance(
			CLSID_DesktopWallpaper,
			nullptr,
			CLSCTX_LOCAL_SERVER,
			IID_PPV_ARGS(desktopWallpaper.GetAddressOf())))
			&& SUCCEEDED(desktopWallpaper->Enable(FALSE)))
		{
			m_wallpaperUsedCom = true;
			m_wallpaperHidden = true;
			return S_OK;
		}
		m_wallpaperUsedCom = false;
		std::array<wchar_t, 4096> currentWallpaper{};
		if (!SystemParametersInfoW(
			SPI_GETDESKWALLPAPER,
			static_cast<UINT>(currentWallpaper.size()),
			currentWallpaper.data(),
			0))
		{
			return HRESULT_FROM_WIN32(GetLastError());
		}
		m_savedWallpaper.assign(currentWallpaper.data());
		m_savedWallpaperWasSolid = m_savedWallpaper.empty();
		if (!m_savedWallpaperWasSolid)
		{
			wchar_t emptyPath[] = L"";
			// Broadcast repaint without SPIF_UPDATEINIFILE so the original wallpaper path remains in registry.
			if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, emptyPath, SPIF_SENDCHANGE))
			{
				const DWORD error = GetLastError();
				m_savedWallpaper.clear();
				return HRESULT_FROM_WIN32(error);
			}
		}
		m_wallpaperHidden = true;
		return S_OK;
	}
	m_wallpaperHidden = false;
	HRESULT result = S_OK;
	if (m_wallpaperUsedCom)
	{
		m_wallpaperUsedCom = false;
		Microsoft::WRL::ComPtr<IDesktopWallpaper> desktopWallpaper;
		result = CoCreateInstance(
			CLSID_DesktopWallpaper,
			nullptr,
			CLSCTX_LOCAL_SERVER,
			IID_PPV_ARGS(desktopWallpaper.GetAddressOf()));
		if (SUCCEEDED(result))
			result = desktopWallpaper->Enable(TRUE);
		return result;
	}
	if (!m_savedWallpaperWasSolid && !m_savedWallpaper.empty())
	{
		if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, m_savedWallpaper.data(), SPIF_SENDCHANGE))
			result = HRESULT_FROM_WIN32(GetLastError());
	}
	m_savedWallpaper.clear();
	m_savedWallpaperWasSolid = false;
	return result;
}

bool RDSSharingProbe::isWallpaperHidden() const
{
	return m_wallpaperHidden;
}

HRESULT RDSSharingProbe::setHostCursorHidden(bool hidden)
{
	if (hidden == m_hostCursorHidden)
		return S_OK;
	if (hidden)
	{
		EnsureHostCursorRestoreHooks();
		const HCURSOR baseBlank = CreateHostTransparentCursor();
		if (baseBlank == nullptr)
			return HRESULT_FROM_WIN32(GetLastError());
		bool anyReplaced = false;
		for (const DWORD cursorId : HOST_SYSTEM_CURSOR_IDS)
		{
			const HCURSOR copy = reinterpret_cast<HCURSOR>(CopyIcon(baseBlank));
			if (copy == nullptr)
				continue;
			if (SetSystemCursor(copy, cursorId))
				anyReplaced = true;
			else
				DestroyIcon(copy);
		}
		DestroyIcon(baseBlank);
		if (!anyReplaced)
		{
			SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
			return HRESULT_FROM_WIN32(GetLastError());
		}
		m_hostCursorHidden = true;
		g_hostSystemCursorsHidden.store(true, std::memory_order_release);
		return S_OK;
	}
	m_hostCursorHidden = false;
	g_hostSystemCursorsHidden.store(false, std::memory_order_release);
	return SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0)
		? S_OK
		: HRESULT_FROM_WIN32(GetLastError());
}

bool RDSSharingProbe::isHostCursorHidden() const
{
	return m_hostCursorHidden;
}

HRESULT RDSSharingProbe::applyCaptureInterval(long intervalMs)
{
	if (!m_capturePacingSupported)
		return S_FALSE;
	const HRESULT result = ApplyFrameCaptureInterval(m_session.Get(), intervalMs);
	if (result == S_OK)
		m_captureIntervalMs = intervalMs;
	else if (m_minimumCaptureIntervalMs == LEGACY_CAPTURE_INTERVAL_MS || result == S_FALSE
		|| IsCapturePacingUnsupportedResult(result) || result == E_ACCESSDENIED)
		m_capturePacingSupported = false;
	return result;
}

HRESULT RDSSharingProbe::setDisplayQualityMode(RDSDisplayQualityMode mode)
{
	if (m_isOpen && m_session)
	{
		const long intervalMs = (std::max)(m_minimumCaptureIntervalMs, PacingProfileForMode(mode).baseMs);
		if (intervalMs != m_captureIntervalMs)
		{
			const HRESULT result = applyCaptureInterval(intervalMs);
			if (result != S_OK)
				return result;
		}
		if (mode == RDSDisplayQualityMode::Fast)
			suppressWindowAnimations();
		else
			restoreWindowAnimations();
	}
	m_qualityMode = mode;
	m_lastCapturePressure = {};
	return S_OK;
}

RDSDisplayQualityMode RDSSharingProbe::displayQualityMode() const
{
	return m_qualityMode;
}

void RDSSharingProbe::restoreWindowAnimations()
{
	if (m_savedMenuAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETMENUANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedMenuAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedMenuAnimationValid = false;
		m_savedMenuAnimation = FALSE;
	}
	if (m_savedDragFullWindowsValid)
	{
		SystemParametersInfoW(SPI_SETDRAGFULLWINDOWS, m_savedDragFullWindows != FALSE ? TRUE : FALSE, nullptr, 0);
		m_savedDragFullWindowsValid = false;
		m_savedDragFullWindows = FALSE;
	}
	if (m_savedClientAreaAnimationValid)
	{
		SystemParametersInfoW(
			SPI_SETCLIENTAREAANIMATION,
			0,
			reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(m_savedClientAreaAnimation != FALSE ? 1U : 0U)),
			0);
		m_savedClientAreaAnimationValid = false;
		m_savedClientAreaAnimation = FALSE;
	}
	if (m_savedAnimationValid)
	{
		SystemParametersInfoW(SPI_SETANIMATION, m_savedAnimation.cbSize, &m_savedAnimation, 0);
		m_savedAnimationValid = false;
		m_savedAnimation = {};
	}
}

void RDSSharingProbe::restoreDesktopEffects()
{
	(void)setHostCursorHidden(false);
	(void)setWallpaperHidden(false);
	restoreWindowAnimations();
}

void RDSSharingProbe::close()
{
	m_whiteboardAttendee = CONST_ATTENDEE_ID_HOST;
	m_whiteboardChannel.close();
	m_displayOptionsAttendee = CONST_ATTENDEE_ID_HOST;
	m_hasSentHostCursor = false;
	m_displayOptionsChannel.close();
	restoreDesktopEffects();
	if (m_isOpen && m_session)
		m_session->Close();
	m_isOpen = false;
	m_qualityMode = RDSDisplayQualityMode::Crisp;
	m_minimumCaptureIntervalMs = DEFAULT_CAPTURE_INTERVAL_MS;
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
	const bool crisp = m_qualityMode == RDSDisplayQualityMode::Crisp;
	const bool legacyCapture = m_minimumCaptureIntervalMs == LEGACY_CAPTURE_INTERVAL_MS;
	const auto profile = PacingProfileForMode(legacyCapture && crisp ? RDSDisplayQualityMode::Balanced : m_qualityMode);
	const bool fastCapture = crisp && !legacyCapture;
	const std::uint64_t moderateThreshold = fastCapture ? 200U : 110U;
	const std::uint64_t heavyThreshold = fastCapture ? 360U : 240U;
	const std::uint64_t severeThreshold = fastCapture ? 550U : 420U;
	long interval = profile.baseMs;
	if (queuedMilliseconds >= severeThreshold)
		interval = profile.severeMs;
	else if (queuedMilliseconds >= heavyThreshold)
		interval = profile.heavyMs;
	else if (queuedMilliseconds >= moderateThreshold)
		interval = profile.moderateMs;
	const auto now = std::chrono::steady_clock::now();
	if (interval >= m_captureIntervalMs)
		m_lastCapturePressure = now;
	if (interval == m_captureIntervalMs
		|| (interval < m_captureIntervalMs && now - m_lastCapturePressure < std::chrono::milliseconds(200)))
	{
		return S_FALSE;
	}

	return applyCaptureInterval(interval);
}

void RDSSharingProbe::syncHostCursorShape()
{
	if (!m_isOpen || m_displayOptionsAttendee <= CONST_ATTENDEE_ID_HOST || !m_displayOptionsChannel.isOpen())
		return;
	CURSORINFO cursor{sizeof(cursor)};
	if (!GetCursorInfo(&cursor))
		return;
	const HCURSOR active = (cursor.flags & CURSOR_SHOWING) ? cursor.hCursor : nullptr;
	const auto now = std::chrono::steady_clock::now();
	// A custom shape needs GDI bitmap inspection. Recheck periodically in case Windows recycles its handle.
	if (m_hasSentHostCursor && active == m_classifiedCursor && now < m_cursorRecheckAt)
		return;
	const auto current = ClassifyHostCursor(active);
	m_classifiedCursor = active;
	m_cursorRecheckAt = now + std::chrono::seconds(1);
	if (m_hasSentHostCursor && current == m_lastSentHostCursor)
		return;
	if (SUCCEEDED(m_displayOptionsChannel.send(m_displayOptionsAttendee, current)))
	{
		m_lastSentHostCursor = current;
		m_hasSentHostCursor = true;
	}
	else
	{
		m_hasSentHostCursor = false;
	}
}

bool RDSSharingProbe::isOpen() const
{
	return m_isOpen;
}
}
