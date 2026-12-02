/*
 * File: device_access_probe.cpp
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Exercise authenticated keyboard and mouse control over a local Relay.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <iostream>
#include <string>
#include <vector>

#include "app/client_session_controller.h"
#include "app/server_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/device_access.h"
#include "remote/relay_app_window.h"
#include "remote/scoped_display_dpi.h"

namespace
{
constexpr auto REGISTRATION_TIMEOUT = std::chrono::seconds(12);
constexpr auto STREAMING_TIMEOUT = std::chrono::seconds(30);

template<typename Predicate>
bool WaitFor(Predicate done, std::chrono::seconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (done())
			return true;
		MSG message = {};
		if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			if (message.message != WM_QUIT)
			{
				TranslateMessage(&message);
				DispatchMessageW(&message);
			}
		}
		else
		{
			MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
		}
	}
	return done();
}

struct RDSAccessFixture
{
	~RDSAccessFixture()
	{
		SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		SecureZeroMemory(binding.data(), binding.size() * sizeof(wchar_t));
	}

	bool initialize(bool persistent)
	{
		return remote::LoadLocalDeviceCode(&deviceCode) == ERROR_SUCCESS
			&& remote::GenerateDeviceAccessPassword(persistent, &password) == ERROR_SUCCESS
			&& remote::DeriveDeviceAccessCredentials(deviceCode, password, &token, &binding) == ERROR_SUCCESS;
	}

	std::wstring deviceCode;
	std::wstring password;
	std::wstring token;
	std::wstring binding;
};

struct RDSAccessClient
{
	~RDSAccessClient()
	{
		window.close();
		if (owner != nullptr)
			DestroyWindow(owner);
	}

	bool start(HINSTANCE instance, std::uint16_t port, const RDSAccessFixture &access, bool managedViewer)
	{
		if (managedViewer)
		{
			owner = CreateWindowExW(0, L"STATIC", L"", WS_POPUP,
				0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
			if (owner == nullptr)
				return false;
			window.setOwnerWindow(owner);
		}
		const int configuration = window.configureDeviceAccess(
			L"127.0.0.1", port, access.token, access.binding, access.deviceCode, false);
		const int started = configuration == ERROR_SUCCESS ? window.init(instance, SW_HIDE) : configuration;
		if (started == ERROR_SUCCESS)
			return true;
		std::cerr << "Client startup failed: " << started << '\n';
		return false;
	}

	remote::RDSClientSessionController controller;
	remote::RDSRelayAppWindow window{remote::RDSRelayRole::ClientRelayRole, &controller, false};
	HWND owner = nullptr;
};

bool WaitForAccess(
	RDSAccessClient &client,
	remote::RDSRelayAppWindow &server,
	const std::wstring &expectedClientStatus)
{
	bool serverStreaming = false;
	bool clientStreaming = false;
	bool expectedDecision = false;
	const bool connected = WaitFor([&]() {
		const std::wstring serverStatus = server.status();
		const std::wstring clientStatus = client.window.status();
		serverStreaming = serverStreaming || serverStatus.find(L"[Streaming: KCP/AEAD]") != std::wstring::npos;
		clientStreaming = clientStreaming || clientStatus.find(L"[Streaming: KCP/AEAD]") != std::wstring::npos;
		expectedDecision = expectedDecision || clientStatus == expectedClientStatus;
		return serverStreaming && clientStreaming && expectedDecision;
	}, STREAMING_TIMEOUT);
	if (!connected)
	{
		std::cerr << "Session timed out (server streaming=" << serverStreaming
			<< ", client streaming=" << clientStreaming << ", expected control decision=" << expectedDecision << ").\n";
	}
	return connected;
}

HWND FindPresentationWindow(const wchar_t *caption)
{
	struct RDSWindowMatch
	{
		const wchar_t *caption;
		HWND window = nullptr;
	} match{caption};
	EnumThreadWindows(GetCurrentThreadId(), [](HWND window, LPARAM data) -> BOOL
	{
		auto *candidate = reinterpret_cast<RDSWindowMatch *>(data);
		wchar_t title[80]{};
		if (GetWindowTextW(window, title, static_cast<int>(std::size(title))) > 0
			&& std::wcscmp(title, candidate->caption) == 0)
		{
			candidate->window = window;
			return FALSE;
		}
		return TRUE;
	}, reinterpret_cast<LPARAM>(&match));
	return match.window;
}

bool GetPresentationArea(HWND window, RECT *area)
{
	if (window == nullptr)
		return false;
	const auto previous = SetThreadDpiAwarenessContext(GetWindowDpiAwarenessContext(window));
	const bool sized = GetClientRect(window, area) && area->right >= 4 && area->bottom >= 4;
	if (previous != nullptr)
		SetThreadDpiAwarenessContext(previous);
	return sized;
}

bool MatchesPresentationSurface(HWND overlay, HWND surface)
{
	if (overlay == nullptr || surface == nullptr)
		return false;
	const auto previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	if (previous == nullptr)
		return false;
	RECT overlayBounds{};
	RECT surfaceBounds{};
	const bool aligned = GetWindowRect(overlay, &overlayBounds) && GetWindowRect(surface, &surfaceBounds)
		&& EqualRect(&overlayBounds, &surfaceBounds)
		&& AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(overlay), DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	SetThreadDpiAwarenessContext(previous);
	return aligned;
}

bool HasInk(HWND window, int normalizedY)
{
	RECT area{};
	if (!GetPresentationArea(window, &area))
		return false;
	const HDC canvas = CreateCompatibleDC(nullptr);
	BITMAPINFO format{};
	format.bmiHeader.biSize = sizeof(format.bmiHeader);
	format.bmiHeader.biWidth = 1;
	format.bmiHeader.biHeight = -1;
	format.bmiHeader.biPlanes = 1;
	format.bmiHeader.biBitCount = 32;
	void *pixels = nullptr;
	const HBITMAP bitmap = CreateDIBSection(canvas, &format, DIB_RGB_COLORS, &pixels, nullptr, 0);
	bool drawn = false;
	if (canvas != nullptr && bitmap != nullptr && pixels != nullptr)
	{
		const auto previous = SelectObject(canvas, bitmap);
		const int x = area.right / 2;
		const int y = MulDiv(normalizedY, area.bottom - 1, 65535);
		SetViewportOrgEx(canvas, -x, -y, nullptr);
		SendMessageW(window, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(canvas), PRF_CLIENT);
		const COLORREF value = GetPixel(canvas, x, y);
		drawn = value != CLR_INVALID && GetRValue(value) > 200 && GetGValue(value) < 100;
		SelectObject(canvas, previous);
	}
	DeleteObject(bitmap);
	DeleteDC(canvas);
	return drawn;
}

BOOL CALLBACK AddMonitorBounds(HMONITOR, HDC, LPRECT display, LPARAM parameter)
{
	auto *desktop = reinterpret_cast<RECT *>(parameter);
	UnionRect(desktop, desktop, display);
	return TRUE;
}

bool MatchesSharedDesktop(HWND overlay)
{
	const remote::RDSScopedDisplayDpi displayDpi;
	RECT desktop{};
	RECT bounds{};
	return EnumDisplayMonitors(nullptr, nullptr, &AddMonitorBounds, reinterpret_cast<LPARAM>(&desktop))
		&& !IsRectEmpty(&desktop) && GetWindowRect(overlay, &bounds) && EqualRect(&desktop, &bounds);
}

bool ToolbarFits(HWND viewer)
{
	RECT area{};
	if (!GetClientRect(viewer, &area))
		return false;
	std::vector<RECT> placed;
	for (HWND button = FindWindowExW(viewer, nullptr, L"BUTTON", nullptr); button != nullptr;
		button = FindWindowExW(viewer, button, L"BUTTON", nullptr))
	{
		if (!IsWindowVisible(button))
			continue;
		RECT bounds{};
		GetWindowRect(button, &bounds);
		MapWindowPoints(nullptr, viewer, reinterpret_cast<POINT *>(&bounds), 2);
		if (bounds.left < 0 || bounds.right > area.right || bounds.top < 0 || bounds.bottom > area.bottom)
			return false;
		for (const auto &previous : placed)
		{
			RECT overlap{};
			if (IntersectRect(&overlap, &previous, &bounds))
				return false;
		}
		placed.push_back(bounds);
	}
	return placed.size() >= 5;
}

bool PresentWhiteboard(RDSAccessClient &client)
{
	const auto clear = remote::RDSApplicationAction::ClearWhiteboardApplicationAction;
	const HWND viewer = GetAncestor(client.controller.viewerSurface(), GA_ROOT);
	ShowWindow(viewer, SW_SHOWNOACTIVATE);
	const HWND fullscreen = FindWindowExW(viewer, nullptr, L"BUTTON", L"进入全屏");
	if (fullscreen == nullptr || GetMenu(viewer) == nullptr)
		return false;
	SendMessageW(viewer, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(fullscreen), BN_CLICKED), reinterpret_cast<LPARAM>(fullscreen));
	const HWND whiteboard = FindWindowExW(viewer, nullptr, L"BUTTON", L"白板");
	if (viewer == nullptr || GetMenu(viewer) != nullptr || whiteboard == nullptr
		|| !IsWindowEnabled(whiteboard) || !KillTimer(viewer, 1))
	{
		std::cerr << "The full-screen whiteboard button did not become available.\n";
		return false;
	}
	const WPARAM click = MAKEWPARAM(GetDlgCtrlID(whiteboard), BN_CLICKED);
	SendMessageW(viewer, WM_COMMAND, click, reinterpret_cast<LPARAM>(whiteboard));
	if (!client.controller.isWhiteboardOpening() || IsWindowEnabled(whiteboard)
		|| FindWindowExW(viewer, nullptr, L"BUTTON", L"开启中…") != whiteboard)
	{
		std::cerr << "The whiteboard did not show its pending handshake state.\n";
		return false;
	}
	SendMessageW(viewer, WM_COMMAND, click, reinterpret_cast<LPARAM>(whiteboard));
	if (!WaitFor([&]()
	{
		return client.controller.supportsApplicationAction(clear) && IsWindowEnabled(whiteboard)
			&& FindWindowExW(viewer, nullptr, L"BUTTON", L"结束白板") == whiteboard;
	}, REGISTRATION_TIMEOUT))
	{
		std::cerr << "The whiteboard did not open after a repeat click with the refresh timer disabled.\n";
		return false;
	}
	const HWND pen = FindPresentationWindow(L"Whiteboard pen input");
	const HWND clientMarks = FindPresentationWindow(L"Viewer presentation marks");
	const HWND hostMarks = FindPresentationWindow(L"Shared desktop presentation marks");
	RECT area{};
	if (!GetPresentationArea(pen, &area) || !MatchesPresentationSurface(pen, client.controller.viewerSurface())
		|| !MatchesPresentationSurface(clientMarks, client.controller.viewerSurface()) || !MatchesSharedDesktop(hostMarks))
	{
		std::cerr << "The presentation overlays did not match their physical display bounds.\n";
		return false;
	}
	SendMessageW(pen, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(area.right / 4, area.bottom / 4));
	const bool captured = GetCapture() == pen;
	SendMessageW(pen, WM_LBUTTONUP, 0, MAKELPARAM(area.right * 3 / 4, area.bottom / 4));
	const int normalizedY = MulDiv(area.bottom / 4, 65535, area.bottom - 1);
	const bool clientInk = HasInk(clientMarks, normalizedY);
	const bool hostInk = WaitFor([&]() { return HasInk(hostMarks, normalizedY); }, REGISTRATION_TIMEOUT);
	if (!clientInk || !hostInk)
	{
		std::cerr << "The stroke was not painted on both endpoints (capture=" << captured
			<< ", viewer=" << clientInk << ", host=" << hostInk << ", host overlay=" << IsWindow(hostMarks) << ").\n";
		return false;
	}
	const HWND clearButton = FindWindowExW(viewer, nullptr, L"BUTTON", L"清空白板");
	if (clearButton == nullptr)
		return false;
	SendMessageW(viewer, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(clearButton), BN_CLICKED), reinterpret_cast<LPARAM>(clearButton));
	if (HasInk(clientMarks, normalizedY)
		|| !WaitFor([&]() { return IsWindow(hostMarks) && !HasInk(hostMarks, normalizedY); }, REGISTRATION_TIMEOUT))
	{
		std::cerr << "The clear action did not reach both endpoints.\n";
		return false;
	}
	const HWND exitFullscreen = FindWindowExW(viewer, nullptr, L"BUTTON", L"退出全屏");
	if (exitFullscreen == nullptr)
		return false;
	SendMessageW(viewer, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(exitFullscreen), BN_CLICKED), reinterpret_cast<LPARAM>(exitFullscreen));
	SetWindowPos(viewer, nullptr, 0, 0, 620, 480, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	if (GetMenu(viewer) == nullptr || !ToolbarFits(viewer) || !client.controller.supportsApplicationAction(clear))
	{
		std::cerr << "Leaving full screen closed the whiteboard or failed to restore the window.\n";
		return false;
	}
	if (!WaitFor([&]()
	{
		return MatchesPresentationSurface(pen, client.controller.viewerSurface())
			&& MatchesPresentationSurface(clientMarks, client.controller.viewerSurface());
	}, REGISTRATION_TIMEOUT))
	{
		std::cerr << "The presentation overlays did not follow the viewport in physical pixels.\n";
		return false;
	}
	std::cout << "PASS full-screen whiteboard draws and clears over encrypted RDP and survives entering windowed mode.\n";
	return true;
}

bool RunAccessFixture(HINSTANCE instance, std::uint16_t port, bool persistent, bool whiteboard)
{
	RDSAccessFixture access;
	if (!access.initialize(persistent))
	{
		std::cerr << "Generated fixture credentials could not be initialized.\n";
		return false;
	}
	remote::RDSServerSessionController serverController;
	remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
	const int configuration = server.configureDeviceAccess(
		L"127.0.0.1", port, access.token, access.binding, L"", persistent);
	const int started = configuration == ERROR_SUCCESS ? server.init(instance, SW_HIDE) : configuration;
	if (started != ERROR_SUCCESS)
	{
		std::cerr << "Server startup failed: " << started << '\n';
		return false;
	}
	if (!WaitFor([&]() { return server.isRegistered(); }, REGISTRATION_TIMEOUT))
	{
		std::wcerr << L"Local Server did not register. " << server.status() << L'\n';
		return false;
	}

	const std::wstring granted = L"Keyboard and mouse control granted.";
	RDSAccessClient primary;
	if (!primary.start(instance, port, access, whiteboard) || !WaitForAccess(primary, server, granted))
		return false;
	if (whiteboard)
	{
		std::wstring displayStatus;
		const HRESULT refreshed = serverController.performApplicationAction(
			remote::RDSApplicationAction::RefreshSharedDisplayApplicationAction, L"", &displayStatus);
		if (FAILED(refreshed) || displayStatus.find(L"All displays") == std::wstring::npos)
		{
			std::wcerr << L"Could not refresh the full shared desktop: " << refreshed << L' ' << displayStatus << L'\n';
			return false;
		}
		if (!PresentWhiteboard(primary))
			return false;
	}

	const auto holdUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	const std::wstring revoked = L"Server revoked control; this Client remains view-only.";
	if (!WaitFor([&]() {
		return primary.window.status() == revoked || std::chrono::steady_clock::now() >= holdUntil;
	}, std::chrono::seconds(4)) || primary.window.status() == revoked)
	{
		std::cerr << "Managed control expired while the session was live.\n";
		return false;
	}

	if (persistent)
	{
		RDSAccessClient competing;
		if (!competing.start(instance, port, access, false)
			|| !WaitForAccess(competing, server, L"Control request denied; another controller may be active."))
			return false;
		if (whiteboard && competing.controller.supportsApplicationAction(remote::RDSApplicationAction::ToggleWhiteboardApplicationAction))
			return false;
		std::cout << "PASS concurrent viewer receives view-only access while control is occupied\n";
	}

	if (!server.canRevokeControl())
	{
		std::cerr << "The owner could not revoke an active controller from the main application.\n";
		return false;
	}
	server.revokeControl();
	if (server.canRevokeControl() || !WaitFor([&]() { return primary.window.status() == revoked; }, REGISTRATION_TIMEOUT))
	{
		std::cerr << "Local owner could not revoke managed control.\n";
		return false;
	}
	if (whiteboard && !WaitFor([&]()
	{
		const HWND viewer = GetAncestor(primary.controller.viewerSurface(), GA_ROOT);
		const HWND button = FindWindowExW(viewer, nullptr, L"BUTTON", L"白板");
		return viewer != nullptr && button != nullptr && !IsWindowEnabled(button)
			&& FindPresentationWindow(L"Shared desktop presentation marks") == nullptr
			&& FindPresentationWindow(L"Whiteboard pen input") == nullptr;
	}, REGISTRATION_TIMEOUT))
	{
		std::cerr << "Revoking control left the presentation open.\n";
		return false;
	}
	primary.window.close();
	std::cout << "PASS " << (persistent ? "long-term" : "temporary")
		<< " device access: KCP/AEAD streaming, automatic control, no lease expiry, explicit revocation\n";

	if (!persistent)
		return true;
	RDSAccessClient reconnected;
	if (!reconnected.start(instance, port, access, whiteboard) || !WaitForAccess(reconnected, server, granted))
		return false;
	std::cout << "PASS reconnect with the same long-term device credentials and Server registration\n";
	if (whiteboard)
	{
		const HWND viewer = GetAncestor(reconnected.controller.viewerSurface(), GA_ROOT);
		if (viewer == nullptr || GetMenu(viewer) == nullptr)
			return false;
		ShowWindow(viewer, SW_SHOWNOACTIVATE);
		const HWND release = FindWindowExW(viewer, nullptr, L"BUTTON", L"释放控制");
		const HWND button = FindWindowExW(viewer, nullptr, L"BUTTON", L"白板");
		if (release == nullptr || button == nullptr || !IsWindowVisible(release) || !IsWindowEnabled(button)
			|| !KillTimer(viewer, 1))
		{
			std::cerr << "The reconnected viewer did not expose its windowed controls.\n";
			return false;
		}
		SendMessageW(viewer, WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(release), BN_CLICKED), reinterpret_cast<LPARAM>(release));
		if (IsWindowEnabled(button) || !WaitFor([&]() { return !server.canRevokeControl(); }, REGISTRATION_TIMEOUT))
		{
			std::cerr << "Releasing control did not disable the idle whiteboard button immediately.\n";
			return false;
		}
		std::cout << "PASS releasing control disables the idle whiteboard button without the UI timer.\n";
	}
	return true;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	std::size_t consumed = 0;
	unsigned long portValue = 0;
	const bool whiteboard = argumentCount == 3 && std::wcscmp(arguments[2], L"--whiteboard") == 0;
	if (argumentCount == 2 || whiteboard)
	{
		const std::wstring portText(arguments[1]);
		if (portText.size() <= 5 && portText.find_first_not_of(L"0123456789") == std::wstring::npos
			&& !portText.empty())
		{
			portValue = std::stoul(portText, &consumed);
		}
	}
	if (consumed == 0 || portValue == 0 || portValue > UINT16_MAX)
	{
		std::cerr << "Usage: device_access_probe <loopback-control-port> [--whiteboard]\n";
		return 2;
	}
	const auto port = static_cast<std::uint16_t>(portValue);
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
	{
		std::cerr << "COM STA initialization failed: " << apartment.result() << '\n';
		return 1;
	}

	if (!SetEnvironmentVariableW(L"RDS_CONTROL_LEASE_SECONDS", L"1"))
	{
		std::cerr << "Could not set a one-second lease for the probe.\n";
		return 1;
	}
	return RunAccessFixture(instance, port, false, whiteboard)
		&& RunAccessFixture(instance, port, true, whiteboard) ? 0 : 1;
}
