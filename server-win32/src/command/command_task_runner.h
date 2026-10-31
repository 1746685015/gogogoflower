/*
 * File: command_task_runner.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Run an explicitly approved one-shot command with timeout and cancellation.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_COMMAND_COMMAND_TASK_RUNNER_H_
#define SERVER_WIN32_COMMAND_COMMAND_TASK_RUNNER_H_

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "remote/task_protocol.h"

namespace remote
{
class RDSCommandTaskRunner
{
public:
	RDSCommandTaskRunner();
	~RDSCommandTaskRunner();

	HRESULT run(
		const std::wstring &command,
		std::uint32_t timeoutSeconds,
		const std::atomic<bool> *cancelRequested,
		std::vector<std::uint8_t> *output,
		RDSCommandResult *result) const;

private:
	RDSCommandTaskRunner(const RDSCommandTaskRunner &) = delete;
	RDSCommandTaskRunner &operator=(const RDSCommandTaskRunner &) = delete;
};
}

#endif // SERVER_WIN32_COMMAND_COMMAND_TASK_RUNNER_H_
