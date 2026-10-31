/*
 * File: command_task_runner_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Verify approved command output, exit status, timeout, and cancellation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "command/command_task_runner.h"

namespace
{
bool ContainsText(const std::vector<std::uint8_t> &output, const std::string &text)
{
	return std::search(output.begin(), output.end(), text.begin(), text.end()) != output.end();
}

bool TestOutputAndExitCode()
{
	remote::RDSCommandTaskRunner runner;
	std::atomic<bool> cancelRequested(false);
	std::vector<std::uint8_t> output;
	remote::RDSCommandResult result;
	return SUCCEEDED(runner.run(
		L"echo M5-command-output",
		5,
		&cancelRequested,
		&output,
		&result))
		&& result.status == remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus
		&& result.exitCode == 0
		&& ContainsText(output, "M5-command-output");
}

bool TestTimeout()
{
	remote::RDSCommandTaskRunner runner;
	std::atomic<bool> cancelRequested(false);
	std::vector<std::uint8_t> output;
	remote::RDSCommandResult result;
	return SUCCEEDED(runner.run(
		L"ping 127.0.0.1 -n 10 >nul",
		1,
		&cancelRequested,
		&output,
		&result))
		&& result.status == remote::RDSCommandCompletionStatus::TimedOutCommandCompletionStatus;
}

bool TestCancellation()
{
	remote::RDSCommandTaskRunner runner;
	std::atomic<bool> cancelRequested(true);
	std::vector<std::uint8_t> output;
	remote::RDSCommandResult result;
	return SUCCEEDED(runner.run(
		L"ping 127.0.0.1 -n 10 >nul",
		5,
		&cancelRequested,
		&output,
		&result))
		&& result.status == remote::RDSCommandCompletionStatus::CancelledCommandCompletionStatus;
}
}

int main()
{
	if (!TestOutputAndExitCode())
	{
		std::cerr << "Command output or exit-code test failed.\n";
		return 1;
	}
	if (!TestTimeout())
	{
		std::cerr << "Command timeout test failed.\n";
		return 2;
	}
	if (!TestCancellation())
	{
		std::cerr << "Command cancellation test failed.\n";
		return 3;
	}
	std::cout << "Command task runner tests passed.\n";
	return 0;
}
