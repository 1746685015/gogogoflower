/*
 * File: screen_recorder_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Verify visible AVI recording startup, capture, finalization, and validation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "recording/screen_recorder.h"

namespace
{
std::wstring TestPath()
{
	std::vector<wchar_t> directory(32768, L'\0');
	const DWORD length = GetCurrentDirectoryW(
		static_cast<DWORD>(directory.size()),
		directory.data());
	if (length == 0 || length >= directory.size())
		return std::wstring();
	return std::wstring(directory.data()) + L"\\screen_recorder_test_"
		+ std::to_wstring(GetCurrentProcessId()) + L".avi";
}
}

int main()
{
	remote::RDSScreenRecorder recorder;
	RECT invalidBounds = {};
	if (recorder.start(L"invalid.avi", invalidBounds) != E_INVALIDARG)
	{
		std::cerr << "Recorder accepted invalid bounds.\n";
		return 1;
	}

	const std::wstring path = TestPath();
	if (path.empty())
		return 2;
	DeleteFileW(path.c_str());
	RECT bounds = {};
	bounds.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
	bounds.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
	bounds.right = bounds.left + 64;
	bounds.bottom = bounds.top + 64;
	const HRESULT startResult = recorder.start(path, bounds, 5);
	if (FAILED(startResult) || !recorder.isRecording())
	{
		std::cerr << "Recorder could not start.\n";
		DeleteFileW(path.c_str());
		return 3;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(450));
	const HRESULT stopResult = recorder.stop();
	WIN32_FILE_ATTRIBUTE_DATA information = {};
	const bool validFile = SUCCEEDED(stopResult)
		&& GetFileAttributesExW(
			path.c_str(),
			GetFileExInfoStandard,
			&information) != FALSE
		&& information.nFileSizeLow > 1024;
	DeleteFileW(path.c_str());
	if (!validFile || recorder.isRecording())
	{
		std::cerr << "Recorder did not finalize a valid AVI file.\n";
		return 4;
	}
	std::cout << "Screen recorder tests passed.\n";
	return 0;
}
