/*
 * File: screen_recorder_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Verify visible AVI recording startup, capture, finalization, and validation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <vfw.h>

#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "recording/screen_recorder.h"

namespace
{
bool ReadLastFrame(const std::wstring &path, LONG minimumFrames)
{
	AVIFileInit();
	PAVIFILE file = nullptr;
	PAVISTREAM stream = nullptr;
	bool valid = false;
	if (AVIFileOpenW(&file, path.c_str(), OF_READ, nullptr) == AVIERR_OK
		&& AVIFileGetStream(file, &stream, streamtypeVIDEO, 0) == AVIERR_OK)
	{
		const LONG count = AVIStreamLength(stream);
		BITMAPINFOHEADER format{};
		LONG size = sizeof(format);
		std::vector<BYTE> pixels(64 * 64 * 4);
		LONG bytes = 0;
		LONG samples = 0;
		valid = count >= minimumFrames && AVIStreamReadFormat(stream, 0, &format, &size) == AVIERR_OK
			&& format.biWidth == 64 && format.biHeight == 64 && format.biBitCount == 32
			&& AVIStreamRead(stream, count - 1, 1, pixels.data(), static_cast<LONG>(pixels.size()), &bytes, &samples) == AVIERR_OK
			&& bytes == static_cast<LONG>(pixels.size()) && samples == 1;
	}
	if (stream != nullptr)
		AVIStreamRelease(stream);
	if (file != nullptr)
		AVIFileRelease(file);
	AVIFileExit();
	return valid;
}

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
	const bool validFile = SUCCEEDED(stopResult) && ReadLastFrame(path, 2);
	DeleteFileW(path.c_str());
	if (!validFile || recorder.isRecording())
	{
		std::cerr << "Recorder did not finalize a valid AVI file.\n";
		return 4;
	}
	// A single-frame, low-rate recording must be immediately usable after start returns.
	if (FAILED(recorder.start(path, bounds, 1)))
		return 5;
	const auto before = std::chrono::steady_clock::now();
	const HRESULT stopped = recorder.stop();
	const auto stopTime = std::chrono::steady_clock::now() - before;
	const bool readable = SUCCEEDED(stopped) && ReadLastFrame(path, 1);
	DeleteFileW(path.c_str());
	if (!readable || stopTime >= std::chrono::milliseconds(900))
		return 6;
	std::cout << "Screen recorder tests passed.\n";
	return 0;
}
