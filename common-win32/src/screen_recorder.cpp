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
constexpr std::uint64_t MAX_FRAME_DURATION_HNS = 2ULL * HNS_PER_SECOND;
constexpr UINT32 MP4_AUDIO_OUT_SAMPLE_RATE = 48000U;
constexpr UINT32 MP4_AUDIO_CHANNELS = 2U;
constexpr UINT32 MP4_AUDIO_BITS_PER_SAMPLE = 16U;
constexpr UINT32 MP4_AUDIO_AVG_BYTES_PER_SEC = 12000U; // 96 kbps AAC-LC (Win7-Win11 MF compliant)
constexpr std::size_t MP4_AUDIO_AAC_FRAME_OUT_SAMPLES = 1024U; // 21.333 ms @ 48 kHz
constexpr std::size_t MP4_AUDIO_AAC_FRAME_IN_SAMPLES = 512U;   // 21.333 ms @ 24 kHz (exact 2x)
constexpr std::size_t MP4_AUDIO_RING_CAPACITY_FRAMES = 48000U; // 2.0 s @ 24 kHz
constexpr std::uint64_t MP4_AUDIO_JITTER_CUSHION_HNS = 1000000ULL; // 100 ms lag cushion before silence pad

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
		, audioActive(false)
		, startReady(false)
		, startResult(E_PENDING)
		, finalResult(S_OK)
		, path()
		, bounds()
		, framesPerSecond(0)
		, compress(false)
		, enableAudio(false)
		, trackWindow(nullptr)
		, worker()
		, startMutex()
		, startCondition()
		, audioMutex()
		, audioRing()
		, audioReadIndex(0)
		, audioBufferedFrames(0)
	{
	}

	std::atomic<bool> stopRequested;
	std::atomic<bool> recording;
	std::atomic<bool> audioActive;
	bool startReady;
	HRESULT startResult;
	std::atomic<HRESULT> finalResult;
	std::wstring path;
	RECT bounds;
	unsigned int framesPerSecond;
	bool compress;
	bool enableAudio;
	HWND trackWindow;
	std::thread worker;
	std::mutex startMutex;
	std::condition_variable startCondition;
	std::mutex audioMutex;
	std::vector<std::int16_t> audioRing;
	std::size_t audioReadIndex;
	std::size_t audioBufferedFrames;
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
	bool enableAudio,
	Microsoft::WRL::ComPtr<IMFSinkWriter> *outWriter,
	DWORD *outVideoStreamIndex,
	DWORD *outAudioStreamIndex,
	bool *outHasAudio,
	bool *outUseNv12)
{
	outWriter->Reset();
	*outVideoStreamIndex = 0;
	*outAudioStreamIndex = 0;
	*outHasAudio = false;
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
	if (FAILED(hr))
		return hr;

	DWORD audioStreamIndex = 0;
	bool hasAudio = false;
	if (enableAudio)
	{
		Microsoft::WRL::ComPtr<IMFMediaType> audioOut;
		hr = mf.createMediaType(audioOut.GetAddressOf());
		if (SUCCEEDED(hr))
			hr = audioOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
		if (SUCCEEDED(hr))
			hr = audioOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
		if (SUCCEEDED(hr))
			hr = audioOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, MP4_AUDIO_BITS_PER_SAMPLE);
		if (SUCCEEDED(hr))
			hr = audioOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, MP4_AUDIO_OUT_SAMPLE_RATE);
		if (SUCCEEDED(hr))
			hr = audioOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, MP4_AUDIO_CHANNELS);
		if (SUCCEEDED(hr))
			hr = audioOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, MP4_AUDIO_AVG_BYTES_PER_SEC);
		if (SUCCEEDED(hr))
			hr = audioOut->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0U);
		if (SUCCEEDED(hr))
			(void)audioOut->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29U);
		if (SUCCEEDED(hr))
			hr = writer->AddStream(audioOut.Get(), &audioStreamIndex);

		Microsoft::WRL::ComPtr<IMFMediaType> audioIn;
		if (SUCCEEDED(hr))
			hr = mf.createMediaType(audioIn.GetAddressOf());
		if (SUCCEEDED(hr))
			hr = audioIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
		if (SUCCEEDED(hr))
			hr = audioIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
		if (SUCCEEDED(hr))
			hr = audioIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, MP4_AUDIO_BITS_PER_SAMPLE);
		if (SUCCEEDED(hr))
			hr = audioIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, MP4_AUDIO_OUT_SAMPLE_RATE);
		if (SUCCEEDED(hr))
			hr = audioIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, MP4_AUDIO_CHANNELS);
		const UINT32 blockAlign = MP4_AUDIO_CHANNELS * (MP4_AUDIO_BITS_PER_SAMPLE / 8U);
		if (SUCCEEDED(hr))
			hr = audioIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, blockAlign);
		if (SUCCEEDED(hr))
			hr = audioIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, MP4_AUDIO_OUT_SAMPLE_RATE * blockAlign);
		if (SUCCEEDED(hr))
			hr = writer->SetInputMediaType(audioStreamIndex, audioIn.Get(), nullptr);
		if (FAILED(hr))
			return hr;
		hasAudio = true;
	}

	hr = writer->BeginWriting();
	if (FAILED(hr))
		return hr;

	*outWriter = std::move(writer);
	*outVideoStreamIndex = streamIndex;
	*outAudioStreamIndex = audioStreamIndex;
	*outHasAudio = hasAudio;
	*outUseNv12 = useNv12;
	return S_OK;
}

