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
#include <iostream>
#include <string>

#include "app/client_session_controller.h"
#include "app/server_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/device_access.h"
#include "remote/relay_app_window.h"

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
	bool start(HINSTANCE instance, std::uint16_t port, const RDSAccessFixture &access)
	{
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

bool RunAccessFixture(HINSTANCE instance, std::uint16_t port, bool persistent)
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
		std::cerr << "Local Server did not register.\n";
		return false;
	}

	const std::wstring granted = L"Keyboard and mouse control granted.";
	RDSAccessClient primary;
	if (!primary.start(instance, port, access) || !WaitForAccess(primary, server, granted))
		return false;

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
		if (!competing.start(instance, port, access)
			|| !WaitForAccess(competing, server, L"Control request denied; another controller may be active."))
			return false;
		std::cout << "PASS concurrent viewer receives view-only access while control is occupied\n";
	}

	std::wstring status;
	std::wstring buttonLabel;
	if (FAILED(serverController.toggleControl(&status, &buttonLabel))
		|| !WaitFor([&]() { return primary.window.status() == revoked; }, REGISTRATION_TIMEOUT))
	{
		std::cerr << "Local owner could not revoke managed control.\n";
		return false;
	}
	primary.window.close();
	std::cout << "PASS " << (persistent ? "long-term" : "temporary")
		<< " device access: KCP/AEAD streaming, automatic control, no lease expiry, explicit revocation\n";

	if (!persistent)
		return true;
	RDSAccessClient reconnected;
	if (!reconnected.start(instance, port, access) || !WaitForAccess(reconnected, server, granted))
		return false;
	std::cout << "PASS reconnect with the same long-term device credentials and Server registration\n";
	return true;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	std::size_t consumed = 0;
	unsigned long portValue = 0;
	if (argumentCount == 2)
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
		std::cerr << "Usage: device_access_probe <loopback-control-port>\n";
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
	return RunAccessFixture(instance, port, false) && RunAccessFixture(instance, port, true) ? 0 : 1;
}
