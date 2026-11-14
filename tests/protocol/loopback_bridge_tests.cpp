/*
 * File: loopback_bridge_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Verify bounded loopback delivery, foreign-process rejection and prompt shutdown.
 * SPDX-License-Identifier: MIT
 */

#include "remote/loopback_bridge.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "remote/rdp_transport_stream.h"

namespace
{
SOCKET ConnectClient(std::uint16_t port)
{
	const SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	SOCKADDR_IN address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(port);
	if (::connect(client, reinterpret_cast<const SOCKADDR *>(&address), sizeof(address)) != 0)
	{
		closesocket(client);
		return INVALID_SOCKET;
	}
	const DWORD timeout = 3000;
	setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
	return client;
}

bool ForeignConnection(std::uint16_t port)
{
	std::array<wchar_t, 32768> path = {};
	if (GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())) == 0)
		return false;
	std::wstring command = L"\"" + std::wstring(path.data()) + L"\" --foreign-client " + std::to_wstring(port);
	STARTUPINFOW startup = {};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process = {};
	if (!CreateProcessW(path.data(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
		nullptr, nullptr, &startup, &process))
	{
		return false;
	}
	const DWORD waited = WaitForSingleObject(process.hProcess, 5000);
	DWORD exitCode = 1;
	GetExitCodeProcess(process.hProcess, &exitCode);
	if (waited != WAIT_OBJECT_0)
		TerminateProcess(process.hProcess, 1);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return waited == WAIT_OBJECT_0 && exitCode == 0;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	WSADATA data = {};
	if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
		return 1;
	if (argumentCount == 3 && std::wstring(arguments[1]) == L"--foreign-client")
	{
		const auto port = static_cast<std::uint16_t>(std::wcstoul(arguments[2], nullptr, 10));
		const SOCKET socketValue = ConnectClient(port);
		if (socketValue == INVALID_SOCKET)
			return 2;
		char received = 0;
		const int count = recv(socketValue, &received, 1, 0);
		closesocket(socketValue);
		WSACleanup();
		return count <= 0 ? 0 : 3;
	}
	remote::RDSLoopbackBridge bridge;
	auto stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(nullptr, remote::RDSRelaySessionId());
	if (!stream || FAILED(bridge.listen(stream.Get())) || bridge.port() == 0 || !ForeignConnection(bridge.port()))
		return 4;
	const SOCKET socketValue = ConnectClient(bridge.port());
	if (socketValue == INVALID_SOCKET)
		return 5;
	std::vector<std::uint8_t> expected(150U * 1024U);
	for (std::size_t index = 0; index < expected.size(); ++index)
		expected[index] = static_cast<std::uint8_t>(index * 17U);
	stream->onRelayData(expected);
	std::vector<std::uint8_t> received;
	std::array<std::uint8_t, 4096> buffer = {};
	while (received.size() < expected.size())
	{
		const int count = recv(socketValue, reinterpret_cast<char *>(buffer.data()), static_cast<int>(buffer.size()), 0);
		if (count <= 0)
			break;
		received.insert(received.end(), buffer.begin(), buffer.begin() + count);
	}
	const auto stopped = std::chrono::steady_clock::now();
	bridge.stop();
	bridge.stop();
	closesocket(socketValue);
	WSACleanup();
	if (received != expected || std::chrono::steady_clock::now() - stopped > std::chrono::seconds(1))
		return 6;
	std::cout << "Loopback bridge delivery/process ownership/shutdown tests passed.\n";
	return 0;
}
