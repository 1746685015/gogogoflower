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
#include <cwctype>
#include <limits>
#include <string>
#include <vector>

namespace
{
constexpr std::size_t MAXIMUM_TERMINAL_OUTPUT_BYTES = 16U * 1024U * 1024U;
constexpr std::size_t MAXIMUM_PENDING_INPUT_BYTES = 256U * 1024U;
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

HRESULT DrainTerminalOutput(
	HANDLE pipe,
	std::size_t *totalOutput,
	const std::atomic<bool> *cancelRequested,
	std::chrono::steady_clock::time_point deadline,
	bool boundedTick,
	const remote::RDSTerminalTaskRunner::OutputCallback &callback)
{
	std::size_t chunks = 0;
	while (!boundedTick || chunks < MAXIMUM_DRAIN_CHUNKS_PER_TICK)
	{
		if (boundedTick
			&& ((cancelRequested != nullptr && cancelRequested->load())
				|| std::chrono::steady_clock::now() >= deadline))
		{
			return S_OK;
		}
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
		++chunks;
		if (!callback(output))
			return E_ABORT;
	}
	return S_OK;
}
}

namespace remote
{
std::wstring NormalizeInteractiveTerminalCommand(const std::wstring &input)
{
	const std::size_t first = input.find_first_not_of(L" \t");
	if (first == std::wstring::npos)
		return input;
	const std::size_t last = input.find_last_not_of(L" \t");
	const std::wstring trimmed = input.substr(first, last - first + 1U);
	// Never rewrite compound/redirected shell lines.
	if (trimmed.find_first_of(L"&|<>^;\r\n") != std::wstring::npos)
		return input;

	std::size_t commandLength = 0;
	if (trimmed.size() > 2U && _wcsnicmp(trimmed.c_str(), L"cd", 2) == 0
		&& (trimmed[2] == L' ' || trimmed[2] == L'\t'))
	{
		commandLength = 2U;
	}
	else if (trimmed.size() > 5U && _wcsnicmp(trimmed.c_str(), L"chdir", 5) == 0
		&& (trimmed[5] == L' ' || trimmed[5] == L'\t'))
	{
		commandLength = 5U;
	}
	else
	{
		return input;
	}

	const std::size_t argStart = trimmed.find_first_not_of(L" \t", commandLength);
	if (argStart == std::wstring::npos)
		return input;
	const std::wstring arg = trimmed.substr(argStart);
	if (arg.size() >= 2U && (arg[0] == L'/' || arg[0] == L'-')
		&& (arg[1] == L'd' || arg[1] == L'D')
		&& (arg.size() == 2U || arg[2] == L' ' || arg[2] == L'\t'))
	{
		return input;
	}

	std::wstring unquoted = arg;
	if (unquoted.size() >= 2U && unquoted.front() == L'"' && unquoted.back() == L'"')
		unquoted = unquoted.substr(1U, unquoted.size() - 2U);
	if (unquoted.size() < 2U || !std::iswalpha(unquoted[0]) || unquoted[1] != L':')
		return input;
	if (unquoted.size() == 2U)
		return unquoted;
	return L"cd /d " + arg;
}

RDSTerminalTaskRunner::RDSTerminalTaskRunner()
	: m_inputMutex()
	, m_inputAvailable()
	, m_inputPipe(nullptr)
	, m_pendingInput()
	, m_pendingInputBytes(0)
	, m_inputStopping(false)
	, m_inputWriter()
{
}

RDSTerminalTaskRunner::~RDSTerminalTaskRunner()
{
	stopInputWriter();
}

void RDSTerminalTaskRunner::inputWriterLoop(HANDLE pipe)
{
	while (true)
	{
		std::vector<char> chunk;
		{
			std::unique_lock<std::mutex> lock(m_inputMutex);
			m_inputAvailable.wait(lock, [this]() {
				return m_inputStopping || !m_pendingInput.empty();
			});
			if (m_inputStopping)
				return;
			chunk = std::move(m_pendingInput.front());
			m_pendingInput.pop_front();
			m_pendingInputBytes -= chunk.size();
		}
		std::size_t offset = 0;
		while (offset < chunk.size())
		{
			DWORD written = 0;
			if (!WriteFile(
				pipe,
				chunk.data() + offset,
				static_cast<DWORD>(chunk.size() - offset),
				&written,
				nullptr) || written == 0)
			{
				return;
			}
			offset += written;
		}
	}
}

void RDSTerminalTaskRunner::stopInputWriter()
{
	HANDLE pipeToClose = nullptr;
	{
		std::lock_guard<std::mutex> lock(m_inputMutex);
		m_inputStopping = true;
		m_pendingInput.clear();
		m_pendingInputBytes = 0;
		pipeToClose = m_inputPipe;
		m_inputPipe = nullptr;
	}
	m_inputAvailable.notify_all();
	if (m_inputWriter.joinable())
		m_inputWriter.join();
	if (pipeToClose != nullptr)
		CloseHandle(pipeToClose);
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

	const std::wstring cmdPath = SystemCmdExecutablePath();
	if (cmdPath.empty())
		return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
	std::wstring commandLine = L"\"" + cmdPath + L"\" /D /Q";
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
	// Allow sandboxed Chromium/Electron children (e.g. QQNT on Win7 without nested jobs)
	// to break away explicitly via CREATE_BREAKAWAY_FROM_JOB while keeping normal cmd trees bound.
	limits.BasicLimitInformation.LimitFlags =
		JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
	if (!SetInformationJobObject(
		job.get(),
		JobObjectExtendedLimitInformation,
		&limits,
		sizeof(limits)))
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
	inputRead.reset();
	outputWrite.reset();
	HANDLE activeInputPipe = inputWrite.release();
	{
		std::lock_guard<std::mutex> lock(m_inputMutex);
		m_pendingInput.clear();
		m_pendingInputBytes = 0;
		m_inputStopping = false;
		m_inputPipe = activeInputPipe;
	}
	m_inputWriter = std::thread(&RDSTerminalTaskRunner::inputWriterLoop, this, activeInputPipe);

	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::seconds(timeoutSeconds);
	std::size_t totalOutput = 0;
	bool timedOut = false;
	bool cancelled = false;
	HRESULT drainResult = S_OK;
	while (WaitForSingleObject(processHandle.get(), 0) == WAIT_TIMEOUT)
	{
		drainResult = DrainTerminalOutput(
			outputRead.get(),
			&totalOutput,
			cancelRequested,
			deadline,
			true,
			outputCallback);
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
	// Terminate job before stopping the input writer so any blocked stdin WriteFile unblocks immediately.
	TerminateJobObject(job.get(), ERROR_SUCCESS);
	WaitForSingleObject(processHandle.get(), 5000);
	stopInputWriter();
	DrainTerminalOutput(outputRead.get(), &totalOutput, nullptr, deadline, false, outputCallback);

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

	{
		std::lock_guard<std::mutex> lock(m_inputMutex);
		if (m_inputPipe == nullptr || m_inputStopping)
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		if (bytes.size() > MAXIMUM_PENDING_INPUT_BYTES - m_pendingInputBytes)
			return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		m_pendingInputBytes += bytes.size();
		m_pendingInput.push_back(std::move(bytes));
	}
	m_inputAvailable.notify_one();
	return S_OK;
}
}
