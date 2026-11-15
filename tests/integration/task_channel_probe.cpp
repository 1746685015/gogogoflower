/*
 * File: task_channel_probe.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Verify bidirectional verified file tasks through a live Go Relay.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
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
		, m_filesMutex()
		, m_condition()
		, m_connection(nullptr)
		, m_paired(false)
		, m_failed(false)
		, m_verifiedCount(0)
		, m_sessionId()
		, m_files(role, serverSide)
		, m_slowReceiverMilliseconds(0)
	{
		wchar_t delay[16] = {};
		if (serverSide && GetEnvironmentVariableW(L"RDS_TEST_SLOW_RECEIVER_MS", delay, 16) != 0)
			m_slowReceiverMilliseconds = (std::min)(1000UL, std::wcstoul(delay, nullptr, 10));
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
			std::lock_guard<std::mutex> fileLock(m_filesMutex);
			m_files.initialize(nullptr, m_connection, event.sessionId);
			m_paired = true;
		}
		else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType
			|| event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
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
		HRESULT result = S_OK;
		if (messageType == remote::RDSRelayMessageType::FileChunkRelayMessageType && m_slowReceiverMilliseconds != 0)
			Sleep(m_slowReceiverMilliseconds);
		{
			std::lock_guard<std::mutex> fileLock(m_filesMutex);
			result = m_files.handleMessage(messageType, requestId, payload, &status);
		}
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

	bool offerAndWait(const std::wstring &path, std::chrono::seconds timeout)
	{
		std::size_t expectedCount = 0;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			expectedCount = m_verifiedCount + 1U;
		}
		std::wstring status;
		{
			// Match the application's serialized UI calls while this probe receives on a worker.
			std::lock_guard<std::mutex> fileLock(m_filesMutex);
			if (FAILED(m_files.offerFile(path, &status)))
				return false;
		}
		return waitForTransfer(expectedCount, timeout);
	}

	bool cancelPreparation(const std::wstring &path)
	{
		std::lock_guard<std::mutex> fileLock(m_filesMutex);
		std::wstring status;
		const auto started = std::chrono::steady_clock::now();
		return SUCCEEDED(m_files.offerFile(path, &status)) && SUCCEEDED(m_files.cancel(&status))
			&& SUCCEEDED(m_files.cancel(&status))
			&& std::chrono::steady_clock::now() - started < std::chrono::seconds(2);
	}

	bool backupAndWait(const std::wstring &source, const std::wstring &archive)
	{
		std::size_t expectedCount = 0;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			expectedCount = m_verifiedCount + 1;
		}
		std::wstring status;
		{
			std::lock_guard<std::mutex> fileLock(m_filesMutex);
			if (FAILED(m_files.offerBackup(source, archive, &status)))
				return false;
		}
		return waitForTransfer(expectedCount, std::chrono::seconds(30));
	}

	void stop()
	{
		std::lock_guard<std::mutex> fileLock(m_filesMutex);
		m_files.stop();
	}

private:
	bool waitForTransfer(std::size_t expectedCount, std::chrono::seconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			{
				std::wstring status;
				std::lock_guard<std::mutex> fileLock(m_filesMutex);
				if (m_files.pendingWriteBytes() > 512U * 1024U)
					return false;
				if (FAILED(m_files.pollPreparation(&status)))
					return false;
			}
			std::unique_lock<std::mutex> lock(m_mutex);
			if (m_failed || m_verifiedCount >= expectedCount)
				return !m_failed;
			m_condition.wait_for(lock, std::chrono::milliseconds(50));
		}
		return false;
	}

	RDSTaskProbeEndpoint(const RDSTaskProbeEndpoint &) = delete;
	RDSTaskProbeEndpoint &operator=(const RDSTaskProbeEndpoint &) = delete;

	std::mutex m_mutex;
	std::mutex m_filesMutex;
	std::condition_variable m_condition;
	remote::RDSRelayConnection *m_connection;
	bool m_paired;
	bool m_failed;
	std::size_t m_verifiedCount;
	remote::RDSRelaySessionId m_sessionId;
	remote::RDSFileTaskController m_files;
	unsigned long m_slowReceiverMilliseconds;
};

bool WritePattern(const std::wstring &path, std::uint64_t size, std::uint8_t seed)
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
	std::array<std::uint8_t, 64U * 1024U> data = {};
	for (std::size_t index = 0; index < data.size(); ++index)
		data[index] = static_cast<std::uint8_t>((seed + index * 17U) & 0xFFU);
	bool success = true;
	std::uint64_t remaining = size;
	while (remaining != 0)
	{
		const DWORD requested = static_cast<DWORD>((std::min)(remaining, static_cast<std::uint64_t>(data.size())));
		DWORD bytesWritten = 0;
		if (!WriteFile(file, data.data(), requested, &bytesWritten, nullptr) || bytesWritten != requested)
		{
			success = false;
			break;
		}
		remaining -= bytesWritten;
	}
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

bool ParsePositiveNumber(const wchar_t *text, std::uint16_t maximum, std::uint16_t *value)
{
	wchar_t *end = nullptr;
	const unsigned long parsed = std::wcstoul(text, &end, 10);
	if (end == text || *end != L'\0' || parsed == 0 || parsed > maximum)
		return false;
	*value = static_cast<std::uint16_t>(parsed);
	return true;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	if (argumentCount != 5 && argumentCount != 6)
	{
		std::wcerr << L"Usage: task_channel_probe <host> <port> <key> <result-directory> [payload-MiB]\n";
		return 1;
	}
	std::uint16_t port = 0;
	if (!ParsePositiveNumber(arguments[2], 65535, &port))
		return 2;
	std::uint64_t payloadBytes = 1536U * 1024U;
	if (argumentCount == 6)
	{
		std::uint16_t payloadMiB = 0;
		if (!ParsePositiveNumber(arguments[5], 1024, &payloadMiB))
			return 2;
		payloadBytes = static_cast<std::uint64_t>(payloadMiB) * 1024U * 1024U;
	}
	const std::wstring resultDirectory(arguments[4]);
	if (!CreateDirectoryW(resultDirectory.c_str(), nullptr)
		&& GetLastError() != ERROR_ALREADY_EXISTS)
		return 3;
	SetEnvironmentVariableW(L"RDS_TASK_AUTO_APPROVE", L"1");
	SetEnvironmentVariableW(L"RDS_TASK_RECEIVE_DIRECTORY", resultDirectory.c_str());
	const std::filesystem::path resultPath(resultDirectory);
	const std::wstring clientSource = (resultPath / L"client-source.bin").wstring();
	const std::wstring serverSource = (resultPath / L"server-source.bin").wstring();
	if (!WritePattern(clientSource, payloadBytes, 0x31)
		|| !WritePattern(serverSource, argumentCount == 6 ? payloadBytes : 0, 0x64))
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
	if (!clientObserver.cancelPreparation(clientSource))
		return 9;
	const auto started = std::chrono::steady_clock::now();
	const auto timeout = std::chrono::seconds(argumentCount == 6 ? 600 : 30);
	std::wcout << L"Transferring Client file, bytes=" << payloadBytes << std::endl;
	const bool clientToServer = clientObserver.offerAndWait(clientSource, timeout);
	std::wcout << L"Client-to-Server verified=" << clientToServer << std::endl;
	const bool serverToClient = serverObserver.offerAndWait(serverSource, timeout);
	const auto backupScope = resultPath / L"backup-scope";
	std::filesystem::create_directory(backupScope);
	const auto backupPath = resultPath / L"selected-backup.rdsbackup";
	const bool backupVerified = WritePattern((backupScope / L"selected.txt").wstring(), 12345, 0x51)
		&& clientObserver.backupAndWait(backupScope.wstring(), backupPath.wstring())
		&& SameHash(backupPath.wstring(), (resultPath / L"received-selected-backup.rdsbackup").wstring());
	remote::RDSBackupSummary backupSummary;
	const bool inspected = backupVerified && SUCCEEDED(remote::InspectBackupArchive(
		(resultPath / L"received-selected-backup.rdsbackup").wstring(), &backupSummary))
		&& backupSummary.fileCount == 1 && backupSummary.contentBytes == 12345;
	std::wcout << L"Server-to-Client verified=" << serverToClient << L", backup verified=" << inspected << std::endl;
	serverObserver.stop();
	clientObserver.stop();
	client.stop();
	server.stop();
	if (!clientToServer || !serverToClient || !inspected
		|| !SameHash(clientSource, (resultPath / L"received-client-source.bin").wstring())
		|| !SameHash(serverSource, (resultPath / L"received-server-source.bin").wstring()))
		return 8;
	PROCESS_MEMORY_COUNTERS memory = {};
	if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
		std::wcout << L"Peak working set KiB=" << memory.PeakWorkingSetSize / 1024U << L"\n";
	std::wcout << L"Transfer and independent hash verification elapsed_ms="
		<< std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
		<< L"\n";
	std::wcout << L"Bidirectional Relay file task probe passed with SHA-256 verification.\n";
	std::wcout << L"Background backup scan, archive, upload and content verification passed.\n";
	return 0;
}
