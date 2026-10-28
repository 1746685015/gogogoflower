/*
 * File: relay_connection_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify a C++ endpoint can register or pair through the Go Relay.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>

#include "remote/relay_connection.h"

namespace
{
class RDSRelayProbeObserver : public remote::IRDSRelayConnectionObserver
{
public:
	RDSRelayProbeObserver();
	virtual ~RDSRelayProbeObserver() override;

	virtual void onRelayEvent(const remote::RDSRelayEvent &event) override;
	bool waitForPair(std::chrono::seconds timeout);

private:
	RDSRelayProbeObserver(const RDSRelayProbeObserver &) = delete;
	RDSRelayProbeObserver &operator=(const RDSRelayProbeObserver &) = delete;

	std::mutex m_mutex;
	std::condition_variable m_condition;
	bool m_paired;
	bool m_failed;
};

RDSRelayProbeObserver::RDSRelayProbeObserver()
	: m_mutex()
	, m_condition()
	, m_paired(false)
	, m_failed(false)
{
}

RDSRelayProbeObserver::~RDSRelayProbeObserver() = default;

void RDSRelayProbeObserver::onRelayEvent(const remote::RDSRelayEvent &event)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
		m_paired = true;
	else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
		m_failed = true;
	else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType && !m_paired)
		m_failed = true;
	m_condition.notify_all();
}

bool RDSRelayProbeObserver::waitForPair(std::chrono::seconds timeout)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	m_condition.wait_for(lock, timeout, [this]() {
		return m_paired || m_failed;
	});
	return m_paired;
}

bool ParsePort(const wchar_t *text, std::uint16_t *port)
{
	if (text == nullptr || port == nullptr)
		return false;

	wchar_t *end = nullptr;
	const unsigned long parsedPort = std::wcstoul(text, &end, 10);
	if (end == text || *end != L'\0' || parsedPort == 0 || parsedPort > 65535)
		return false;
	*port = static_cast<std::uint16_t>(parsedPort);
	return true;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	if (argumentCount != 5)
	{
		std::wcerr << L"Usage: relay_connection_probe <server|client> <host> <port> <test-key>\n";
		return 1;
	}

	remote::RDSRelayRole role;
	const std::wstring roleText(arguments[1]);
	if (roleText == L"server")
		role = remote::RDSRelayRole::ServerRelayRole;
	else if (roleText == L"client")
		role = remote::RDSRelayRole::ClientRelayRole;
	else
		return 2;

	std::uint16_t port = 0;
	if (!ParsePort(arguments[3], &port))
		return 3;

	RDSRelayProbeObserver observer;
	remote::RDSRelayConnection connection(&observer);
	const int result = connection.start(role, arguments[2], port, arguments[4]);
	if (result != ERROR_SUCCESS)
		return 4;

	const bool paired = observer.waitForPair(std::chrono::seconds(10));
	connection.stop();
	if (!paired)
	{
		std::wcerr << L"Relay pairing probe failed.\n";
		return 5;
	}

	std::wcout << L"Relay pairing probe passed.\n";
	return 0;
}
