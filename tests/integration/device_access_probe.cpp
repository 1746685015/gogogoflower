/*
 * File: device_access_probe.cpp
 * Created by: Codex
 * Created on: 2026-11-24
 * Purpose: Exercise device-code authentication and unattended control over a local Relay.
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

	std::wstring deviceCode;
	std::wstring password;
	std::wstring token;
	std::wstring binding;
};

bool StartClient(
	HINSTANCE instance,
	std::uint16_t port,
	const RDSAccessFixture &access,
	remote::RDSRelayAppWindow &server)
{
	remote::RDSClientSessionController controller;
	remote::RDSRelayAppWindow window(remote::RDSRelayRole::ClientRelayRole, &controller, false);
	const int configuration = window.configureDeviceAccess(
		L"127.0.0.1", port, access.token, access.binding, access.deviceCode, false, false);
	if (configuration != ERROR_SUCCESS)
	{
		std::cerr << "Client device access setup failed: " << configuration << '\n';
		return false;
	}
	const int started = window.init(instance, SW_HIDE);
	if (started != ERROR_SUCCESS)
	{
		std::cerr << "Client startup failed: " << started << '\n';
		return false;
	}

	bool serverStreaming = false;
	bool clientStreaming = false;
	bool controlGranted = false;
	const bool connected = WaitFor([&]() {
		const std::wstring serverStatus = server.status();
		const std::wstring clientStatus = window.status();
		serverStreaming = serverStreaming || serverStatus.find(L"[Streaming: KCP/AEAD]") != std::wstring::npos;
		clientStreaming = clientStreaming || clientStatus.find(L"[Streaming: KCP/AEAD]") != std::wstring::npos;
		controlGranted = controlGranted || clientStatus == L"Control request approved; this Client is interactive.";
		return serverStreaming && clientStreaming && controlGranted;
	}, STREAMING_TIMEOUT);
	window.close();
	if (!connected)
	{
		std::cerr << "Session timed out (server streaming=" << serverStreaming
			<< ", client streaming=" << clientStreaming << ", control approved=" << controlGranted << ").\n";
	}
	return connected;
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

	RDSAccessFixture access;
	if (remote::LoadLocalDeviceCode(&access.deviceCode) != ERROR_SUCCESS
		|| remote::GenerateDeviceAccessPassword(true, &access.password) != ERROR_SUCCESS
		|| remote::DeriveDeviceAccessCredentials(access.deviceCode, access.password, &access.token, &access.binding)
			!= ERROR_SUCCESS)
	{
		std::cerr << "Generated fixture credentials could not be initialized.\n";
		return 1;
	}
	remote::RDSServerSessionController serverController;
	remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
	const int configuration = server.configureDeviceAccess(L"127.0.0.1", port, access.token, access.binding, L"", true, true);
	const int started = configuration == ERROR_SUCCESS ? server.init(instance, SW_HIDE) : configuration;
	if (started != ERROR_SUCCESS)
	{
		std::cerr << "Server startup failed: " << started << '\n';
		return 1;
	}
	if (!WaitFor([&]() { return server.isRegistered(); }, REGISTRATION_TIMEOUT))
	{
		std::cerr << "Local Server did not register.\n";
		return 1;
	}
	if (!StartClient(instance, port, access, server))
		return 1;
	std::cout << "PASS initial device-code session: both endpoints streaming via KCP/AEAD, control granted\n";
	if (!StartClient(instance, port, access, server))
		return 1;
	std::cout << "PASS reconnect with the same device credentials and Server registration\n";
	return 0;
}
