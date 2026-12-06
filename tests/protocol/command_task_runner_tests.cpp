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
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "command/command_task_runner.h"
#include "command/terminal_task_runner.h"
#include "remote/diagnostics.h"
#include "remote/task_protocol.h"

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

bool TestInteractiveTerminal()
{
	remote::RDSTerminalTaskRunner runner;
	std::atomic<bool> cancelRequested(false);
	std::vector<std::uint8_t> output;
	remote::RDSCommandResult result;
	HRESULT runResult = E_PENDING;
	std::thread worker([&]() {
		runResult = runner.run(
			5,
			&cancelRequested,
			[&output](const std::vector<std::uint8_t> &chunk) {
				output.insert(output.end(), chunk.begin(), chunk.end());
				return true;
			},
			&result);
	});
	HRESULT inputResult = HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	for (int attempt = 0; attempt < 20 && FAILED(inputResult); ++attempt)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(25));
		inputResult = runner.writeInput(L"echo M6-terminal-output\r\nexit\r\n");
	}
	worker.join();
	return SUCCEEDED(inputResult) && SUCCEEDED(runResult)
		&& result.status == remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus
		&& result.exitCode == 0
		&& ContainsText(output, "M6-terminal-output");
}

bool TestLargeOutputDoesNotDeadlock()
{
	remote::RDSCommandTaskRunner runner;
	std::atomic<bool> cancelRequested(false);
	std::vector<std::uint8_t> output;
	remote::RDSCommandResult result;
	const std::wstring chunk(512U, L'A');
	const std::wstring command = L"for /L %i in (1,1,2400) do @echo " + chunk;
	return SUCCEEDED(runner.run(
		command,
		15,
		&cancelRequested,
		&output,
		&result))
		&& result.status == remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus
		&& result.exitCode == 0
		&& output.size() == 1024U * 1024U;
}
bool TestInteractiveTerminalCrossDriveCdNormalization()
{
	using remote::NormalizeInteractiveTerminalCommand;
	if (NormalizeInteractiveTerminalCommand(L"cd c:") != L"c:"
		|| NormalizeInteractiveTerminalCommand(L"  CD C:  ") != L"C:"
		|| NormalizeInteractiveTerminalCommand(L"cd c:\\Users") != L"cd /d c:\\Users"
		|| NormalizeInteractiveTerminalCommand(L"cd \"C:\\Program Files\"") != L"cd /d \"C:\\Program Files\""
		|| NormalizeInteractiveTerminalCommand(L"chdir d:\\") != L"cd /d d:\\"
		|| NormalizeInteractiveTerminalCommand(L"cd /d C:\\Users") != L"cd /d C:\\Users"
		|| NormalizeInteractiveTerminalCommand(L"cd ..") != L"cd .."
		|| NormalizeInteractiveTerminalCommand(L"cd c:\\ && dir") != L"cd c:\\ && dir")
	{
		return false;
	}
	return true;
}

bool TestRichAiDiagnosticsCollector()
{
	std::wstring report;
	if (FAILED(remote::CollectSelectedDiagnostics(remote::TASK_DIAGNOSTIC_ALL, 1U, true, &report))
		|| report.empty())
	{
		return false;
	}
	for (const wchar_t *requiredKey : {
		L"privacy=user-content-not-collected",
		L"system.os_version=",
		L"system.architecture=",
		L"system.memory_mb=",
		L"system.disks=",
		L"system.services=",
		L"system.top_processes_mem=",
		L"display.count=",
		L"application.rdp_sharer_dll="})
	{
		if (report.find(requiredKey) == std::wstring::npos)
			return false;
	}
	std::vector<std::uint8_t> encoded;
	if (remote::EncodeTaskText(report, &encoded) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		|| encoded.empty()
		|| encoded.size() > remote::TASK_MAXIMUM_TEXT_BYTES)
	{
		return false;
	}
	std::wstring decoded;
	return remote::DecodeTaskText(encoded, &decoded)
		== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		&& decoded == report;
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
	if (!TestInteractiveTerminal())
	{
		std::cerr << "Interactive terminal test failed.\n";
		return 4;
	}
	if (!TestLargeOutputDoesNotDeadlock())
	{
		std::cerr << "Large command output draining test failed.\n";
		return 5;
	}
	if (!TestInteractiveTerminalCrossDriveCdNormalization())
	{
		std::cerr << "Interactive terminal cross-drive cd normalization test failed.\n";
		return 6;
	}
	if (!TestRichAiDiagnosticsCollector())
	{
		std::cerr << "Rich AI diagnostics collector test failed.\n";
		return 7;
	}
	std::cout << "Command task runner tests passed.\n";
	return 0;
}
