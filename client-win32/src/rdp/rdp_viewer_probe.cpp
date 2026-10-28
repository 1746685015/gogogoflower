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

#include "remote/scoped_bstr.h"

namespace remote
{
RDSViewerProbe::RDSViewerProbe()
	: m_viewer()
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

	return CoCreateInstance(
		__uuidof(RDPViewer),
		nullptr,
		CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(m_viewer.ReleaseAndGetAddressOf()));
}

HRESULT RDSViewerProbe::connect(const std::wstring &connectionString)
{
	if (!m_viewer)
		return CO_E_NOTINITIALIZED;
	if (connectionString.empty())
		return E_INVALIDARG;

	RDSScopedBStr invitation(connectionString.c_str());
	RDSScopedBStr viewerName(L"M0Viewer");
	RDSScopedBStr password(L"");
	if (!invitation.isValid() || !viewerName.isValid() || !password.isValid())
		return E_OUTOFMEMORY;

	HRESULT result = m_viewer->Connect(
		invitation.value(),
		viewerName.value(),
		password.value());
	if (SUCCEEDED(result))
		m_isConnected = true;
	return result;
}

void RDSViewerProbe::disconnect()
{
	if (m_isConnected && m_viewer)
		m_viewer->Disconnect();
	m_isConnected = false;
	m_viewer.Reset();
}

bool RDSViewerProbe::isConnected() const
{
	return m_isConnected;
}
}
