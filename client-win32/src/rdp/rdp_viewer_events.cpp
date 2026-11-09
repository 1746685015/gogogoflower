/*
 * File: rdp_viewer_events.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Receive the Viewer connection-point authentication and failure events.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_events.h"

namespace remote
{
RDSViewerEvents::RDSViewerEvents()
	: m_state(RDSViewerConnectionState::IdleViewerConnectionState)
	, m_lastError(S_OK)
{
}

void RDSViewerEvents::beginConnection()
{
	m_lastError.store(S_OK);
	m_state.store(RDSViewerConnectionState::ConnectingViewerConnectionState);
}

RDSViewerConnectionState RDSViewerEvents::state() const
{
	return m_state.load();
}

HRESULT RDSViewerEvents::lastError() const
{
	return m_lastError.load();
}

HRESULT RDSViewerEvents::GetTypeInfoCount(UINT *count)
{
	if (count == nullptr)
		return E_POINTER;
	*count = 0;
	return S_OK;
}

HRESULT RDSViewerEvents::GetTypeInfo(UINT, LCID, ITypeInfo **typeInfo)
{
	if (typeInfo == nullptr)
		return E_POINTER;
	*typeInfo = nullptr;
	return DISP_E_BADINDEX;
}

HRESULT RDSViewerEvents::GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *)
{
	return DISP_E_UNKNOWNNAME;
}

HRESULT RDSViewerEvents::Invoke(
	DISPID identifier, REFIID interfaceId, LCID, WORD, DISPPARAMS *parameters,
	VARIANT *, EXCEPINFO *, UINT *)
{
	if (interfaceId != IID_NULL)
		return DISP_E_UNKNOWNINTERFACE;
	const RDSViewerConnectionState currentState = m_state.load();
	if (currentState == RDSViewerConnectionState::IdleViewerConnectionState
		|| currentState == RDSViewerConnectionState::FailedViewerConnectionState
		|| currentState == RDSViewerConnectionState::ClosedViewerConnectionState)
	{
		return S_OK;
	}
	switch (identifier)
	{
	case DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED:
	{
		RDSViewerConnectionState expected = RDSViewerConnectionState::ConnectingViewerConnectionState;
		m_state.compare_exchange_strong(expected, RDSViewerConnectionState::EstablishedViewerConnectionState);
		break;
	}
	case DISPID_RDPSRAPI_EVENT_ON_VIEWER_AUTHENTICATED:
	{
		RDSViewerConnectionState expected = m_state.load();
		while (expected == RDSViewerConnectionState::ConnectingViewerConnectionState
			|| expected == RDSViewerConnectionState::EstablishedViewerConnectionState)
		{
			if (m_state.compare_exchange_weak(expected, RDSViewerConnectionState::AuthenticatedViewerConnectionState))
				break;
		}
		break;
	}
	case DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTFAILED:
	case DISPID_RDPSRAPI_EVENT_ON_ERROR:
	{
		HRESULT error = E_FAIL;
		if (parameters != nullptr && parameters->cArgs > 0 && parameters->rgvarg != nullptr
			&& parameters->rgvarg[0].vt == VT_I4 && FAILED(parameters->rgvarg[0].lVal))
		{
			error = parameters->rgvarg[0].lVal;
		}
		m_lastError.store(error);
		m_state.store(RDSViewerConnectionState::FailedViewerConnectionState);
		break;
	}
	case DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED:
		m_lastError.store(HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
		m_state.store(RDSViewerConnectionState::ClosedViewerConnectionState);
		break;
	default:
		break;
	}
	return S_OK;
}
}
