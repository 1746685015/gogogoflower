/*
 * File: rdp_viewer_events_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Verify Viewer authentication, desktop-size callbacks, and fitted viewports.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_events.h"

#include <wrl/client.h>

#include <array>
#include <iostream>

#include "rdp/rdp_viewer_probe.h"

namespace
{
HRESULT Deliver(remote::RDSViewerEvents *events, DISPID identifier, DISPPARAMS *parameters)
{
	return events->Invoke(identifier, IID_NULL, 0, DISPATCH_METHOD, parameters, nullptr, nullptr, nullptr);
}

HRESULT Deliver(remote::RDSViewerEvents *events, DISPID identifier)
{
	DISPPARAMS parameters = {};
	return Deliver(events, identifier, &parameters);
}

bool TestConnectionEvents()
{
	auto events = Microsoft::WRL::Make<remote::RDSViewerEvents>(nullptr);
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

bool TestDesktopSizeEvents()
{
	auto events = Microsoft::WRL::Make<remote::RDSViewerEvents>(nullptr);
	if (!events)
		return false;
	events->beginConnection();
	std::array<VARIANTARG, 4> arguments{};
	for (auto &argument : arguments)
		argument.vt = VT_I4;
	arguments[0].lVal = 32;
	arguments[1].lVal = 2160;
	arguments[2].lVal = 3840;
	DISPPARAMS parameters{arguments.data(), nullptr, 3, 0};
	if (FAILED(Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_SHARED_DESKTOP_SETTINGS_CHANGED, &parameters)))
		return false;
	const SIZE desktop = events->desktopSize();
	if (desktop.cx != 3840 || desktop.cy != 2160)
		return false;

	arguments[0].lVal = 1080;
	arguments[1].lVal = 0;
	arguments[2].lVal = 0;
	arguments[3].lVal = -1920;
	parameters.cArgs = 4;
	if (FAILED(Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_SHARED_RECT_CHANGED, &parameters)))
		return false;
	const SIZE sharedRect = events->desktopSize();
	if (sharedRect.cx != 1920 || sharedRect.cy != 1080)
		return false;
	arguments[0].lVal = 1200;
	arguments[0].vt = VT_EMPTY;
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_SHARED_RECT_CHANGED, &parameters);
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_VIEWER_DISCONNECTED);
	arguments[0].vt = VT_I4;
	arguments[0].lVal = 900;
	Deliver(events.Get(), DISPID_RDPSRAPI_EVENT_ON_SHARED_RECT_CHANGED, &parameters);
	const SIZE closed = events->desktopSize();
	if (closed.cx != 1920 || closed.cy != 1080)
		return false;
	events->beginConnection();
	const SIZE reconnected = events->desktopSize();
	return reconnected.cx == 0 && reconnected.cy == 0;
}

bool TestFitViewerViewport()
{
	const RECT wideDesktop{0, 175, 800, 625};
	const RECT tallDesktop{187, 0, 412, 400};
	const RECT unknownDesktop{0, 0, 800, 600};
	const RECT minimized{};
	const RECT fittedWide = remote::FitViewerToViewport(SIZE{800, 800}, SIZE{1920, 1080});
	const RECT fittedTall = remote::FitViewerToViewport(SIZE{600, 400}, SIZE{1080, 1920});
	const RECT fittedUnknown = remote::FitViewerToViewport(SIZE{800, 600}, SIZE{});
	const RECT fittedMinimized = remote::FitViewerToViewport(SIZE{}, SIZE{1920, 1080});
	return EqualRect(&fittedWide, &wideDesktop) != FALSE
		&& EqualRect(&fittedTall, &tallDesktop) != FALSE
		&& EqualRect(&fittedUnknown, &unknownDesktop) != FALSE
		&& EqualRect(&fittedMinimized, &minimized) != FALSE;
}

bool TestDisplayOptionCursorSyncCodec()
{
	const std::array<remote::RDSDisplayOptionOperation, 19> operations{
		remote::RDSDisplayOptionOperation::RestoreWallpaperDisplayOption,
		remote::RDSDisplayOptionOperation::HideWallpaperDisplayOption,
		remote::RDSDisplayOptionOperation::WallpaperFailedDisplayOption,
		remote::RDSDisplayOptionOperation::QualityFastDisplayOption,
		remote::RDSDisplayOptionOperation::QualityBalancedDisplayOption,
		remote::RDSDisplayOptionOperation::QualityCrispDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorArrowDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorIBeamDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorHandDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorOtherDisplayOption,
		remote::RDSDisplayOptionOperation::ShowHostCursorDisplayOption,
		remote::RDSDisplayOptionOperation::HideHostCursorDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorWaitDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption,
		remote::RDSDisplayOptionOperation::HostCursorCrossDisplayOption
	};
	for (const auto expected : operations)
	{
		std::wstring encoded;
		remote::RDSDisplayOptionOperation decoded =
			remote::RDSDisplayOptionOperation::RestoreWallpaperDisplayOption;
		if (!remote::EncodeDisplayOptionMessage(expected, &encoded)
			|| encoded.empty()
			|| !remote::DecodeDisplayOptionMessage(encoded, &decoded)
			|| decoded != expected)
		{
			return false;
		}
	}
	remote::RDSDisplayOptionOperation invalid =
		remote::RDSDisplayOptionOperation::RestoreWallpaperDisplayOption;
	if (remote::DecodeDisplayOptionMessage(L"1CZ", &invalid)
		|| remote::DecodeDisplayOptionMessage(L"1H2", &invalid)
		|| remote::DecodeDisplayOptionMessage(L"", &invalid))
	{
		return false;
	}
	return true;
}
}

int main()
{
	if (!TestConnectionEvents())
	{
		std::cerr << "Viewer event state tests failed.\n";
		return 1;
	}
	if (!TestDesktopSizeEvents() || !TestFitViewerViewport())
	{
		std::cerr << "Viewer desktop sizing tests failed.\n";
		return 1;
	}
	if (!TestDisplayOptionCursorSyncCodec())
	{
		std::cerr << "Display option cursor sync codec tests failed.\n";
		return 1;
	}
	std::cout << "Viewer event state, desktop sizing, and display option tests passed.\n";
	return 0;
}
