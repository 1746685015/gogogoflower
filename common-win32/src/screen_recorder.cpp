/*
 * File: screen_recorder.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Record the selected shared desktop or viewer rectangle to native H.264 MP4
 *          (via dynamically loaded Windows Media Foundation, Win7 SP1+) or AVI with cursor.
 * SPDX-License-Identifier: MIT
 */

#include "remote/screen_recorder.h"

#include <windows.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <objbase.h>
#include <vfw.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "remote/scoped_display_dpi.h"

namespace
{
constexpr std::uint64_t MAXIMUM_AVI_BYTES = 1900ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t MAXIMUM_MP4_BYTES = 16ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr LONG MAXIMUM_MP4_WIDTH = 1920;
constexpr LONG MAXIMUM_MP4_HEIGHT = 1080;
constexpr ULONG MF_WIN7_VERSION = (0x0001UL << 16) | 0x0070UL;
constexpr ULONG MF_WIN8_VERSION = (0x0002UL << 16) | 0x0070UL;
constexpr std::uint64_t HNS_PER_SECOND = 10000000ULL;
constexpr std::uint64_t MIN_FRAME_STEP_HNS = 100000ULL; // 10 ms minimum monotonic step

std::wstring ParentDirectory(const std::wstring &path)
{
	const std::size_t separator = path.find_last_of(L"\\/");
	if (separator == std::wstring::npos)
		return L".";
	if (separator == 2 && path.size() > 2 && path[1] == L':')
		return path.substr(0, 3);
	return path.substr(0, separator);
}

bool HasMp4Extension(const std::wstring &path)
{
	const std::size_t dot = path.find_last_of(L'.');
	if (dot == std::wstring::npos)
		return false;
	const std::wstring ext = path.substr(dot);
	return _wcsicmp(ext.c_str(), L".mp4") == 0 || _wcsicmp(ext.c_str(), L".m4v") == 0;
}

HMODULE LoadSystemDll(const wchar_t *fileName)
{
	std::array<wchar_t, MAX_PATH> sysDir{};
	const UINT len = GetSystemDirectoryW(sysDir.data(), static_cast<UINT>(sysDir.size()));
	if (len == 0 || len >= sysDir.size())
		return nullptr;
	std::wstring fullPath(sysDir.data(), len);
	if (!fullPath.empty() && fullPath.back() != L'\\')
		fullPath.push_back(L'\\');
	fullPath += fileName;
	return LoadLibraryW(fullPath.c_str());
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

std::uint64_t CurrentFileSizeBytes(const std::wstring &path)
{
	WIN32_FILE_ATTRIBUTE_DATA attrs{};
	if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrs))
		return 0;
	ULARGE_INTEGER size{};
	size.HighPart = attrs.nFileSizeHigh;
	size.LowPart = attrs.nFileSizeLow;
	return size.QuadPart;
}

void DrawCursorIntoCapture(HDC targetDc, const RECT &sourceBounds, LONG targetWidth, LONG targetHeight)
{
	CURSORINFO cursorInfo{};
	cursorInfo.cbSize = sizeof(cursorInfo);
	if (!GetCursorInfo(&cursorInfo) || (cursorInfo.flags & CURSOR_SHOWING) == 0 || cursorInfo.hCursor == nullptr)
		return;
	const LONG sourceWidth = sourceBounds.right - sourceBounds.left;
	const LONG sourceHeight = sourceBounds.bottom - sourceBounds.top;
	if (sourceWidth <= 0 || sourceHeight <= 0 || targetWidth <= 0 || targetHeight <= 0)
		return;
	if (cursorInfo.ptScreenPos.x < sourceBounds.left || cursorInfo.ptScreenPos.x >= sourceBounds.right
		|| cursorInfo.ptScreenPos.y < sourceBounds.top || cursorInfo.ptScreenPos.y >= sourceBounds.bottom)
	{
		return;
	}
	ICONINFO iconInfo{};
	int hotX = 0;
	int hotY = 0;
	int cursorW = GetSystemMetrics(SM_CXCURSOR);
	int cursorH = GetSystemMetrics(SM_CYCURSOR);
	if (cursorW <= 0)
		cursorW = 32;
	if (cursorH <= 0)
		cursorH = 32;
	if (GetIconInfo(cursorInfo.hCursor, &iconInfo))
	{
		hotX = static_cast<int>(iconInfo.xHotspot);
		hotY = static_cast<int>(iconInfo.yHotspot);
		if (iconInfo.hbmColor != nullptr)
		{
			BITMAP bmp{};
			if (GetObjectW(iconInfo.hbmColor, sizeof(bmp), &bmp) == sizeof(bmp)
				&& bmp.bmWidth > 0 && bmp.bmHeight != 0)
			{
				cursorW = bmp.bmWidth;
				cursorH = bmp.bmHeight > 0 ? bmp.bmHeight : -bmp.bmHeight;
			}
		}
		if (iconInfo.hbmMask != nullptr)
			DeleteObject(iconInfo.hbmMask);
		if (iconInfo.hbmColor != nullptr)
			DeleteObject(iconInfo.hbmColor);
	}
	const int drawW = (std::max)(8, static_cast<int>((static_cast<std::int64_t>(cursorW) * targetWidth) / sourceWidth));
	const int drawH = (std::max)(8, static_cast<int>((static_cast<std::int64_t>(cursorH) * targetHeight) / sourceHeight));
	const int scaledHotX = static_cast<int>((static_cast<std::int64_t>(hotX) * targetWidth) / sourceWidth);
	const int scaledHotY = static_cast<int>((static_cast<std::int64_t>(hotY) * targetHeight) / sourceHeight);
	const int mappedX = static_cast<int>(
		(static_cast<std::int64_t>(cursorInfo.ptScreenPos.x - sourceBounds.left) * targetWidth) / sourceWidth) - scaledHotX;
	const int mappedY = static_cast<int>(
		(static_cast<std::int64_t>(cursorInfo.ptScreenPos.y - sourceBounds.top) * targetHeight) / sourceHeight) - scaledHotY;
	(void)DrawIconEx(targetDc, mappedX, mappedY, cursorInfo.hCursor, drawW, drawH, 0, nullptr, DI_NORMAL);
}

