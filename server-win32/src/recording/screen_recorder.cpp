/*
 * File: screen_recorder.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Record the explicitly selected shared desktop rectangle to an AVI file.
 * SPDX-License-Identifier: MIT
 */

#include "recording/screen_recorder.h"

#include <windows.h>
#include <vfw.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

#include "remote/scoped_display_dpi.h"

namespace
{
std::wstring ParentDirectory(const std::wstring &path)
{
	const std::size_t separator = path.find_last_of(L"\\/");
	if (separator == std::wstring::npos)
		return L".";
	if (separator == 2 && path.size() > 2 && path[1] == L':')
		return path.substr(0, 3);
	return path.substr(0, separator);
}

HRESULT CaptureFailure()
{
	const DWORD error = GetLastError();
	return error != ERROR_SUCCESS ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

HRESULT AviResult(HRESULT result)
{
	return result == AVIERR_OK ? S_OK : result;
}
}

namespace remote
{
struct RDSScreenRecorder::RDSRecorderData
{
	RDSRecorderData()
		: stopRequested(false)
		, recording(false)
		, startReady(false)
		, startResult(E_PENDING)
		, finalResult(S_OK)
		, path()
		, bounds()
		, framesPerSecond(0)
		, worker()
		, startMutex()
		, startCondition()
	{
	}

	std::atomic<bool> stopRequested;
	std::atomic<bool> recording;
	bool startReady;
	HRESULT startResult;
	std::atomic<HRESULT> finalResult;
	std::wstring path;
	RECT bounds;
	unsigned int framesPerSecond;
	std::thread worker;
	std::mutex startMutex;
	std::condition_variable startCondition;
};

namespace
{
void SignalStart(
	RDSScreenRecorder::RDSRecorderData *data,
	HRESULT result)
{
	std::lock_guard<std::mutex> lock(data->startMutex);
	data->startResult = result;
	data->startReady = true;
	data->startCondition.notify_all();
}

void RunRecording(RDSScreenRecorder::RDSRecorderData *data)
{
	const RDSScopedDisplayDpi displayDpi;
	AVIFileInit();
	PAVIFILE aviFile = nullptr;
	PAVISTREAM aviStream = nullptr;
	HDC screen = nullptr;
	HDC memory = nullptr;
	HBITMAP bitmap = nullptr;
	HGDIOBJ previousBitmap = nullptr;
	void *pixels = nullptr;

	const LONG width = data->bounds.right - data->bounds.left;
	const LONG height = data->bounds.bottom - data->bounds.top;
	const std::uint64_t frameBytes64 = static_cast<std::uint64_t>(width)
		* static_cast<std::uint64_t>(height) * 4U;
	HRESULT result = AviResult(AVIFileOpenW(
		&aviFile,
		data->path.c_str(),
		OF_CREATE | OF_WRITE,
		nullptr));
	AVISTREAMINFOW streamInformation = {};
	streamInformation.fccType = streamtypeVIDEO;
	streamInformation.dwScale = 1;
	streamInformation.dwRate = data->framesPerSecond;
	streamInformation.dwSuggestedBufferSize = static_cast<DWORD>(frameBytes64);
	SetRect(&streamInformation.rcFrame, 0, 0, width, height);
	if (SUCCEEDED(result))
		result = AviResult(AVIFileCreateStreamW(aviFile, &aviStream, &streamInformation));

	BITMAPINFO bitmapInformation = {};
	bitmapInformation.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bitmapInformation.bmiHeader.biWidth = width;
	bitmapInformation.bmiHeader.biHeight = height;
	bitmapInformation.bmiHeader.biPlanes = 1;
	bitmapInformation.bmiHeader.biBitCount = 32;
	bitmapInformation.bmiHeader.biCompression = BI_RGB;
	bitmapInformation.bmiHeader.biSizeImage = static_cast<DWORD>(frameBytes64);
	if (SUCCEEDED(result))
	{
		result = AviResult(AVIStreamSetFormat(
			aviStream,
			0,
			&bitmapInformation.bmiHeader,
			sizeof(bitmapInformation.bmiHeader)));
	}
	if (SUCCEEDED(result))
	{
		screen = GetDC(nullptr);
		memory = screen == nullptr ? nullptr : CreateCompatibleDC(screen);
		bitmap = memory == nullptr ? nullptr : CreateDIBSection(
			memory,
			&bitmapInformation,
			DIB_RGB_COLORS,
			&pixels,
			nullptr,
			0);
		if (bitmap == nullptr || pixels == nullptr)
			result = CaptureFailure();
	}
	if (SUCCEEDED(result))
	{
		previousBitmap = SelectObject(memory, bitmap);
		if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR)
			result = CaptureFailure();
	}
	// Publish startup only after the first complete frame has reached the AVI stream.
	if (FAILED(result))
		SignalStart(data, result);

