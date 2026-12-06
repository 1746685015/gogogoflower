/*
 * File: terminal_task_runner.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Define an approved interactive command shell with bounded streamed output.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_COMMAND_TERMINAL_TASK_RUNNER_H_
#define SERVER_WIN32_COMMAND_TERMINAL_TASK_RUNNER_H_

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remote/task_protocol.h"

namespace remote
{
std::wstring NormalizeInteractiveTerminalCommand(const std::wstring &input);

class RDSTerminalTaskRunner
{
public:
	using OutputCallback = std::function<bool(const std::vector<std::uint8_t> &)>;

	RDSTerminalTaskRunner();
	~RDSTerminalTaskRunner();

	HRESULT run(
		std::uint32_t timeoutSeconds,
		const std::atomic<bool> *cancelRequested,
		const OutputCallback &outputCallback,
		RDSCommandResult *result);
	HRESULT writeInput(const std::wstring &input);

private:
	RDSTerminalTaskRunner(const RDSTerminalTaskRunner &) = delete;
	RDSTerminalTaskRunner &operator=(const RDSTerminalTaskRunner &) = delete;

	void inputWriterLoop(HANDLE pipe);
	void stopInputWriter();

	std::mutex m_inputMutex;
	std::condition_variable m_inputAvailable;
	HANDLE m_inputPipe;
	std::deque<std::vector<char>> m_pendingInput;
	std::size_t m_pendingInputBytes;
	bool m_inputStopping;
	std::thread m_inputWriter;
};
}

#endif // SERVER_WIN32_COMMAND_TERMINAL_TASK_RUNNER_H_