// Capture a single frame WITHOUT CAPTUREBLT so Windows DWM/WDDM never hides or flickers
// the hardware mouse cursor during recording. Re-acquires the desktop DC if stale.
bool CaptureFrame(
	HDC *screenDc,
	HDC memoryDc,
	LONG targetWidth,
	LONG targetHeight,
	const RECT &initialBounds,
	HWND trackWindow,
	DWORD *outError)
{
	RECT sourceBounds = initialBounds;
	if (trackWindow != nullptr && IsWindow(trackWindow))
	{
		const HWND root = GetAncestor(trackWindow, GA_ROOT);
		if (root != nullptr && IsIconic(root))
		{
			if (outError != nullptr)
				*outError = ERROR_INVALID_WINDOW_HANDLE;
			return false;
		}
		RECT liveRect{};
		if (GetWindowRect(trackWindow, &liveRect)
			&& liveRect.right > liveRect.left && liveRect.bottom > liveRect.top)
		{
			sourceBounds = liveRect;
		}
	}
	const LONG sourceWidth = sourceBounds.right - sourceBounds.left;
	const LONG sourceHeight = sourceBounds.bottom - sourceBounds.top;
	if (sourceWidth <= 0 || sourceHeight <= 0)
	{
		if (outError != nullptr)
			*outError = ERROR_INVALID_PARAMETER;
		return false;
	}

	auto tryDesktopBlt = [&]() -> bool
	{
		if (*screenDc == nullptr)
			*screenDc = GetDC(nullptr);
		if (*screenDc == nullptr)
			return false;
		// Plain SRCCOPY (never CAPTUREBLT) avoids per-frame hardware cursor flickering!
		return (sourceWidth == targetWidth && sourceHeight == targetHeight)
			? (BitBlt(memoryDc, 0, 0, targetWidth, targetHeight,
				*screenDc, sourceBounds.left, sourceBounds.top, SRCCOPY) != FALSE)
			: (StretchBlt(memoryDc, 0, 0, targetWidth, targetHeight,
				*screenDc, sourceBounds.left, sourceBounds.top, sourceWidth, sourceHeight, SRCCOPY) != FALSE);
	};

	bool captured = tryDesktopBlt();
	DWORD captureError = captured ? ERROR_SUCCESS : GetLastError();
	if (!captured)
	{
		// Re-acquire desktop DC once in case a mode change / UAC switch invalidated it.
		if (*screenDc != nullptr)
		{
			ReleaseDC(nullptr, *screenDc);
			*screenDc = nullptr;
		}
		captured = tryDesktopBlt();
		captureError = captured ? ERROR_SUCCESS : GetLastError();
	}
	if (!captured && trackWindow != nullptr && IsWindow(trackWindow))
	{
		RECT clientRect{};
		if (GetClientRect(trackWindow, &clientRect)
			&& clientRect.right > 0 && clientRect.bottom > 0)
		{
			if (HDC windowDc = GetDC(trackWindow))
			{
				captured = (clientRect.right == targetWidth && clientRect.bottom == targetHeight)
					? (BitBlt(memoryDc, 0, 0, targetWidth, targetHeight, windowDc, 0, 0, SRCCOPY) != FALSE)
					: (StretchBlt(memoryDc, 0, 0, targetWidth, targetHeight,
						windowDc, 0, 0, clientRect.right, clientRect.bottom, SRCCOPY) != FALSE);
				if (!captured)
					captureError = GetLastError();
				ReleaseDC(trackWindow, windowDc);
			}
			if (!captured)
			{
				constexpr UINT PW_RENDERFULLCONTENT_FLAG = 0x00000002U;
				captured = (PrintWindow(trackWindow, memoryDc, PW_RENDERFULLCONTENT_FLAG) != FALSE)
					|| (PrintWindow(trackWindow, memoryDc, 0U) != FALSE);
				if (!captured)
					captureError = GetLastError();
			}
		}
	}
	if (captured)
	{
		DrawCursorIntoCapture(memoryDc, sourceBounds, targetWidth, targetHeight);
		(void)GdiFlush();
	}
	if (outError != nullptr)
		*outError = captured ? ERROR_SUCCESS : captureError;
	return captured;
}

