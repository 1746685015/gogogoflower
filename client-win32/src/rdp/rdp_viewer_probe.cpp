/*
 * File: rdp_viewer_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the RDP Viewer feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_probe.h"

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <string>

#include "remote/scoped_bstr.h"

namespace
{
using RDSAtlAxWinInitFunction = BOOL (WINAPI *)();
using RDSAtlAxGetControlFunction = HRESULT (WINAPI *)(HWND, IUnknown **);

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
		result = subscribeEvents();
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
		result = subscribeEvents();
	if (FAILED(result))
		disconnect();
	return result;
}

HRESULT RDSViewerProbe::subscribeEvents()
{
	Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
	HRESULT result = m_viewer.As(&container);
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), m_connectionPoint.GetAddressOf());
	if (FAILED(result))
		return result;
	m_events = Microsoft::WRL::Make<RDSViewerEvents>();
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

void RDSViewerProbe::resize(int width, int height)
{
	if (m_hostWindow == nullptr)
		return;
	SetWindowPos(
		m_hostWindow,
		nullptr,
		0,
		0,
		(std::max)(0, width),
		(std::max)(0, height),
		SWP_NOACTIVATE | SWP_NOZORDER);
}

void RDSViewerProbe::disconnect()
{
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

HRESULT RDSViewerProbe::lastConnectionError() const
{
	return m_events ? m_events->lastError() : S_OK;
}
}
