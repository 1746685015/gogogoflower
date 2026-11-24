/*
 * File: rdp_viewer_events.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Receive the Viewer connection-point authentication and failure events.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_events.h"

#include <cstdint>
#include <limits>

namespace remote
{
namespace
{
bool HasIntegerArguments(const DISPPARAMS *parameters, UINT count)
{
	if (parameters == nullptr || parameters->rgvarg == nullptr || parameters->cArgs != count)
		return false;
	for (UINT index = 0; index < count; ++index)
	{
		if (parameters->rgvarg[index].vt != VT_I4)
			return false;
	}
	return true;
}
}

RDSViewerEvents::RDSViewerEvents(HWND layoutWindow)
	: m_layoutWindow(layoutWindow)
	, m_state(RDSViewerConnectionState::IdleViewerConnectionState)
	, m_lastError(S_OK)
	, m_desktopSize(SIZE{})
{
}

void RDSViewerEvents::beginConnection()
{
	m_desktopSize.store(SIZE{});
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

SIZE RDSViewerEvents::desktopSize() const
{
	return m_desktopSize.load();
}

void RDSViewerEvents::updateDesktopSize(const SIZE &size)
{
	if (size.cx <= 0 || size.cy <= 0)
		return;
	const SIZE previous = m_desktopSize.exchange(size);
	if (m_layoutWindow != nullptr && (size.cx != previous.cx || size.cy != previous.cy))
		PostMessageW(m_layoutWindow, VIEWER_DESKTOP_SIZE_MESSAGE, 0, 0);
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
	case DISPID_RDPSRAPI_EVENT_ON_SHARED_DESKTOP_SETTINGS_CHANGED:
		// IDispatch places the last argument first: color depth, height, width.
		if (HasIntegerArguments(parameters, 3))
			updateDesktopSize(SIZE{parameters->rgvarg[2].lVal, parameters->rgvarg[1].lVal});
		break;
	case DISPID_RDPSRAPI_EVENT_ON_SHARED_RECT_CHANGED:
	{
		if (!HasIntegerArguments(parameters, 4))
			break;
		const VARIANT *arguments = parameters->rgvarg;
		const std::int64_t width = static_cast<std::int64_t>(arguments[1].lVal) - arguments[3].lVal;
		const std::int64_t height = static_cast<std::int64_t>(arguments[0].lVal) - arguments[2].lVal;
		constexpr LONG MAXIMUM_DIMENSION = (std::numeric_limits<LONG>::max)();
		if (width > 0 && width <= MAXIMUM_DIMENSION && height > 0 && height <= MAXIMUM_DIMENSION)
			updateDesktopSize(SIZE{static_cast<LONG>(width), static_cast<LONG>(height)});
		break;
	}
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