inline std::uint8_t ClampByte(int value)
{
	return static_cast<std::uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

// Studio-swing BT.601 top-down BGRA32 -> NV12 (universally supported by Win7/8/10/11 H.264 MFTs).
void ConvertBgraToNv12(
	const std::uint8_t *bgra,
	LONG width,
	LONG height,
	std::uint8_t *nv12)
{
	const std::size_t stride = static_cast<std::size_t>(width) * 4U;
	std::uint8_t *yPlane = nv12;
	std::uint8_t *uvPlane = nv12 + static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
	for (LONG y = 0; y < height; y += 2)
	{
		const std::uint8_t *row0 = bgra + static_cast<std::size_t>(y) * stride;
		const std::uint8_t *row1 = row0 + stride;
		std::uint8_t *yOut0 = yPlane + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
		std::uint8_t *yOut1 = yOut0 + static_cast<std::size_t>(width);
		std::uint8_t *uvOut = uvPlane + static_cast<std::size_t>(y / 2) * static_cast<std::size_t>(width);
		for (LONG x = 0; x < width; x += 2)
		{
			const std::size_t o0 = static_cast<std::size_t>(x) * 4U;
			const int b00 = row0[o0 + 0], g00 = row0[o0 + 1], r00 = row0[o0 + 2];
			const int b01 = row0[o0 + 4], g01 = row0[o0 + 5], r01 = row0[o0 + 6];
			const int b10 = row1[o0 + 0], g10 = row1[o0 + 1], r10 = row1[o0 + 2];
			const int b11 = row1[o0 + 4], g11 = row1[o0 + 5], r11 = row1[o0 + 6];

			yOut0[x + 0] = ClampByte(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
			yOut0[x + 1] = ClampByte(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
			yOut1[x + 0] = ClampByte(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
			yOut1[x + 1] = ClampByte(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

			const int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
			const int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
			const int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;
			uvOut[x + 0] = ClampByte(((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128);
			uvOut[x + 1] = ClampByte(((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128);
		}
	}
}

struct RDSMediaFoundationApi
{
	using MFStartupFn = HRESULT (STDAPICALLTYPE *)(ULONG, DWORD);
	using MFShutdownFn = HRESULT (STDAPICALLTYPE *)();
	using MFCreateMediaTypeFn = HRESULT (STDAPICALLTYPE *)(IMFMediaType **);
	using MFCreateSampleFn = HRESULT (STDAPICALLTYPE *)(IMFSample **);
	using MFCreateMemoryBufferFn = HRESULT (STDAPICALLTYPE *)(DWORD, IMFMediaBuffer **);
	using MFCreateAttributesFn = HRESULT (STDAPICALLTYPE *)(IMFAttributes **, UINT32);
	using MFCreateSinkWriterFromURLFn = HRESULT (STDAPICALLTYPE *)(
		LPCWSTR, IMFByteStream *, IMFAttributes *, IMFSinkWriter **);

	HMODULE mfplat = nullptr;
	HMODULE mfreadwrite = nullptr;
	MFStartupFn startup = nullptr;
	MFShutdownFn shutdown = nullptr;
	MFCreateMediaTypeFn createMediaType = nullptr;
	MFCreateSampleFn createSample = nullptr;
	MFCreateMemoryBufferFn createMemoryBuffer = nullptr;
	MFCreateAttributesFn createAttributes = nullptr;
	MFCreateSinkWriterFromURLFn createSinkWriterFromUrl = nullptr;
	bool started = false;

	~RDSMediaFoundationApi()
	{
		if (started && shutdown != nullptr)
			(void)shutdown();
		if (mfreadwrite != nullptr)
			FreeLibrary(mfreadwrite);
		if (mfplat != nullptr)
			FreeLibrary(mfplat);
	}

	HRESULT load()
	{
		mfplat = LoadSystemDll(L"mfplat.dll");
		mfreadwrite = LoadSystemDll(L"mfreadwrite.dll");
		if (mfplat == nullptr || mfreadwrite == nullptr)
			return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
		startup = reinterpret_cast<MFStartupFn>(GetProcAddress(mfplat, "MFStartup"));
		shutdown = reinterpret_cast<MFShutdownFn>(GetProcAddress(mfplat, "MFShutdown"));
		createMediaType = reinterpret_cast<MFCreateMediaTypeFn>(GetProcAddress(mfplat, "MFCreateMediaType"));
		createSample = reinterpret_cast<MFCreateSampleFn>(GetProcAddress(mfplat, "MFCreateSample"));
		createMemoryBuffer = reinterpret_cast<MFCreateMemoryBufferFn>(GetProcAddress(mfplat, "MFCreateMemoryBuffer"));
		createAttributes = reinterpret_cast<MFCreateAttributesFn>(GetProcAddress(mfplat, "MFCreateAttributes"));
		createSinkWriterFromUrl = reinterpret_cast<MFCreateSinkWriterFromURLFn>(
			GetProcAddress(mfreadwrite, "MFCreateSinkWriterFromURL"));
		if (startup == nullptr || shutdown == nullptr || createMediaType == nullptr
			|| createSample == nullptr || createMemoryBuffer == nullptr
			|| createAttributes == nullptr || createSinkWriterFromUrl == nullptr)
		{
			return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
		}
		// Try Win8+ API version first, then fall back cleanly to Win7 SP1 MF_VERSION.
		HRESULT hr = startup(MF_WIN8_VERSION, MFSTARTUP_LITE);
		if (hr == MF_E_BAD_STARTUP_VERSION)
			hr = startup(MF_WIN7_VERSION, MFSTARTUP_LITE);
		if (SUCCEEDED(hr))
			started = true;
		return hr;
	}
};

inline UINT64 PackTwoUint32(UINT32 high, UINT32 low)
{
	return (static_cast<UINT64>(high) << 32) | static_cast<UINT64>(low);
}

void ComputeMp4Dimensions(const RECT &bounds, LONG *outWidth, LONG *outHeight)
{
	LONG width = (std::max)(LONG{16}, bounds.right - bounds.left);
	LONG height = (std::max)(LONG{16}, bounds.bottom - bounds.top);
	if (width > MAXIMUM_MP4_WIDTH || height > MAXIMUM_MP4_HEIGHT)
	{
		const double scaleX = static_cast<double>(MAXIMUM_MP4_WIDTH) / static_cast<double>(width);
		const double scaleY = static_cast<double>(MAXIMUM_MP4_HEIGHT) / static_cast<double>(height);
		const double scale = (std::min)(scaleX, scaleY);
		width = static_cast<LONG>(static_cast<double>(width) * scale);
		height = static_cast<LONG>(static_cast<double>(height) * scale);
	}
	// H.264 NV12 requires even dimensions (multiples of 2).
	*outWidth = (std::max)(LONG{16}, width & ~LONG{1});
	*outHeight = (std::max)(LONG{16}, height & ~LONG{1});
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
		, compress(false)
		, trackWindow(nullptr)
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
	bool compress;
	HWND trackWindow;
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

HRESULT InitializeSinkWriter(
	const RDSMediaFoundationApi &mf,
	const std::wstring &path,
	LONG width,
	LONG height,
	unsigned int fps,
	bool enableHardware,
	Microsoft::WRL::ComPtr<IMFSinkWriter> *outWriter,
	DWORD *outStreamIndex,
	bool *outUseNv12)
{
	outWriter->Reset();
	*outStreamIndex = 0;
	*outUseNv12 = true;

	Microsoft::WRL::ComPtr<IMFAttributes> attributes;
	HRESULT hr = mf.createAttributes(attributes.GetAddressOf(), 3);
	if (FAILED(hr))
		return hr;
	(void)attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
	(void)attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, enableHardware ? 1U : 0U);
	(void)attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, 0U);

	Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
	hr = mf.createSinkWriterFromUrl(path.c_str(), nullptr, attributes.Get(), writer.GetAddressOf());
	if (FAILED(hr))
		return hr;

	const std::uint64_t pixelsPerSec = static_cast<std::uint64_t>(width)
		* static_cast<std::uint64_t>(height) * static_cast<std::uint64_t>(fps);
	const UINT32 bitrate = static_cast<UINT32>((std::clamp<std::uint64_t>)(
		pixelsPerSec / 8ULL, 800000ULL, 6000000ULL));

	Microsoft::WRL::ComPtr<IMFMediaType> outputType;
	hr = mf.createMediaType(outputType.GetAddressOf());
	if (FAILED(hr))
		return hr;
	hr = outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	if (SUCCEEDED(hr))
		hr = outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
	if (SUCCEEDED(hr))
		hr = outputType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
	if (SUCCEEDED(hr))
		hr = outputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	if (SUCCEEDED(hr))
		hr = outputType->SetUINT64(MF_MT_FRAME_SIZE, PackTwoUint32(static_cast<UINT32>(width), static_cast<UINT32>(height)));
	if (SUCCEEDED(hr))
		hr = outputType->SetUINT64(MF_MT_FRAME_RATE, PackTwoUint32(fps, 1U));
	if (SUCCEEDED(hr))
		hr = outputType->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, PackTwoUint32(1U, 1U));
	if (SUCCEEDED(hr))
		(void)outputType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
	DWORD streamIndex = 0;
	if (SUCCEEDED(hr))
		hr = writer->AddStream(outputType.Get(), &streamIndex);
	if (FAILED(hr))
		return hr;

	auto configureInput = [&](const GUID &subtype, UINT32 strideBytes) -> HRESULT
	{
		Microsoft::WRL::ComPtr<IMFMediaType> inputType;
		HRESULT inputHr = mf.createMediaType(inputType.GetAddressOf());
		if (FAILED(inputHr))
			return inputHr;
		inputHr = inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		if (SUCCEEDED(inputHr))
			inputHr = inputType->SetGUID(MF_MT_SUBTYPE, subtype);
		if (SUCCEEDED(inputHr))
			inputHr = inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
		if (SUCCEEDED(inputHr))
			inputHr = inputType->SetUINT64(MF_MT_FRAME_SIZE, PackTwoUint32(static_cast<UINT32>(width), static_cast<UINT32>(height)));
		if (SUCCEEDED(inputHr))
			inputHr = inputType->SetUINT64(MF_MT_FRAME_RATE, PackTwoUint32(fps, 1U));
		if (SUCCEEDED(inputHr))
			inputHr = inputType->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, PackTwoUint32(1U, 1U));
		if (SUCCEEDED(inputHr))
			(void)inputType->SetUINT32(MF_MT_DEFAULT_STRIDE, strideBytes);
		if (SUCCEEDED(inputHr))
			inputHr = writer->SetInputMediaType(streamIndex, inputType.Get(), nullptr);
		return inputHr;
	};

	bool useNv12 = true;
	hr = configureInput(MFVideoFormat_NV12, static_cast<UINT32>(width));
	if (FAILED(hr))
	{
		useNv12 = false;
		hr = configureInput(MFVideoFormat_RGB32, static_cast<UINT32>(width * 4));
	}
	if (SUCCEEDED(hr))
		hr = writer->BeginWriting();
	if (FAILED(hr))
		return hr;

	*outWriter = std::move(writer);
	*outStreamIndex = streamIndex;
	*outUseNv12 = useNv12;
	return S_OK;
}

void RunMp4Recording(RDSScreenRecorder::RDSRecorderData *data)
{
	const RDSScopedDisplayDpi displayDpi;
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool comOwned = SUCCEEDED(comHr);
	HRESULT result = (comHr == RPC_E_CHANGED_MODE) ? S_OK : comHr;

	RDSMediaFoundationApi mf;
	if (SUCCEEDED(result))
		result = mf.load();

	LONG width = 0;
	LONG height = 0;
	ComputeMp4Dimensions(data->bounds, &width, &height);
	const std::uint64_t bgraBytes = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4ULL;
	const std::uint64_t nv12Bytes = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 3ULL / 2ULL;

	Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
	DWORD streamIndex = 0;
	bool useNv12 = true;
	if (SUCCEEDED(result))
	{
		// Prefer hardware H.264 encoder when available, with automatic software MFT fallback (e.g. Win7 VMware).
		result = InitializeSinkWriter(mf, data->path, width, height, data->framesPerSecond, true,
			&writer, &streamIndex, &useNv12);
		if (FAILED(result))
		{
			DeleteFileW(data->path.c_str());
			result = InitializeSinkWriter(mf, data->path, width, height, data->framesPerSecond, false,
				&writer, &streamIndex, &useNv12);
		}
	}

	HDC screen = nullptr;
	HDC memory = nullptr;
	HBITMAP bitmap = nullptr;
	HGDIOBJ previousBitmap = nullptr;
	void *pixels = nullptr;
	if (SUCCEEDED(result))
	{
		BITMAPINFO bi{};
		bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bi.bmiHeader.biWidth = width;
		bi.bmiHeader.biHeight = -height; // Top-down DIB for direct NV12 / positive-stride RGB32 conversion.
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		bi.bmiHeader.biSizeImage = static_cast<DWORD>(bgraBytes);

		screen = GetDC(nullptr);
		memory = screen == nullptr ? nullptr : CreateCompatibleDC(screen);
		bitmap = memory == nullptr ? nullptr : CreateDIBSection(
			memory, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
		if (bitmap == nullptr || pixels == nullptr)
		{
			result = CaptureFailure();
		}
		else
		{
			previousBitmap = SelectObject(memory, bitmap);
			if (previousBitmap == nullptr || previousBitmap == HGDI_ERROR)
			{
				result = CaptureFailure();
			}
			else
			{
				SetStretchBltMode(memory, HALFTONE);
				(void)SetBrushOrgEx(memory, 0, 0, nullptr);
			}
		}
	}

	if (FAILED(result))
	{
		writer.Reset();
		DeleteFileW(data->path.c_str());
		SignalStart(data, result);
	}

	const DWORD sampleBufferBytes = static_cast<DWORD>(useNv12 ? nv12Bytes : bgraBytes);
	const LONGLONG nominalDurationHns = static_cast<LONGLONG>(HNS_PER_SECOND / data->framesPerSecond);
	const auto frameInterval = std::chrono::microseconds(1000000ULL / data->framesPerSecond);
	const unsigned int maxConsecutiveCaptureFailures = data->framesPerSecond * 15U;

	std::uint64_t frameIndex = 0;
	unsigned int consecutiveCaptureFailures = 0;
	bool wroteAnyFrame = false;
	auto startClock = std::chrono::steady_clock::now();
	auto nextFrame = startClock;
	std::uint64_t lastSampleTimeHns = 0;

	while (SUCCEEDED(result) && !data->stopRequested.load())
	{
		if (frameIndex % (static_cast<std::uint64_t>(data->framesPerSecond) * 2ULL) == 0ULL)
		{
			ULARGE_INTEGER available{};
			if (!GetDiskFreeSpaceExW(ParentDirectory(data->path).c_str(), &available, nullptr, nullptr))
			{
				result = HRESULT_FROM_WIN32(GetLastError());
			}
			else if (available.QuadPart < 64ULL * 1024ULL * 1024ULL)
			{
				result = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
			}
			else if (frameIndex > 0 && CurrentFileSizeBytes(data->path) >= MAXIMUM_MP4_BYTES)
			{
				break;
			}
		}

		if (SUCCEEDED(result))
		{
			DWORD captureError = ERROR_SUCCESS;
			const bool captured = CaptureFrame(
				&screen, memory, width, height, data->bounds, data->trackWindow, &captureError);
			if (captured)
			{
				consecutiveCaptureFailures = 0;
			}
			else if (frameIndex == 0)
			{
				result = captureError != ERROR_SUCCESS ? HRESULT_FROM_WIN32(captureError) : E_FAIL;
			}
			else
			{
				// Hold the last valid frame across UAC switches, mode changes, minimization, or fullscreen transitions.
				++consecutiveCaptureFailures;
				if (consecutiveCaptureFailures > maxConsecutiveCaptureFailures)
					result = captureError != ERROR_SUCCESS ? HRESULT_FROM_WIN32(captureError) : E_FAIL;
			}
		}

		if (SUCCEEDED(result))
		{
			Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
			Microsoft::WRL::ComPtr<IMFSample> sample;
			result = mf.createMemoryBuffer(sampleBufferBytes, buffer.GetAddressOf());
			if (SUCCEEDED(result))
			{
				BYTE *dest = nullptr;
				result = buffer->Lock(&dest, nullptr, nullptr);
				if (SUCCEEDED(result))
				{
					const auto *src = static_cast<const std::uint8_t *>(pixels);
					if (useNv12)
						ConvertBgraToNv12(src, width, height, dest);
					else
						std::memcpy(dest, src, static_cast<std::size_t>(bgraBytes));
					(void)buffer->Unlock();
					result = buffer->SetCurrentLength(sampleBufferBytes);
				}
			}
			if (SUCCEEDED(result))
				result = mf.createSample(sample.GetAddressOf());
			if (SUCCEEDED(result))
				result = sample->AddBuffer(buffer.Get());
			if (SUCCEEDED(result))
			{
				std::uint64_t sampleTimeHns = 0;
				const auto now = std::chrono::steady_clock::now();
				if (frameIndex == 0)
				{
					startClock = now;
					sampleTimeHns = 0;
				}
				else
				{
					const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(now - startClock).count();
					const std::uint64_t candidate = elapsedNs > 0 ? static_cast<std::uint64_t>(elapsedNs / 100LL) : 0ULL;
					sampleTimeHns = (std::max)(candidate, lastSampleTimeHns + MIN_FRAME_STEP_HNS);
				}
				lastSampleTimeHns = sampleTimeHns;
				result = sample->SetSampleTime(static_cast<LONGLONG>(sampleTimeHns));
				if (SUCCEEDED(result))
					result = sample->SetSampleDuration(nominalDurationHns);
				if (SUCCEEDED(result))
					result = writer->WriteSample(streamIndex, sample.Get());
				if (SUCCEEDED(result))
					wroteAnyFrame = true;
			}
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
		const auto now = std::chrono::steady_clock::now();
		if (nextFrame < now)
			nextFrame = now;
		std::unique_lock<std::mutex> lock(data->startMutex);
		data->startCondition.wait_until(lock, nextFrame, [data]() { return data->stopRequested.load(); });
	}

	if (writer && wroteAnyFrame)
	{
		const HRESULT finalizeHr = writer->Finalize();
		if (SUCCEEDED(result) && FAILED(finalizeHr))
			result = finalizeHr;
	}
	writer.Reset();
	if (!wroteAnyFrame)
		DeleteFileW(data->path.c_str());

	if (previousBitmap != nullptr && previousBitmap != HGDI_ERROR)
		SelectObject(memory, previousBitmap);
	if (bitmap != nullptr)
		DeleteObject(bitmap);
	if (memory != nullptr)
		DeleteDC(memory);
	if (screen != nullptr)
		ReleaseDC(nullptr, screen);
	if (comOwned)
		CoUninitialize();

	data->finalResult.store(result);
	data->recording.store(false);
}

void RunAviRecording(RDSScreenRecorder::RDSRecorderData *data)
{
	const RDSScopedDisplayDpi displayDpi;
	AVIFileInit();
	PAVIFILE aviFile = nullptr;
	PAVISTREAM aviStream = nullptr;
	PAVISTREAM compressedStream = nullptr;
	HDC screen = nullptr;
	HDC memory = nullptr;
	HBITMAP bitmap = nullptr;
	HGDIOBJ previousBitmap = nullptr;
	void *pixels = nullptr;

	LONG width = data->bounds.right - data->bounds.left;
	LONG height = data->bounds.bottom - data->bounds.top;
	if (data->compress)
	{
		// Microsoft Video 1 (MSVC) requires dimensions aligned to multiples of 4.
		width = (std::max)(LONG{4}, width & ~LONG{3});
		height = (std::max)(LONG{4}, height & ~LONG{3});
	}
	const WORD bitCount = data->compress ? 24 : 32;
	const std::uint64_t stride = ((static_cast<std::uint64_t>(width) * (bitCount / 8U)) + 3ULL) & ~3ULL;
	const std::uint64_t frameBytes64 = stride * static_cast<std::uint64_t>(height);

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
	bitmapInformation.bmiHeader.biBitCount = bitCount;
	bitmapInformation.bmiHeader.biCompression = BI_RGB;
	bitmapInformation.bmiHeader.biSizeImage = static_cast<DWORD>(frameBytes64);

	PAVISTREAM activeStream = aviStream;
	if (SUCCEEDED(result) && data->compress)
	{
		AVICOMPRESSOPTIONS options{};
		options.fccType = streamtypeVIDEO;
		options.fccHandler = mmioFOURCC('M', 'S', 'V', 'C');
		options.dwKeyFrameEvery = data->framesPerSecond * 3U;
		options.dwQuality = 8500;
		options.dwFlags = AVICOMPRESSF_KEYFRAMES;
		if (AVIMakeCompressedStream(&compressedStream, aviStream, &options, nullptr) == AVIERR_OK
			&& compressedStream != nullptr)
		{
			if (AVIStreamSetFormat(
				compressedStream,
				0,
				&bitmapInformation.bmiHeader,
				sizeof(bitmapInformation.bmiHeader)) == AVIERR_OK)
			{
				activeStream = compressedStream;
			}
			else
			{
				AVIStreamRelease(compressedStream);
				compressedStream = nullptr;
			}
		}
	}
	if (SUCCEEDED(result) && activeStream == aviStream)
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
		{
			result = CaptureFailure();
		}
		else
		{
			SetStretchBltMode(memory, HALFTONE);
			(void)SetBrushOrgEx(memory, 0, 0, nullptr);
		}
	}
	if (FAILED(result))
		SignalStart(data, result);

	LONG frameIndex = 0;
	unsigned int consecutiveCaptureFailures = 0;
	const unsigned int maxConsecutiveCaptureFailures = data->framesPerSecond * 15U;
	std::uint64_t totalWrittenBytes = 0;
	const std::chrono::milliseconds frameInterval(1000U / data->framesPerSecond);
	auto nextFrame = std::chrono::steady_clock::now();
	while (SUCCEEDED(result) && !data->stopRequested.load())
	{
		if (frameIndex % static_cast<LONG>(data->framesPerSecond * 2U) == 0)
		{
			ULARGE_INTEGER available = {};
			const std::uint64_t minReserve = compressedStream != nullptr
				? (std::max<std::uint64_t>)(32ULL * 1024ULL * 1024ULL, frameBytes64 * data->framesPerSecond)
				: (frameBytes64 * data->framesPerSecond * 5U);
			if (!GetDiskFreeSpaceExW(
				ParentDirectory(data->path).c_str(),
				&available,
				nullptr,
				nullptr))
				result = HRESULT_FROM_WIN32(GetLastError());
			else if (available.QuadPart < minReserve)
				result = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
		}
		if (SUCCEEDED(result))
		{
			DWORD captureError = ERROR_SUCCESS;
			const bool captured = CaptureFrame(
				&screen, memory, width, height, data->bounds, data->trackWindow, &captureError);
			if (captured)
			{
				consecutiveCaptureFailures = 0;
			}
			else if (frameIndex == 0)
			{
				result = captureError != ERROR_SUCCESS ? HRESULT_FROM_WIN32(captureError) : E_FAIL;
			}
			else
			{
				++consecutiveCaptureFailures;
				if (consecutiveCaptureFailures > maxConsecutiveCaptureFailures)
					result = captureError != ERROR_SUCCESS ? HRESULT_FROM_WIN32(captureError) : E_FAIL;
			}
		}
		if (SUCCEEDED(result))
		{
			LONG bytesWritten = 0;
			const DWORD flags = (compressedStream != nullptr && (frameIndex % static_cast<LONG>(data->framesPerSecond * 3U)) != 0)
				? 0U
				: AVIIF_KEYFRAME;
			result = AviResult(AVIStreamWrite(
				activeStream,
				frameIndex,
				1,
				pixels,
				static_cast<LONG>(frameBytes64),
				flags,
				nullptr,
				&bytesWritten));
			if (SUCCEEDED(result))
			{
				totalWrittenBytes += bytesWritten > 0
					? static_cast<std::uint64_t>(bytesWritten)
					: frameBytes64;
				if (totalWrittenBytes >= MAXIMUM_AVI_BYTES)
				{
					if (frameIndex == 0)
					{
						data->recording.store(true);
						SignalStart(data, S_OK);
					}
					break;
				}
			}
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
		const auto now = std::chrono::steady_clock::now();
		if (nextFrame < now)
			nextFrame = now;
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
	if (compressedStream != nullptr)
		AVIStreamRelease(compressedStream);
	if (aviStream != nullptr)
		AVIStreamRelease(aviStream);
	if (aviFile != nullptr)
		AVIFileRelease(aviFile);
	AVIFileExit();
	data->finalResult.store(result);
	data->recording.store(false);
}

void RunRecording(RDSScreenRecorder::RDSRecorderData *data)
{
	if (HasMp4Extension(data->path))
		RunMp4Recording(data);
	else
		RunAviRecording(data);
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
	unsigned int framesPerSecond,
	bool compress,
	HWND trackWindow)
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
		m_data->worker.join();
	}

	m_data->path = path;
	m_data->bounds = captureBounds;
	m_data->framesPerSecond = framesPerSecond;
	m_data->compress = compress;
	m_data->trackWindow = trackWindow;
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
		std::chrono::seconds(8),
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
