/*
 * File: task_channel_probe.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Verify bidirectional verified file tasks through a live Go Relay.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "remote/file_task_controller.h"
#include "remote/file_transfer.h"
#include "remote/relay_connection.h"

namespace
{
class RDSTaskProbeEndpoint final
	: public remote::IRDSRelayConnectionObserver
	, public remote::IRDSRelayTaskObserver
{
public:
	RDSTaskProbeEndpoint(const std::wstring &role, bool serverSide)
		: m_mutex()
		, m_condition()
		, m_connection(nullptr)
		, m_paired(false)
		, m_failed(false)
		, m_verifiedCount(0)
		, m_sessionId()
		, m_files(role, serverSide)
	{
	}

	virtual ~RDSTaskProbeEndpoint() override
	{
		m_files.stop();
	}

	void attach(remote::RDSRelayConnection *connection)
	{
		m_connection = connection;
		connection->setTaskObserver(this);
	}

	virtual void onRelayEvent(const remote::RDSRelayEvent &event) override
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
		{
			m_sessionId = event.sessionId;
			m_files.initialize(nullptr, m_connection, event.sessionId);
			m_paired = true;
		}
		else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
			m_failed = true;
		m_condition.notify_all();
	}

	virtual void onRelayTaskMessage(
		remote::RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) override
	{
		if (sessionId != m_sessionId)
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_failed = true;
			m_condition.notify_all();
			return;
		}
		std::wstring status;
		const HRESULT result = m_files.handleMessage(
			messageType,
			requestId,
			payload,
			&status);
		std::lock_guard<std::mutex> lock(m_mutex);
		if (FAILED(result))
			m_failed = true;
		if (messageType == remote::RDSRelayMessageType::FileVerifyRelayMessageType
			&& SUCCEEDED(result))
			++m_verifiedCount;
		m_condition.notify_all();
	}

	bool waitForPair()
	{
		std::unique_lock<std::mutex> lock(m_mutex);
		m_condition.wait_for(lock, std::chrono::seconds(10), [this]() {
			return m_paired || m_failed;
		});
		return m_paired && !m_failed;
	}

	bool offerAndWait(const std::wstring &path)
	{
		std::size_t expectedCount = 0;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			expectedCount = m_verifiedCount + 1U;
		}
		std::wstring status;
		if (FAILED(m_files.offerFile(path, &status)))
			return false;
		std::unique_lock<std::mutex> lock(m_mutex);
		m_condition.wait_for(lock, std::chrono::seconds(30), [this, expectedCount]() {
			return m_verifiedCount >= expectedCount || m_failed;
		});
		return m_verifiedCount >= expectedCount && !m_failed;
	}

	void stop()
	{
		m_files.stop();
	}

private:
	RDSTaskProbeEndpoint(const RDSTaskProbeEndpoint &) = delete;
	RDSTaskProbeEndpoint &operator=(const RDSTaskProbeEndpoint &) = delete;

	std::mutex m_mutex;
	std::condition_variable m_condition;
	remote::RDSRelayConnection *m_connection;
	bool m_paired;
	bool m_failed;
	std::size_t m_verifiedCount;
	remote::RDSRelaySessionId m_sessionId;
	remote::RDSFileTaskController m_files;
};

bool WritePattern(const std::wstring &path, std::size_t size, std::uint8_t seed)
{
	HANDLE file = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	std::vector<std::uint8_t> data(size);
	for (std::size_t index = 0; index < data.size(); ++index)
		data[index] = static_cast<std::uint8_t>((seed + index * 17U) & 0xFFU);
	DWORD bytesWritten = 0;
	const bool success = WriteFile(
		file,
		data.data(),
		static_cast<DWORD>(data.size()),
		&bytesWritten,
		nullptr) != FALSE
		&& bytesWritten == data.size();
	CloseHandle(file);
	return success;
}

bool SameHash(const std::wstring &source, const std::wstring &received)
{
	remote::RDSSha256Digest sourceHash = {};
	remote::RDSSha256Digest receivedHash = {};
	std::uint64_t sourceSize = 0;
	std::uint64_t receivedSize = 0;
	return SUCCEEDED(remote::ComputeFileSha256(source, &sourceHash, &sourceSize))
		&& SUCCEEDED(remote::ComputeFileSha256(received, &receivedHash, &receivedSize))
		&& sourceSize == receivedSize
		&& sourceHash == receivedHash;
}

bool ParsePort(const wchar_t *text, std::uint16_t *port)
{
	wchar_t *end = nullptr;
	const unsigned long parsed = std::wcstoul(text, &end, 10);
	if (end == text || *end != L'\0' || parsed == 0 || parsed > 65535)
		return false;
	*port = static_cast<std::uint16_t>(parsed);
	return true;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	if (argumentCount != 5)
	{
		std::wcerr << L"Usage: task_channel_probe <host> <port> <key> <result-directory>\n";
		return 1;
	}
	std::uint16_t port = 0;
	if (!ParsePort(arguments[2], &port))
		return 2;
	const std::wstring resultDirectory(arguments[4]);
	if (!CreateDirectoryW(resultDirectory.c_str(), nullptr)
		&& GetLastError() != ERROR_ALREADY_EXISTS)
		return 3;
	SetEnvironmentVariableW(L"RDS_TASK_AUTO_APPROVE", L"1");
	SetEnvironmentVariableW(L"RDS_TASK_RECEIVE_DIRECTORY", resultDirectory.c_str());
	const std::wstring clientSource = resultDirectory + L"\\client-source.bin";
	const std::wstring serverSource = resultDirectory + L"\\server-source.bin";
	if (!WritePattern(clientSource, 1536U * 1024U, 0x31)
		|| !WritePattern(serverSource, 0, 0))
		return 4;

	RDSTaskProbeEndpoint serverObserver(L"probe-server", true);
	RDSTaskProbeEndpoint clientObserver(L"probe-client", false);
	remote::RDSRelayConnection server(&serverObserver);
	remote::RDSRelayConnection client(&clientObserver);
	serverObserver.attach(&server);
	clientObserver.attach(&client);
	if (server.start(remote::RDSRelayRole::ServerRelayRole, arguments[1], port, arguments[3])
		!= ERROR_SUCCESS)
		return 5;
	Sleep(200);
	if (client.start(remote::RDSRelayRole::ClientRelayRole, arguments[1], port, arguments[3])
		!= ERROR_SUCCESS)
		return 6;
	if (!serverObserver.waitForPair() || !clientObserver.waitForPair())
		return 7;
	const bool clientToServer = clientObserver.offerAndWait(clientSource);
	const bool serverToClient = serverObserver.offerAndWait(serverSource);
	serverObserver.stop();
	clientObserver.stop();
	client.stop();
	server.stop();
	if (!clientToServer || !serverToClient
		|| !SameHash(clientSource, resultDirectory + L"\\received-client-source.bin")
		|| !SameHash(serverSource, resultDirectory + L"\\received-server-source.bin"))
		return 8;
	std::wcout << L"Bidirectional Relay file task probe passed with SHA-256 verification.\n";
	return 0;
}
