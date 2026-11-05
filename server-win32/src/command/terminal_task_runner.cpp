/*
 * File: terminal_task_runner.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Run an approved interactive cmd.exe with streamed I/O and process-tree cleanup.
 * SPDX-License-Identifier: MIT
 */

#include "command/terminal_task_runner.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace
{
constexpr std::size_t MAXIMUM_TERMINAL_OUTPUT_BYTES = 16U * 1024U * 1024U;
constexpr DWORD PROCESS_POLL_MILLISECONDS = 20;

class RDSScopedHandle
{
public:
	explicit RDSScopedHandle(HANDLE handle = nullptr)
		: m_handle(handle)
	{
	}

	~RDSScopedHandle()
	{
		reset();
	}

	HANDLE get() const
	{
		return m_handle;
	}

	HANDLE release()
	{
		const HANDLE handle = m_handle;
		m_handle = nullptr;
		return handle;
	}

	void reset(HANDLE handle = nullptr)
	{
		if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
			CloseHandle(m_handle);
		m_handle = handle;
	}

private:
	RDSScopedHandle(const RDSScopedHandle &) = delete;
	RDSScopedHandle &operator=(const RDSScopedHandle &) = delete;

	HANDLE m_handle;
};

HRESULT DrainTerminalOutput(
	HANDLE pipe,
	std::size_t *totalOutput,
	const remote::RDSTerminalTaskRunner::OutputCallback &callback)
{
	while (true)
	{
		DWORD available = 0;
		if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
		{
			const DWORD error = GetLastError();
			return error == ERROR_BROKEN_PIPE ? S_FALSE : HRESULT_FROM_WIN32(error);
		}
		if (available == 0)
			return S_OK;
		if (*totalOutput >= MAXIMUM_TERMINAL_OUTPUT_BYTES)
			return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		std::array<std::uint8_t, 4096> buffer = {};
		const DWORD requested = static_cast<DWORD>((std::min<std::size_t>)(
			buffer.size(),
			(std::min<std::size_t>)(
				available,
				MAXIMUM_TERMINAL_OUTPUT_BYTES - *totalOutput)));
		DWORD bytesRead = 0;
		if (!ReadFile(pipe, buffer.data(), requested, &bytesRead, nullptr))
		{
			const DWORD error = GetLastError();
			return error == ERROR_BROKEN_PIPE ? S_FALSE : HRESULT_FROM_WIN32(error);
		}
		std::vector<std::uint8_t> output(buffer.begin(), buffer.begin() + bytesRead);
		*totalOutput += bytesRead;
		if (!callback(output))
			return E_ABORT;
	}
}
}

