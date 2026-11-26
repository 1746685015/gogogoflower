/*
 * File: rdp_viewer_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Viewer feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_probe.h"

#include <windows.h>
#include <commctrl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>

#include "remote/scoped_bstr.h"

namespace
{
using RDSAtlAxWinInitFunction = BOOL (WINAPI *)();
using RDSAtlAxGetControlFunction = HRESULT (WINAPI *)(HWND, IUnknown **);
constexpr UINT_PTR VIEWER_HOST_SUBCLASS_ID = 1U;

HMODULE LoadSystemAtl()
{
	std::array<wchar_t, MAX_PATH> systemDirectory = {};
	const UINT length = GetSystemDirectoryW(
		systemDirectory.data(),
		static_cast<UINT>(systemDirectory.size()));
	if (length == 0 || length >= systemDirectory.size())
		return nullptr;

	std::wstring atlPath(systemDirectory.data(), length);
	atlPath += L"\\atl.dll";
	return LoadLibraryW(atlPath.c_str());
}
}

namespace remote
{
RECT FitViewerToViewport(const SIZE &viewport, const SIZE &desktop)
{
	if (viewport.cx <= 0 || viewport.cy <= 0)
		return RECT{};
	if (desktop.cx <= 0 || desktop.cy <= 0)
		return RECT{0, 0, viewport.cx, viewport.cy};

	const std::int64_t widthTimesDesktopHeight = static_cast<std::int64_t>(viewport.cx) * desktop.cy;
	const std::int64_t heightTimesDesktopWidth = static_cast<std::int64_t>(viewport.cy) * desktop.cx;
	SIZE fitted = viewport;
	if (widthTimesDesktopHeight <= heightTimesDesktopWidth)
		fitted.cy = (std::max)(1L, static_cast<LONG>(widthTimesDesktopHeight / desktop.cx));
	else
		fitted.cx = (std::max)(1L, static_cast<LONG>(heightTimesDesktopWidth / desktop.cy));
	const LONG left = (viewport.cx - fitted.cx) / 2;
	const LONG top = (viewport.cy - fitted.cy) / 2;
	return RECT{left, top, left + fitted.cx, top + fitted.cy};
}

RDSViewerProbe::RDSViewerProbe()
	: m_viewer()
	, m_connectionPoint()
	, m_events()
	, m_eventCookie(0)
	, m_atlModule(nullptr)
	, m_hostWindow(nullptr)
	, m_isConnected(false)
{
}

RDSViewerProbe::~RDSViewerProbe()
{
	disconnect();
}

HRESULT RDSViewerProbe::init()
{
	if (m_viewer)
		return S_OK;

	HRESULT result = CoCreateInstance(
		__uuidof(RDPViewer),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(m_viewer.ReleaseAndGetAddressOf()));
	if (SUCCEEDED(result))
		result = configureViewer();
	if (FAILED(result))
		disconnect();
	return result;
}

HRESULT RDSViewerProbe::initHosted(HWND parentWindow)
{
	if (parentWindow == nullptr)
		return E_INVALIDARG;
	if (m_viewer)
		return S_OK;

	m_atlModule = LoadSystemAtl();
	if (m_atlModule == nullptr)
		return HRESULT_FROM_WIN32(GetLastError());

	const FARPROC initAddress = GetProcAddress(m_atlModule, "AtlAxWinInit");
	const FARPROC getControlAddress = GetProcAddress(m_atlModule, "AtlAxGetControl");
	if (initAddress == nullptr || getControlAddress == nullptr)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
		return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
	}
	const RDSAtlAxWinInitFunction initFunction =
		reinterpret_cast<RDSAtlAxWinInitFunction>(initAddress);
	const RDSAtlAxGetControlFunction getControlFunction =
		reinterpret_cast<RDSAtlAxGetControlFunction>(getControlAddress);
	if (initFunction() == FALSE)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
		return E_FAIL;
	}

	std::array<wchar_t, 64> classIdentifier = {};
	if (StringFromGUID2(
		__uuidof(RDPViewer),
		classIdentifier.data(),
		static_cast<int>(classIdentifier.size())) <= 0)
	{
		disconnect();
		return E_UNEXPECTED;
	}

	RECT clientArea = {};
	if (GetClientRect(parentWindow, &clientArea) == FALSE)
	{
		const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
		disconnect();
		return result;
	}
	m_hostWindow = CreateWindowExW(
		0,
		L"AtlAxWin",
		classIdentifier.data(),
		WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
		0,
		0,
		clientArea.right,
		clientArea.bottom,
		parentWindow,
		nullptr,
		GetModuleHandleW(nullptr),
		nullptr);
	if (m_hostWindow == nullptr)
	{
		const HRESULT result = HRESULT_FROM_WIN32(GetLastError());
		disconnect();
		return result;
	}

	Microsoft::WRL::ComPtr<IUnknown> control;
	HRESULT result = getControlFunction(m_hostWindow, control.GetAddressOf());
	if (SUCCEEDED(result))
		result = control.As(&m_viewer);
	if (SUCCEEDED(result))
		result = configureViewer();
	if (FAILED(result))
		disconnect();
	return result;
}

HRESULT RDSViewerProbe::configureViewer()
{
	HRESULT result = m_viewer->put_SmartSizing(VARIANT_TRUE);
	if (FAILED(result))
		return result;
	if (m_hostWindow != nullptr
		&& !SetWindowSubclass(m_hostWindow, &RDSViewerProbe::viewerHostProcedure, VIEWER_HOST_SUBCLASS_ID,
			reinterpret_cast<DWORD_PTR>(this)))
	{
		return E_FAIL;
	}

	Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
	result = m_viewer.As(&container);
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), m_connectionPoint.GetAddressOf());
	if (FAILED(result))
		return result;
	m_events = Microsoft::WRL::Make<RDSViewerEvents>(m_hostWindow);
	if (!m_events)
		return E_OUTOFMEMORY;
	return m_connectionPoint->Advise(m_events.Get(), &m_eventCookie);
}

HRESULT RDSViewerProbe::connect(const std::wstring &connectionString)
{
	return connect(connectionString, L"M0Viewer");
}

HRESULT RDSViewerProbe::connect(const std::wstring &connectionString, const std::wstring &viewerNameText)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	if (connectionString.empty() || viewerNameText.empty())
		return E_INVALIDARG;

	RDSScopedBStr invitation(connectionString.c_str());
	RDSScopedBStr viewerName(viewerNameText.c_str());
	RDSScopedBStr password(L"");
	if (!invitation.isValid() || !viewerName.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	m_events->beginConnection();
	HRESULT result = m_viewer->Connect(
		invitation.value(),
		viewerName.value(),
		password.value());
	if (SUCCEEDED(result))
		m_isConnected = true;
	return result;
}

HRESULT RDSViewerProbe::setTransportStream(IRDPSRAPITransportStream *stream)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	if (stream == nullptr)
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<IRDPSRAPISessionProperties> properties;
	HRESULT result = m_viewer->get_Properties(properties.GetAddressOf());
	if (FAILED(result))
		return result;

	RDSScopedBStr propertyName(L"SetNetworkStream");
	if (!propertyName.isValid())
		return E_OUTOFMEMORY;

	VARIANT propertyValue;
	VariantInit(&propertyValue);
	propertyValue.vt = VT_UNKNOWN;
	propertyValue.punkVal = stream;
	stream->AddRef();
	result = properties->put_Property(propertyName.value(), propertyValue);
	VariantClear(&propertyValue);
	return result;
}

HRESULT RDSViewerProbe::connectUsingTransportStream(
	IRDPSRAPITransportStream *stream,
	const std::wstring &connectionString,
	const std::wstring &viewerName)
{
	if (connectionString.empty() || viewerName.empty())
		return E_INVALIDARG;

	HRESULT result = setTransportStream(stream);
	if (FAILED(result))
		return result;

	RDSScopedBStr ignoredConnectionString(connectionString.c_str());
	RDSScopedBStr name(viewerName.c_str());
	RDSScopedBStr password(L"");
	if (!ignoredConnectionString.isValid() || !name.isValid() || !password.isValid())
		return E_OUTOFMEMORY;
	m_events->beginConnection();
	result = m_viewer->Connect(
		ignoredConnectionString.value(),
		name.value(),
		password.value());
	if (SUCCEEDED(result))
		m_isConnected = true;
	return result;
}

void RDSViewerProbe::resize(int, int)
{
	layoutViewer();
}

void RDSViewerProbe::layoutViewer()
{
	if (m_hostWindow == nullptr)
		return;
	RECT viewport = {};
	if (!GetClientRect(GetParent(m_hostWindow), &viewport))
		return;
	const SIZE desktop = m_events ? m_events->desktopSize() : SIZE{};
	const RECT bounds = FitViewerToViewport(SIZE{viewport.right, viewport.bottom}, desktop);
	SetWindowPos(
		m_hostWindow,
		nullptr,
		bounds.left,
		bounds.top,
		bounds.right - bounds.left,
		bounds.bottom - bounds.top,
		SWP_NOACTIVATE | SWP_NOZORDER);
}

LRESULT CALLBACK RDSViewerProbe::viewerHostProcedure(
	HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
	UINT_PTR subclassId, DWORD_PTR referenceData)
{
	auto *viewer = reinterpret_cast<RDSViewerProbe *>(referenceData);
	if (message == VIEWER_DESKTOP_SIZE_MESSAGE)
	{
		viewer->layoutViewer();
		return 0;
	}
	if (message == WM_NCDESTROY)
	{
		RemoveWindowSubclass(window, &RDSViewerProbe::viewerHostProcedure, subclassId);
		viewer->m_hostWindow = nullptr;
	}
	return DefSubclassProc(window, message, wordParameter, longParameter);
}

void RDSViewerProbe::disconnect()
{
	m_whiteboardChannel.close();
	const bool wasConnected = m_isConnected;
	m_isConnected = false;
	if (wasConnected && m_viewer)
		m_viewer->Disconnect();
	if (m_connectionPoint && m_eventCookie != 0)
		m_connectionPoint->Unadvise(m_eventCookie);
	m_eventCookie = 0;
	m_connectionPoint.Reset();
	m_events.Reset();
	m_viewer.Reset();
	if (m_hostWindow != nullptr)
	{
		DestroyWindow(m_hostWindow);
		m_hostWindow = nullptr;
	}
	if (m_atlModule != nullptr)
	{
		FreeLibrary(m_atlModule);
		m_atlModule = nullptr;
	}
}

bool RDSViewerProbe::isConnected() const
{
	return m_isConnected;
}

RDSViewerConnectionState RDSViewerProbe::connectionState() const
{
	return m_events ? m_events->state() : RDSViewerConnectionState::IdleViewerConnectionState;
}

HWND RDSViewerProbe::surfaceWindow() const
{
	return m_hostWindow;
}

HRESULT RDSViewerProbe::enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannelManager> manager;
	const HRESULT result = m_viewer->get_VirtualChannelManager(manager.GetAddressOf());
	return SUCCEEDED(result) ? m_whiteboardChannel.open(m_viewer.Get(), manager.Get(), std::move(receive)) : result;
}

HRESULT RDSViewerProbe::sendWhiteboard(const RDSWhiteboardMessage &message)
{
	return m_whiteboardChannel.send(CONST_ATTENDEE_ID_HOST, message);
}

HRESULT RDSViewerProbe::lastConnectionError() const
{
	return m_events ? m_events->lastError() : S_OK;
}
}
