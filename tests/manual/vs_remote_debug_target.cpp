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
	const int result = AccumulateDebugValue(7, 5);
	if (result != 17)
		return 1;
	std::wcout << L"VS remote-debug target PID=" << GetCurrentProcessId()
		<< L" result=" << result << L"\n";
	if (selfTest)
		return 0;
	std::wcout << L"Attach to this process, break in AccumulateDebugValue, "
		L"inspect value/index, step once, then press Enter here to exit.\n";
	std::wstring ignored;
	std::getline(std::wcin, ignored);
	return 0;
}