namespace remote
{
RDSTerminalTaskRunner::RDSTerminalTaskRunner()
	: m_inputMutex()
	, m_inputPipe(nullptr)
{
}

RDSTerminalTaskRunner::~RDSTerminalTaskRunner()
{
	std::lock_guard<std::mutex> lock(m_inputMutex);
	if (m_inputPipe != nullptr)
		CloseHandle(m_inputPipe);
	m_inputPipe = nullptr;
}

HRESULT RDSTerminalTaskRunner::run(
	std::uint32_t timeoutSeconds,
	const std::atomic<bool> *cancelRequested,
	const OutputCallback &outputCallback,
	RDSCommandResult *result)
{
	if (timeoutSeconds == 0 || timeoutSeconds > TASK_MAXIMUM_TERMINAL_TIMEOUT_SECONDS
		|| cancelRequested == nullptr || !outputCallback || result == nullptr)
		return E_INVALIDARG;
	*result = RDSCommandResult();

	SECURITY_ATTRIBUTES security = {};
	security.nLength = sizeof(security);
	security.bInheritHandle = TRUE;
	HANDLE outputReadValue = nullptr;
	HANDLE outputWriteValue = nullptr;
	if (!CreatePipe(&outputReadValue, &outputWriteValue, &security, 0))
		return HRESULT_FROM_WIN32(GetLastError());
	RDSScopedHandle outputRead(outputReadValue);
	RDSScopedHandle outputWrite(outputWriteValue);
	if (!SetHandleInformation(outputRead.get(), HANDLE_FLAG_INHERIT, 0))
		return HRESULT_FROM_WIN32(GetLastError());

	HANDLE inputReadValue = nullptr;
	HANDLE inputWriteValue = nullptr;
	if (!CreatePipe(&inputReadValue, &inputWriteValue, &security, 0))
		return HRESULT_FROM_WIN32(GetLastError());
	RDSScopedHandle inputRead(inputReadValue);
	RDSScopedHandle inputWrite(inputWriteValue);
	if (!SetHandleInformation(inputWrite.get(), HANDLE_FLAG_INHERIT, 0))
		return HRESULT_FROM_WIN32(GetLastError());

	std::wstring commandLine = L"cmd.exe /D /Q";
	std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
	mutableCommand.push_back(L'\0');
	STARTUPINFOW startup = {};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdInput = inputRead.get();
	startup.hStdOutput = outputWrite.get();
	startup.hStdError = outputWrite.get();
	PROCESS_INFORMATION process = {};
	RDSScopedHandle job(CreateJobObjectW(nullptr, nullptr));
	if (job.get() == nullptr)
		return HRESULT_FROM_WIN32(GetLastError());
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(
		job.get(),
		JobObjectExtendedLimitInformation,
		&limits,
		sizeof(limits)))
		return HRESULT_FROM_WIN32(GetLastError());
	if (!CreateProcessW(
		nullptr,
		mutableCommand.data(),
		nullptr,
		nullptr,
		TRUE,
		CREATE_NO_WINDOW | CREATE_SUSPENDED,
		nullptr,
		nullptr,
		&startup,
		&process))
		return HRESULT_FROM_WIN32(GetLastError());
	RDSScopedHandle processHandle(process.hProcess);
	RDSScopedHandle threadHandle(process.hThread);
	if (!AssignProcessToJobObject(job.get(), processHandle.get()))
	{
		const DWORD error = GetLastError();
		TerminateProcess(processHandle.get(), error);
		return HRESULT_FROM_WIN32(error);
	}
	if (ResumeThread(threadHandle.get()) == static_cast<DWORD>(-1))
	{
		const DWORD error = GetLastError();
		TerminateJobObject(job.get(), error);
		return HRESULT_FROM_WIN32(error);
	}
	inputRead.reset();
	outputWrite.reset();
	{
		std::lock_guard<std::mutex> lock(m_inputMutex);
		m_inputPipe = inputWrite.release();
	}

	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::seconds(timeoutSeconds);
	std::size_t totalOutput = 0;
	bool timedOut = false;
	bool cancelled = false;
	HRESULT drainResult = S_OK;
	while (WaitForSingleObject(processHandle.get(), 0) == WAIT_TIMEOUT)
	{
		drainResult = DrainTerminalOutput(outputRead.get(), &totalOutput, outputCallback);
		if (FAILED(drainResult))
		{
			TerminateJobObject(job.get(), ERROR_BUFFER_OVERFLOW);
			break;
		}
		if (cancelRequested->load())
		{
			cancelled = true;
			TerminateJobObject(job.get(), ERROR_CANCELLED);
			break;
		}
		if (std::chrono::steady_clock::now() >= deadline)
		{
			timedOut = true;
			TerminateJobObject(job.get(), WAIT_TIMEOUT);
			break;
		}
		Sleep(PROCESS_POLL_MILLISECONDS);
	}
	WaitForSingleObject(processHandle.get(), 5000);
	DrainTerminalOutput(outputRead.get(), &totalOutput, outputCallback);
	{
		std::lock_guard<std::mutex> lock(m_inputMutex);
		if (m_inputPipe != nullptr)
			CloseHandle(m_inputPipe);
		m_inputPipe = nullptr;
	}

	DWORD exitCode = static_cast<DWORD>(-1);
	if (!GetExitCodeProcess(processHandle.get(), &exitCode))
		return HRESULT_FROM_WIN32(GetLastError());
	result->exitCode = static_cast<std::int32_t>(exitCode);
	if (cancelled)
		result->status = RDSCommandCompletionStatus::CancelledCommandCompletionStatus;
	else if (timedOut)
		result->status = RDSCommandCompletionStatus::TimedOutCommandCompletionStatus;
	else if (FAILED(drainResult))
		result->status = RDSCommandCompletionStatus::FailedCommandCompletionStatus;
	else
		result->status = RDSCommandCompletionStatus::CompletedCommandCompletionStatus;
	return FAILED(drainResult) ? drainResult : S_OK;
}

HRESULT RDSTerminalTaskRunner::writeInput(const std::wstring &input)
{
	if (input.empty() || input.size() > TASK_MAXIMUM_TEXT_BYTES
		|| input.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return E_INVALIDARG;
	const int size = WideCharToMultiByte(
		CP_OEMCP,
		0,
		input.data(),
		static_cast<int>(input.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (size <= 0)
		return HRESULT_FROM_WIN32(GetLastError());
	std::vector<char> bytes(static_cast<std::size_t>(size));
	if (WideCharToMultiByte(
		CP_OEMCP,
		0,
		input.data(),
		static_cast<int>(input.size()),
		bytes.data(),
		size,
		nullptr,
		nullptr) != size)
		return HRESULT_FROM_WIN32(GetLastError());

	std::lock_guard<std::mutex> lock(m_inputMutex);
	if (m_inputPipe == nullptr)
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	std::size_t offset = 0;
	while (offset < bytes.size())
	{
		DWORD written = 0;
		if (!WriteFile(
			m_inputPipe,
			bytes.data() + offset,
			static_cast<DWORD>(bytes.size() - offset),
			&written,
			nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
		if (written == 0)
			return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
		offset += written;
	}
	return S_OK;
}
}