void PopAudioFrames24kPadded(
	RDSScreenRecorder::RDSRecorderData *data,
	std::int16_t *outInterleaved,
	std::size_t requestedFrames)
{
	std::size_t copied = 0U;
	{
		std::lock_guard<std::mutex> lock(data->audioMutex);
		if (!data->audioRing.empty() && data->audioBufferedFrames > 0U)
		{
			copied = (std::min)(requestedFrames, data->audioBufferedFrames);
			const std::size_t firstPart = (std::min)(copied, MP4_AUDIO_RING_CAPACITY_FRAMES - data->audioReadIndex);
			std::memcpy(
				outInterleaved,
				data->audioRing.data() + data->audioReadIndex * MP4_AUDIO_CHANNELS,
				firstPart * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
			const std::size_t secondPart = copied - firstPart;
			if (secondPart > 0U)
			{
				std::memcpy(
					outInterleaved + firstPart * MP4_AUDIO_CHANNELS,
					data->audioRing.data(),
					secondPart * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
			}
			data->audioReadIndex = (data->audioReadIndex + copied) % MP4_AUDIO_RING_CAPACITY_FRAMES;
			data->audioBufferedFrames -= copied;
		}
	}
	if (copied < requestedFrames)
	{
		std::memset(
			outInterleaved + copied * MP4_AUDIO_CHANNELS,
			0,
			(requestedFrames - copied) * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
	}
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
	DWORD audioStreamIndex = 0;
	bool hasAudio = false;
	bool useNv12 = true;
	if (SUCCEEDED(result))
	{
		// Prefer hardware H.264 encoder when available, with automatic software MFT fallback (e.g. Win7 VMware),
		// and clean video-only fallback if the OS lacks Media Foundation's AAC encoder.
		auto tryInit = [&](bool hw, bool withAudio) -> HRESULT
		{
			DeleteFileW(data->path.c_str());
			return InitializeSinkWriter(mf, data->path, width, height, data->framesPerSecond,
				hw, withAudio, &writer, &streamIndex, &audioStreamIndex, &hasAudio, &useNv12);
		};
		result = tryInit(true, data->enableAudio);
		if (FAILED(result))
			result = tryInit(false, data->enableAudio);
		if (FAILED(result) && data->enableAudio)
		{
			result = tryInit(true, false);
			if (FAILED(result))
				result = tryInit(false, false);
		}
	}
	if (SUCCEEDED(result) && hasAudio)
	{
		std::lock_guard<std::mutex> lock(data->audioMutex);
		data->audioRing.assign(MP4_AUDIO_RING_CAPACITY_FRAMES * MP4_AUDIO_CHANNELS, 0);
		data->audioReadIndex = 0;
		data->audioBufferedFrames = 0;
	}
	data->audioActive.store(SUCCEEDED(result) && hasAudio, std::memory_order_release);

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
				// COLORONCOLOR is dramatically faster than HALFTONE on live 4K->1080p DWM readbacks,
				// keeping mstscax video playback responsive during recording.
				SetStretchBltMode(memory, COLORONCOLOR);
			}
		}
	}

	if (FAILED(result))
	{
		data->audioActive.store(false, std::memory_order_release);
		writer.Reset();
		DeleteFileW(data->path.c_str());
		SignalStart(data, result);
	}

	const DWORD sampleBufferBytes = static_cast<DWORD>(useNv12 ? nv12Bytes : bgraBytes);
	const DWORD audioChunkOutBytes = static_cast<DWORD>(
		MP4_AUDIO_AAC_FRAME_OUT_SAMPLES * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
	const LONGLONG nominalDurationHns = static_cast<LONGLONG>(HNS_PER_SECOND / data->framesPerSecond);
	const auto frameInterval = std::chrono::microseconds(1000000ULL / data->framesPerSecond);
	const unsigned int maxConsecutiveCaptureFailures = data->framesPerSecond * 15U;

	std::uint64_t frameIndex = 0;
	unsigned int consecutiveCaptureFailures = 0;
	bool wroteAnyFrame = false;
	auto startClock = std::chrono::steady_clock::now();
	auto nextFrame = startClock;
	std::uint64_t lastSampleTimeHns = 0;
	Microsoft::WRL::ComPtr<IMFSample> pendingVideoSample;
	std::uint64_t pendingVideoTimeHns = 0;

	std::uint64_t totalAudioFramesOut = 0;
	std::int16_t prevAudioLeft = 0;
	std::int16_t prevAudioRight = 0;
	std::array<std::int16_t, MP4_AUDIO_AAC_FRAME_IN_SAMPLES * MP4_AUDIO_CHANNELS> audioIn24k{};
	auto flushAudioUpTo = [&](std::uint64_t targetHns)
	{
		if (!hasAudio || !writer)
			return;
		while (SUCCEEDED(result))
		{
			const std::uint64_t sampleTime = (totalAudioFramesOut * HNS_PER_SECOND) / MP4_AUDIO_OUT_SAMPLE_RATE;
			if (sampleTime >= targetHns)
				break;
			const std::uint64_t nextTime =
				((totalAudioFramesOut + MP4_AUDIO_AAC_FRAME_OUT_SAMPLES) * HNS_PER_SECOND) / MP4_AUDIO_OUT_SAMPLE_RATE;
			PopAudioFrames24kPadded(data, audioIn24k.data(), MP4_AUDIO_AAC_FRAME_IN_SAMPLES);
			Microsoft::WRL::ComPtr<IMFMediaBuffer> audioBuf;
			Microsoft::WRL::ComPtr<IMFSample> audioSample;
			HRESULT ahr = mf.createMemoryBuffer(audioChunkOutBytes, audioBuf.GetAddressOf());
			if (SUCCEEDED(ahr))
			{
				BYTE *raw = nullptr;
				ahr = audioBuf->Lock(&raw, nullptr, nullptr);
				if (SUCCEEDED(ahr))
				{
					auto *out48k = reinterpret_cast<std::int16_t *>(raw);
					for (std::size_t i = 0; i < MP4_AUDIO_AAC_FRAME_IN_SAMPLES; ++i)
					{
						const std::int16_t l = audioIn24k[i * 2U + 0U];
						const std::int16_t r = audioIn24k[i * 2U + 1U];
						out48k[i * 4U + 0U] = static_cast<std::int16_t>((static_cast<int>(prevAudioLeft) + static_cast<int>(l)) >> 1);
						out48k[i * 4U + 1U] = static_cast<std::int16_t>((static_cast<int>(prevAudioRight) + static_cast<int>(r)) >> 1);
						out48k[i * 4U + 2U] = l;
						out48k[i * 4U + 3U] = r;
						prevAudioLeft = l;
						prevAudioRight = r;
					}
					(void)audioBuf->Unlock();
					ahr = audioBuf->SetCurrentLength(audioChunkOutBytes);
				}
			}
			if (SUCCEEDED(ahr))
				ahr = mf.createSample(audioSample.GetAddressOf());
			if (SUCCEEDED(ahr))
				ahr = audioSample->AddBuffer(audioBuf.Get());
			if (SUCCEEDED(ahr))
				ahr = audioSample->SetSampleTime(static_cast<LONGLONG>(sampleTime));
			if (SUCCEEDED(ahr))
				ahr = audioSample->SetSampleDuration(static_cast<LONGLONG>(nextTime - sampleTime));
			if (SUCCEEDED(ahr))
				ahr = writer->WriteSample(audioStreamIndex, audioSample.Get());
			if (FAILED(ahr))
			{
				hasAudio = false;
				data->audioActive.store(false, std::memory_order_release);
				break;
			}
			totalAudioFramesOut += MP4_AUDIO_AAC_FRAME_OUT_SAMPLES;
		}
	};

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
				if (SUCCEEDED(result) && pendingVideoSample)
				{
					const std::uint64_t delta = sampleTimeHns > pendingVideoTimeHns
						? (sampleTimeHns - pendingVideoTimeHns) : MIN_FRAME_STEP_HNS;
					const LONGLONG actualDuration = static_cast<LONGLONG>(
						(std::clamp<std::uint64_t>)(delta, MIN_FRAME_STEP_HNS, MAX_FRAME_DURATION_HNS));
					result = pendingVideoSample->SetSampleDuration(actualDuration);
					if (SUCCEEDED(result))
						result = writer->WriteSample(streamIndex, pendingVideoSample.Get());
					if (SUCCEEDED(result))
						wroteAnyFrame = true;
					pendingVideoSample.Reset();
				}
				if (SUCCEEDED(result))
				{
					pendingVideoSample = std::move(sample);
					pendingVideoTimeHns = sampleTimeHns;
					if (hasAudio && sampleTimeHns > MP4_AUDIO_JITTER_CUSHION_HNS)
						flushAudioUpTo(sampleTimeHns - MP4_AUDIO_JITTER_CUSHION_HNS);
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

	if (writer && pendingVideoSample && SUCCEEDED(result))
	{
		const auto endNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now() - startClock).count();
		const std::uint64_t endHns = endNs > 0 ? static_cast<std::uint64_t>(endNs / 100LL) : 0ULL;
		const std::uint64_t tailDelta = endHns > pendingVideoTimeHns
			? (endHns - pendingVideoTimeHns) : static_cast<std::uint64_t>(nominalDurationHns);
		const LONGLONG tailDuration = static_cast<LONGLONG>((std::clamp<std::uint64_t>)(
			tailDelta, static_cast<std::uint64_t>(nominalDurationHns), MAX_FRAME_DURATION_HNS));
		if (SUCCEEDED(pendingVideoSample->SetSampleDuration(tailDuration))
			&& SUCCEEDED(writer->WriteSample(streamIndex, pendingVideoSample.Get())))
		{
			wroteAnyFrame = true;
			if (hasAudio)
				flushAudioUpTo(pendingVideoTimeHns + static_cast<std::uint64_t>(tailDuration));
		}
		pendingVideoSample.Reset();
	}
	data->audioActive.store(false, std::memory_order_release);
	{
		std::lock_guard<std::mutex> lock(data->audioMutex);
		data->audioRing.clear();
		data->audioReadIndex = 0;
		data->audioBufferedFrames = 0;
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
	HWND trackWindow,
	bool enableAudio)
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
	m_data->enableAudio = enableAudio && HasMp4Extension(path);
	m_data->trackWindow = trackWindow;
	m_data->audioActive.store(false, std::memory_order_release);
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

void RDSScreenRecorder::pushAudioPcm(const std::int16_t *interleavedStereo24k, std::size_t frameCount)
{
	if (interleavedStereo24k == nullptr || frameCount == 0U
		|| !m_data->recording.load(std::memory_order_acquire)
		|| !m_data->audioActive.load(std::memory_order_acquire))
	{
		return;
	}
	std::lock_guard<std::mutex> lock(m_data->audioMutex);
	if (m_data->audioRing.empty())
		return;
	if (frameCount >= MP4_AUDIO_RING_CAPACITY_FRAMES)
	{
		const std::size_t skip = frameCount - MP4_AUDIO_RING_CAPACITY_FRAMES;
		std::memcpy(
			m_data->audioRing.data(),
			interleavedStereo24k + skip * MP4_AUDIO_CHANNELS,
			MP4_AUDIO_RING_CAPACITY_FRAMES * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
		m_data->audioReadIndex = 0;
		m_data->audioBufferedFrames = MP4_AUDIO_RING_CAPACITY_FRAMES;
		return;
	}
	const std::size_t totalAfter = m_data->audioBufferedFrames + frameCount;
	if (totalAfter > MP4_AUDIO_RING_CAPACITY_FRAMES)
	{
		const std::size_t drop = totalAfter - MP4_AUDIO_RING_CAPACITY_FRAMES;
		m_data->audioReadIndex = (m_data->audioReadIndex + drop) % MP4_AUDIO_RING_CAPACITY_FRAMES;
		m_data->audioBufferedFrames -= drop;
	}
	const std::size_t writeIndex =
		(m_data->audioReadIndex + m_data->audioBufferedFrames) % MP4_AUDIO_RING_CAPACITY_FRAMES;
	const std::size_t firstPart = (std::min)(frameCount, MP4_AUDIO_RING_CAPACITY_FRAMES - writeIndex);
	std::memcpy(
		m_data->audioRing.data() + writeIndex * MP4_AUDIO_CHANNELS,
		interleavedStereo24k,
		firstPart * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
	const std::size_t secondPart = frameCount - firstPart;
	if (secondPart > 0U)
	{
		std::memcpy(
			m_data->audioRing.data(),
			interleavedStereo24k + firstPart * MP4_AUDIO_CHANNELS,
			secondPart * MP4_AUDIO_CHANNELS * sizeof(std::int16_t));
	}
	m_data->audioBufferedFrames += frameCount;
}

bool RDSScreenRecorder::isRecording() const
{
	return m_data->recording.load();
}

bool RDSScreenRecorder::isAudioEnabled() const
{
	return m_data->audioActive.load(std::memory_order_acquire);
}
}
