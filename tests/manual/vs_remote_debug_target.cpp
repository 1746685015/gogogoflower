/*
 * File: vs_remote_debug_target.cpp
 * Created by: Codex
 * Created on: 2026-11-02
 * Purpose: Provide a deterministic process for the Visual Studio remote-debug workflow.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <iostream>
#include <string>

namespace
{
__declspec(noinline) int AccumulateDebugValue(int seed, int iterations)
{
	volatile int value = seed;
	for (int index = 0; index < iterations; ++index)
		value += index;
	return value;
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	const bool selfTest = argumentCount == 2
		&& std::wstring(arguments[1]) == L"--self-test";
	if (selfTest)
		return AccumulateDebugValue(7, 5) == 17 ? 0 : 1;

	std::wcout << L"VS remote-debug target PID=" << GetCurrentProcessId() << L"\n"
		<< L"Attach, set a breakpoint in AccumulateDebugValue, then press Enter. Type q to quit.\n";
	std::wstring input;
	while (std::getline(std::wcin, input) && input != L"q")
	{
		const int result = AccumulateDebugValue(7, 5);
		std::wcout << L"result=" << result << L". Press Enter to repeat or q to quit.\n";
	}
	return 0;
}
