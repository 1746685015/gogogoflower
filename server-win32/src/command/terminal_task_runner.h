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
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "remote/task_protocol.h"

namespace remote
{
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

	std::mutex m_inputMutex;
	HANDLE m_inputPipe;
};
}

#endif // SERVER_WIN32_COMMAND_TERMINAL_TASK_RUNNER_H_
