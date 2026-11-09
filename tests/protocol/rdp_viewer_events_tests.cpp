/*
 * File: rdp_viewer_events_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Verify Viewer authentication, failure, and stale callback transitions.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_events.h"

#include <wrl/client.h>

#include <iostream>

namespace
{
HRESULT Deliver(remote::RDSViewerEvents *events, DISPID identifier)
{
	DISPPARAMS parameters = {};
	return events->Invoke(identifier, IID_NULL, 0, DISPATCH_METHOD, &parameters, nullptr, nullptr, nullptr);
}

bool TestConnectionEvents()
{
	auto events = Microsoft::WRL::Make<remote::RDSViewerEvents>();
	if (!events)
		return false;
	events->beginConnection();
	if (events->state() != remote::RDSViewerConnectionState::ConnectingViewerConnectionState
		|| FAILED(Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED))
		|| events->state() != remote::RDSViewerConnectionState::EstablishedViewerConnectionState
		|| FAILED(Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_AUTHENTICATED))
		|| events->state() != remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState)
	{
		return false;
	}
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTED);
	if (events->state() != remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState)
		return false;
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED);
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_AUTHENTICATED);
	if (events->state() != remote::RDSViewerConnectionState::ClosedViewerConnectionState)
		return false;
	events->beginConnection();
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_CONNECTFAILED);
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_AUTHENTICATED);
	return events->state() == remote::RDSViewerConnectionState::FailedViewerConnectionState
		&& FAILED(events->lastError());
}
}

int main()
{
	if (!TestConnectionEvents())
	{
		std::cerr << "Viewer event state tests failed.\n";
		return 1;
	}
	std::cout << "Viewer event state tests passed.\n";
	return 0;
}
