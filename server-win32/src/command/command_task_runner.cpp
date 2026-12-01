/*
 * File: command_task_runner.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Execute an approved command in a bounded child process and capture output.
 * SPDX-License-Identifier: MIT
 */

#include "command/command_task_runner.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace
{
constexpr std::size_t MAXIMUM_CAPTURED_OUTPUT_BYTES = 1024U * 1024U;
constexpr std::size_t MAXIMUM_DRAIN_CHUNKS_PER_TICK = 16U;
constexpr DWORD PROCESS_POLL_MILLISECONDS = 20;

std::wstring SystemCmdExecutablePath()
{
	std::array<wchar_t, MAX_PATH> systemDirectory = {};
	const UINT length = GetSystemDirectoryW(
		systemDirectory.data(),
		static_cast<UINT>(systemDirectory.size()));
	if (length == 0 || length >= systemDirectory.size())
		return std::wstring();
	std::wstring path(systemDirectory.data(), length);
	if (!path.empty() && path.back() != L'\\')
		path.push_back(L'\\');
	path += L"cmd.exe";
	return path;
}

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

HRESULT DrainPipe(HANDLE pipe, std::vector<std::uint8_t> *output, bool boundedTick)
{
	std::size_t chunks = 0;
	while (!boundedTick || chunks < MAXIMUM_DRAIN_CHUNKS_PER_TICK)
	{
		DWORD available = 0;
		if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
		{
			const DWORD error = GetLastError();
			return error == ERROR_BROKEN_PIPE ? S_FALSE : HRESULT_FROM_WIN32(error);
		}
		if (available == 0)
			return S_OK;
		std::array<std::uint8_t, 4096> buffer = {};
		const DWORD requested = static_cast<DWORD>((std::min<std::size_t>)(
			buffer.size(),
			available));
		DWORD bytesRead = 0;
		if (!ReadFile(pipe, buffer.data(), requested, &bytesRead, nullptr))
		{
			const DWORD error = GetLastError();
			return error == ERROR_BROKEN_PIPE ? S_FALSE : HRESULT_FROM_WIN32(error);
		}
		// Keep draining past the capture cap so chatty child processes cannot deadlock on a full pipe.
		if (output->size() < MAXIMUM_CAPTURED_OUTPUT_BYTES)
		{
			const std::size_t keep = (std::min<std::size_t>)(
				bytesRead,
				MAXIMUM_CAPTURED_OUTPUT_BYTES - output->size());
			output->insert(output->end(), buffer.begin(), buffer.begin() + keep);
		}
		++chunks;
	}
	return S_OK;
}
}

namespace remote
{
RDSCommandTaskRunner::RDSCommandTaskRunner() = default;

RDSCommandTaskRunner::~RDSCommandTaskRunner() = default;

HRESULT RDSCommandTaskRunner::run(
	const std::wstring &command,
	std::uint32_t timeoutSeconds,
	const std::atomic<bool> *cancelRequested,
	std::vector<std::uint8_t> *output,
	RDSCommandResult *result) const
{
	if (command.empty() || timeoutSeconds == 0
		|| timeoutSeconds > TASK_MAXIMUM_COMMAND_TIMEOUT_SECONDS
		|| cancelRequested == nullptr || output == nullptr || result == nullptr)
		return E_INVALIDARG;
	output->clear();
	*result = RDSCommandResult();

	SECURITY_ATTRIBUTES security = {};
	security.nLength = sizeof(security);
	security.bInheritHandle = TRUE;
	HANDLE readPipeValue = nullptr;
	HANDLE writePipeValue = nullptr;
	if (!CreatePipe(&readPipeValue, &writePipeValue, &security, 0))
		return HRESULT_FROM_WIN32(GetLastError());
	RDSScopedHandle readPipe(readPipeValue);
	RDSScopedHandle writePipe(writePipeValue);
	if (!SetHandleInformation(readPipe.get(), HANDLE_FLAG_INHERIT, 0))
		return HRESULT_FROM_WIN32(GetLastError());

	const std::wstring cmdPath = SystemCmdExecutablePath();
	if (cmdPath.empty())
		return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	std::wstring commandLine = L"\"" + cmdPath + L"\" /D /S /C " + command;
	std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
	mutableCommand.push_back(L'\0');
	STARTUPINFOW startup = {};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	startup.hStdOutput = writePipe.get();
	startup.hStdError = writePipe.get();
	PROCESS_INFORMATION process = {};
	RDSScopedHandle job(CreateJobObjectW(nullptr, nullptr));
	if (job.get() == nullptr)
		return HRESULT_FROM_WIN32(GetLastError());
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobLimits = {};
	jobLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(
		job.get(),
		JobObjectExtendedLimitInformation,
		&jobLimits,
		sizeof(jobLimits)))
		return HRESULT_FROM_WIN32(GetLastError());
	if (!CreateProcessW(
		cmdPath.c_str(),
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
	writePipe.reset();

	const std::chrono::steady_clock::time_point deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSeconds);
	bool timedOut = false;
	bool cancelled = false;
	while (WaitForSingleObject(processHandle.get(), 0) == WAIT_TIMEOUT)
	{
		DrainPipe(readPipe.get(), output, true);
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
	DrainPipe(readPipe.get(), output, false);

	DWORD exitCode = static_cast<DWORD>(-1);
	if (!GetExitCodeProcess(processHandle.get(), &exitCode))
		return HRESULT_FROM_WIN32(GetLastError());
	result->exitCode = static_cast<std::int32_t>(exitCode);
	if (cancelled)
		result->status = RDSCommandCompletionStatus::CancelledCommandCompletionStatus;
	else if (timedOut)
		result->status = RDSCommandCompletionStatus::TimedOutCommandCompletionStatus;
	else
		result->status = RDSCommandCompletionStatus::CompletedCommandCompletionStatus;
	return S_OK;
}
}