	LONG frameIndex = 0;
	const std::chrono::milliseconds frameInterval(
		1000U / data->framesPerSecond);
	auto nextFrame = std::chrono::steady_clock::now();
	while (SUCCEEDED(result) && !data->stopRequested.load())
	{
		if (frameIndex % static_cast<LONG>(data->framesPerSecond * 2U) == 0)
		{
			ULARGE_INTEGER available = {};
			if (!GetDiskFreeSpaceExW(
				ParentDirectory(data->path).c_str(),
				&available,
				nullptr,
				nullptr))
				result = HRESULT_FROM_WIN32(GetLastError());
			else if (available.QuadPart < frameBytes64 * data->framesPerSecond * 5U)
				result = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
		}
		if (SUCCEEDED(result) && (!BitBlt(
			memory,
			0,
			0,
			width,
			height,
			screen,
			data->bounds.left,
			data->bounds.top,
			SRCCOPY | CAPTUREBLT) || !GdiFlush()))
			result = CaptureFailure();
		if (SUCCEEDED(result))
		{
			result = AviResult(AVIStreamWrite(
				aviStream,
				frameIndex,
				1,
				pixels,
				static_cast<LONG>(frameBytes64),
				AVIIF_KEYFRAME,
				nullptr,
				nullptr));
		}
		if (frameIndex == 0)
		{
			data->recording.store(SUCCEEDED(result));
			SignalStart(data, result);
		}
		if (FAILED(result))
			break;
		++frameIndex;
		nextFrame += frameInterval;
		std::unique_lock<std::mutex> lock(data->startMutex);
		data->startCondition.wait_until(lock, nextFrame, [data]() { return data->stopRequested.load(); });
	}

	if (previousBitmap != nullptr && previousBitmap != HGDI_ERROR)
		SelectObject(memory, previousBitmap);
	if (bitmap != nullptr)
		DeleteObject(bitmap);
	if (memory != nullptr)
		DeleteDC(memory);
	if (screen != nullptr)
		ReleaseDC(nullptr, screen);
	if (aviStream != nullptr)
		AVIStreamRelease(aviStream);
	if (aviFile != nullptr)
		AVIFileRelease(aviFile);
	AVIFileExit();
	data->finalResult.store(result);
	data->recording.store(false);
}
}

RDSScreenRecorder::RDSScreenRecorder()
	: m_data(std::make_unique<RDSRecorderData>())
{
}

RDSScreenRecorder::~RDSScreenRecorder()
{
	stop();
}

HRESULT RDSScreenRecorder::start(
	const std::wstring &path,
	const RECT &captureBounds,
	unsigned int framesPerSecond)
{
	if (path.empty() || captureBounds.right <= captureBounds.left
		|| captureBounds.bottom <= captureBounds.top
		|| framesPerSecond == 0 || framesPerSecond > 30)
		return E_INVALIDARG;
	const std::uint64_t frameBytes =
		static_cast<std::uint64_t>(captureBounds.right - captureBounds.left)
		* static_cast<std::uint64_t>(captureBounds.bottom - captureBounds.top) * 4U;
	if (frameBytes > static_cast<std::uint64_t>((std::numeric_limits<LONG>::max)()))
		return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
	if (m_data->worker.joinable())
	{
		if (m_data->recording.load())
			return HRESULT_FROM_WIN32(ERROR_BUSY);
		// Reclaim a worker that stopped early (e.g. disk full) so recording can be restarted.
		m_data->worker.join();
	}

	m_data->path = path;
	m_data->bounds = captureBounds;
	m_data->framesPerSecond = framesPerSecond;
	m_data->stopRequested.store(false);
	m_data->recording.store(false);
	m_data->finalResult.store(S_OK);
	{
		std::lock_guard<std::mutex> lock(m_data->startMutex);
		m_data->startReady = false;
		m_data->startResult = E_PENDING;
	}
	try
	{
		m_data->worker = std::thread(&RunRecording, m_data.get());
	}
	catch (const std::system_error &)
	{
		return E_OUTOFMEMORY;
	}
	std::unique_lock<std::mutex> lock(m_data->startMutex);
	if (!m_data->startCondition.wait_for(
		lock,
		std::chrono::seconds(5),
		[this]() { return m_data->startReady; }))
	{
		lock.unlock();
		stop();
		return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
	}
	const HRESULT result = m_data->startResult;
	lock.unlock();
	if (FAILED(result))
		m_data->worker.join();
	return result;
}

HRESULT RDSScreenRecorder::stop()
{
	{
		std::lock_guard<std::mutex> lock(m_data->startMutex);
		m_data->stopRequested.store(true);
	}
	m_data->startCondition.notify_all();
	if (m_data->worker.joinable())
		m_data->worker.join();
	return m_data->finalResult.load();
}

bool RDSScreenRecorder::isRecording() const
{
	return m_data->recording.load();
}
}
