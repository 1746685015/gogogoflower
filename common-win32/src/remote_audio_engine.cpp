/*
 * File: remote_audio_engine.cpp
 * Purpose: Implement pure C++ IMA-ADPCM 4:1 codec, stereo linear resampler, WASAPI loopback capture, and WASAPI playback.
 * SPDX-License-Identifier: MIT
 */

#include "remote/remote_audio_engine.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>

namespace
{
constexpr std::uint8_t AUDIO_PACKET_VERSION = 1U;
constexpr std::int16_t SILENCE_PEAK_THRESHOLD = 12;
constexpr std::size_t SILENCE_HOLDOVER_PACKETS = 14U; // ~210 ms holdover before suppressing silence
constexpr DWORD WORKER_INIT_TIMEOUT_MS = 2000U;
constexpr DWORD WORKER_POLL_INTERVAL_MS = 8U;
constexpr DWORD DEVICE_REOPEN_DELAY_MS = 300U;
constexpr REFERENCE_TIME CAPTURE_BUFFER_HNS = 500000;  // 50 ms shared-mode loopback buffer
constexpr REFERENCE_TIME RENDER_BUFFER_HNS = 1000000;  // 100 ms shared-mode render buffer
constexpr std::size_t ADAPTIVE_PREBUFFER_STEP_UP_FRAMES = 1800U;   // +75 ms per underrun
constexpr std::size_t ADAPTIVE_PREBUFFER_STEP_DOWN_FRAMES = 720U;  // -30 ms after stable window
constexpr std::size_t ADAPTIVE_STABLE_WINDOW_FRAMES = 192000U;     // 8 s continuous clean playback @ 24 kHz

// Standard KSDATAFORMAT_SUBTYPE_* GUIDs defined inline to avoid extra library dependencies on Win7+.
constexpr GUID SUBTYPE_PCM_GUID = {
	0x00000001UL, 0x0000U, 0x0010U, {0x80U, 0x00U, 0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U}};
constexpr GUID SUBTYPE_IEEE_FLOAT_GUID = {
	0x00000003UL, 0x0000U, 0x0010U, {0x80U, 0x00U, 0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U}};

constexpr std::array<int, 16> IMA_INDEX_TABLE = {
	-1, -1, -1, -1, 2, 4, 6, 8,
	-1, -1, -1, -1, 2, 4, 6, 8
};

constexpr std::array<int, 89> IMA_STEP_TABLE = {
	7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
	19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
	50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
	130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
	337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
	876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
	2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
	5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
	15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

std::int16_t ClampSample(int value)
{
	return static_cast<std::int16_t>((std::max)(-32768, (std::min)(value, 32767)));
}

std::int16_t FloatToSample(float value)
{
	const float clamped = (std::max)(-1.0f, (std::min)(value, 1.0f));
	return ClampSample(static_cast<int>(std::lround(clamped * 32767.0f)));
}

int ClampStepIndex(int index)
{
	return (std::max)(0, (std::min)(index, 88));
}

std::uint8_t EncodeImaNibble(std::int16_t sample, int *predictor, int *stepIndex)
{
	int step = IMA_STEP_TABLE[static_cast<std::size_t>(*stepIndex)];
	int diff = static_cast<int>(sample) - *predictor;
	std::uint8_t code = 0U;
	if (diff < 0)
	{
		code = 8U;
		diff = -diff;
	}
	int delta = step >> 3;
	if (diff >= step)
	{
		code |= 4U;
		diff -= step;
		delta += step;
	}
	step >>= 1;
	if (diff >= step)
	{
		code |= 2U;
		diff -= step;
		delta += step;
	}
	step >>= 1;
	if (diff >= step)
	{
		code |= 1U;
		delta += step;
	}
	*predictor = static_cast<int>(ClampSample(*predictor + ((code & 8U) != 0U ? -delta : delta)));
	*stepIndex = ClampStepIndex(*stepIndex + IMA_INDEX_TABLE[code & 0x0FU]);
	return code;
}

std::int16_t DecodeImaNibble(std::uint8_t code, int *predictor, int *stepIndex)
{
	const int step = IMA_STEP_TABLE[static_cast<std::size_t>(*stepIndex)];
	int delta = step >> 3;
	if ((code & 4U) != 0U)
		delta += step;
	if ((code & 2U) != 0U)
		delta += (step >> 1);
	if ((code & 1U) != 0U)
		delta += (step >> 2);
	*predictor = static_cast<int>(ClampSample(*predictor + ((code & 8U) != 0U ? -delta : delta)));
	*stepIndex = ClampStepIndex(*stepIndex + IMA_INDEX_TABLE[code & 0x0FU]);
	return static_cast<std::int16_t>(*predictor);
}

enum class WasapiSampleFormat
{
	Unsupported = 0,
	Float32,
	Int16,
	Int32
};

WasapiSampleFormat IdentifyMixFormat(const WAVEFORMATEX *format)
{
	if (format == nullptr || format->nChannels == 0 || format->nSamplesPerSec == 0)
		return WasapiSampleFormat::Unsupported;
	if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && format->wBitsPerSample == 32)
		return WasapiSampleFormat::Float32;
	if (format->wFormatTag == WAVE_FORMAT_PCM && format->wBitsPerSample == 16)
		return WasapiSampleFormat::Int16;
	if (format->wFormatTag == WAVE_FORMAT_PCM && format->wBitsPerSample == 32)
		return WasapiSampleFormat::Int32;
	if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE
		&& format->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)))
	{
		const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(format);
		if (IsEqualGUID(ext->SubFormat, SUBTYPE_IEEE_FLOAT_GUID) && format->wBitsPerSample == 32)
			return WasapiSampleFormat::Float32;
		if (IsEqualGUID(ext->SubFormat, SUBTYPE_PCM_GUID) && format->wBitsPerSample == 16)
			return WasapiSampleFormat::Int16;
		if (IsEqualGUID(ext->SubFormat, SUBTYPE_PCM_GUID) && format->wBitsPerSample == 32)
			return WasapiSampleFormat::Int32;
	}
	return WasapiSampleFormat::Unsupported;
}

std::wstring ClassifyWasapiError(HRESULT hr)
{
	if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) || hr == AUDCLNT_E_DEVICE_INVALIDATED)
		return L"nodevice";
	if (hr == AUDCLNT_E_DEVICE_IN_USE || hr == AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED)
		return L"inuse";
	if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT)
		return L"unsupported";
	if (hr == AUDCLNT_E_SERVICE_NOT_RUNNING)
		return L"noservice";
	return L"initfail";
}

struct CoTaskMemWaveFormat
{
	WAVEFORMATEX *ptr = nullptr;
	~CoTaskMemWaveFormat()
	{
		if (ptr != nullptr)
			CoTaskMemFree(ptr);
	}
};

void ConvertInputToStereoInt16(
	const BYTE *data,
	UINT32 frames,
	DWORD flags,
	const WAVEFORMATEX *format,
	WasapiSampleFormat sampleFormat,
	std::vector<std::int16_t> *output)
{
	output->resize(static_cast<std::size_t>(frames) * 2U);
	if (frames == 0U)
		return;
	if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0U || data == nullptr)
	{
		std::fill(output->begin(), output->end(), std::int16_t{0});
		return;
	}
	const std::size_t channels = format->nChannels;
	for (UINT32 i = 0; i < frames; ++i)
	{
		std::int16_t left = 0;
		std::int16_t right = 0;
		if (sampleFormat == WasapiSampleFormat::Float32)
		{
			const auto *src = reinterpret_cast<const float *>(data) + static_cast<std::size_t>(i) * channels;
			left = FloatToSample(src[0]);
			right = channels > 1U ? FloatToSample(src[1]) : left;
		}
		else if (sampleFormat == WasapiSampleFormat::Int16)
		{
			const auto *src = reinterpret_cast<const std::int16_t *>(data) + static_cast<std::size_t>(i) * channels;
			left = src[0];
			right = channels > 1U ? src[1] : left;
		}
		else if (sampleFormat == WasapiSampleFormat::Int32)
		{
			const auto *src = reinterpret_cast<const std::int32_t *>(data) + static_cast<std::size_t>(i) * channels;
			left = static_cast<std::int16_t>(src[0] >> 16);
			right = channels > 1U ? static_cast<std::int16_t>(src[1] >> 16) : left;
		}
		(*output)[static_cast<std::size_t>(i) * 2U] = left;
		(*output)[static_cast<std::size_t>(i) * 2U + 1U] = right;
	}
}

void WriteStereoInt16ToOutput(
	const std::int16_t *stereo,
	UINT32 frames,
	const WAVEFORMATEX *format,
	WasapiSampleFormat sampleFormat,
	BYTE *destination)
{
	const std::size_t channels = format->nChannels;
	for (UINT32 i = 0; i < frames; ++i)
	{
		const std::int16_t left = stereo[static_cast<std::size_t>(i) * 2U];
		const std::int16_t right = stereo[static_cast<std::size_t>(i) * 2U + 1U];
		if (sampleFormat == WasapiSampleFormat::Float32)
		{
			auto *dst = reinterpret_cast<float *>(destination) + static_cast<std::size_t>(i) * channels;
			if (channels == 1U)
			{
				dst[0] = (static_cast<float>(left) + static_cast<float>(right)) / 65536.0f;
			}
			else
			{
				dst[0] = static_cast<float>(left) / 32768.0f;
				dst[1] = static_cast<float>(right) / 32768.0f;
				for (std::size_t ch = 2U; ch < channels; ++ch)
					dst[ch] = 0.0f;
			}
		}
		else if (sampleFormat == WasapiSampleFormat::Int16)
		{
			auto *dst = reinterpret_cast<std::int16_t *>(destination) + static_cast<std::size_t>(i) * channels;
			if (channels == 1U)
			{
				dst[0] = static_cast<std::int16_t>((static_cast<int>(left) + static_cast<int>(right)) / 2);
			}
			else
			{
				dst[0] = left;
				dst[1] = right;
				for (std::size_t ch = 2U; ch < channels; ++ch)
					dst[ch] = 0;
			}
		}
		else if (sampleFormat == WasapiSampleFormat::Int32)
		{
			auto *dst = reinterpret_cast<std::int32_t *>(destination) + static_cast<std::size_t>(i) * channels;
			if (channels == 1U)
			{
				const int mono = (static_cast<int>(left) + static_cast<int>(right)) / 2;
				dst[0] = static_cast<std::int32_t>(mono) << 16;
			}
			else
			{
				dst[0] = static_cast<std::int32_t>(left) << 16;
				dst[1] = static_cast<std::int32_t>(right) << 16;
				for (std::size_t ch = 2U; ch < channels; ++ch)
					dst[ch] = 0;
			}
		}
	}
}

bool IsPacketSilent(const std::int16_t *interleavedStereo, std::size_t frameCount)
{
	const std::size_t sampleCount = frameCount * 2U;
	for (std::size_t i = 0; i < sampleCount; ++i)
	{
		const int sample = interleavedStereo[i];
		const int magnitude = sample < 0 ? -sample : sample;
		if (magnitude >= SILENCE_PEAK_THRESHOLD)
			return false;
	}
	return true;
}

HRESULT OpenRenderClient(
	Microsoft::WRL::ComPtr<IAudioClient> *audioClientOut,
	Microsoft::WRL::ComPtr<IAudioRenderClient> *renderClientOut,
	CoTaskMemWaveFormat *mixFormatOut,
	WasapiSampleFormat *sampleFormatOut,
	UINT32 *bufferFramesOut)
{
	Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
	HRESULT hr = CoCreateInstance(
		__uuidof(MMDeviceEnumerator),
		nullptr,
		CLSCTX_ALL,
		IID_PPV_ARGS(enumerator.GetAddressOf()));
	if (FAILED(hr))
		return hr;
	Microsoft::WRL::ComPtr<IMMDevice> device;
	hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf());
	if (FAILED(hr))
		return hr;
	Microsoft::WRL::ComPtr<IAudioClient> client;
	hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(client.GetAddressOf()));
	if (FAILED(hr))
		return hr;
	CoTaskMemWaveFormat mix;
	hr = client->GetMixFormat(&mix.ptr);
	if (FAILED(hr) || mix.ptr == nullptr)
		return FAILED(hr) ? hr : E_FAIL;
	const WasapiSampleFormat fmt = IdentifyMixFormat(mix.ptr);
	if (fmt == WasapiSampleFormat::Unsupported)
		return AUDCLNT_E_UNSUPPORTED_FORMAT;
	hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, RENDER_BUFFER_HNS, 0, mix.ptr, nullptr);
	if (FAILED(hr))
		return hr;
	UINT32 bufferFrames = 0;
	hr = client->GetBufferSize(&bufferFrames);
	if (FAILED(hr) || bufferFrames == 0U)
		return FAILED(hr) ? hr : E_FAIL;
	Microsoft::WRL::ComPtr<IAudioRenderClient> render;
	hr = client->GetService(IID_PPV_ARGS(render.GetAddressOf()));
	if (FAILED(hr))
		return hr;
	BYTE *initialBuffer = nullptr;
	if (SUCCEEDED(render->GetBuffer(bufferFrames, &initialBuffer)) && initialBuffer != nullptr)
		(void)render->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
	hr = client->Start();
	if (FAILED(hr))
		return hr;
	*audioClientOut = std::move(client);
	*renderClientOut = std::move(render);
	if (mixFormatOut->ptr != nullptr)
		CoTaskMemFree(mixFormatOut->ptr);
	mixFormatOut->ptr = mix.ptr;
	mix.ptr = nullptr;
	*sampleFormatOut = fmt;
	*bufferFramesOut = bufferFrames;
	return S_OK;
}
}

namespace remote
{
bool EncodeImaAdpcmStereoPacket(
	const std::int16_t *interleavedStereo,
	std::size_t frameCount,
	RDSImaAdpcmState *state,
	std::vector<std::uint8_t> *packet)
{
	if (interleavedStereo == nullptr || state == nullptr || packet == nullptr
		|| frameCount != REMOTE_AUDIO_PACKET_FRAMES)
	{
		return false;
	}
	int predL = interleavedStereo[0];
	int predR = interleavedStereo[1];
	int idxL = ClampStepIndex(state->stepIndexLeft);
	int idxR = ClampStepIndex(state->stepIndexRight);
	const std::uint16_t seq = state->sequence++;

	packet->resize(REMOTE_AUDIO_PACKET_BYTES);
	std::uint8_t *out = packet->data();
	out[0] = AUDIO_PACKET_VERSION;
	out[1] = static_cast<std::uint8_t>(REMOTE_AUDIO_CHANNELS);
	out[2] = static_cast<std::uint8_t>(seq & 0xFFU);
	out[3] = static_cast<std::uint8_t>((seq >> 8U) & 0xFFU);
	const auto uPredL = static_cast<std::uint16_t>(static_cast<std::int16_t>(predL));
	const auto uPredR = static_cast<std::uint16_t>(static_cast<std::int16_t>(predR));
	out[4] = static_cast<std::uint8_t>(uPredL & 0xFFU);
	out[5] = static_cast<std::uint8_t>((uPredL >> 8U) & 0xFFU);
	out[6] = static_cast<std::uint8_t>(uPredR & 0xFFU);
	out[7] = static_cast<std::uint8_t>((uPredR >> 8U) & 0xFFU);
	out[8] = static_cast<std::uint8_t>(idxL);
	out[9] = static_cast<std::uint8_t>(idxR);

	for (std::size_t frame = 1U; frame < REMOTE_AUDIO_PACKET_FRAMES; ++frame)
	{
		const std::uint8_t codeL = EncodeImaNibble(interleavedStereo[frame * 2U], &predL, &idxL);
		const std::uint8_t codeR = EncodeImaNibble(interleavedStereo[frame * 2U + 1U], &predR, &idxR);
		out[REMOTE_AUDIO_PACKET_HEADER_BYTES + (frame - 1U)] =
			static_cast<std::uint8_t>((codeL & 0x0FU) | ((codeR & 0x0FU) << 4U));
	}
	state->stepIndexLeft = static_cast<std::int16_t>(idxL);
	state->stepIndexRight = static_cast<std::int16_t>(idxR);
	return true;
}

bool DecodeImaAdpcmStereoPacket(
	const std::uint8_t *packet,
	std::size_t length,
	std::vector<std::int16_t> *interleavedStereo,
	std::uint16_t *sequence)
{
	if (packet == nullptr || interleavedStereo == nullptr || length != REMOTE_AUDIO_PACKET_BYTES)
		return false;
	if (packet[0] != AUDIO_PACKET_VERSION || packet[1] != static_cast<std::uint8_t>(REMOTE_AUDIO_CHANNELS))
		return false;
	const std::uint16_t seq = static_cast<std::uint16_t>(
		static_cast<std::uint16_t>(packet[2]) | (static_cast<std::uint16_t>(packet[3]) << 8U));
	int predL = static_cast<std::int16_t>(
		static_cast<std::uint16_t>(packet[4]) | (static_cast<std::uint16_t>(packet[5]) << 8U));
	int predR = static_cast<std::int16_t>(
		static_cast<std::uint16_t>(packet[6]) | (static_cast<std::uint16_t>(packet[7]) << 8U));
	int idxL = static_cast<int>(packet[8]);
	int idxR = static_cast<int>(packet[9]);
	if (idxL > 88 || idxR > 88)
		return false;

	interleavedStereo->resize(REMOTE_AUDIO_PACKET_FRAMES * 2U);
	(*interleavedStereo)[0] = static_cast<std::int16_t>(predL);
	(*interleavedStereo)[1] = static_cast<std::int16_t>(predR);
	for (std::size_t frame = 1U; frame < REMOTE_AUDIO_PACKET_FRAMES; ++frame)
	{
		const std::uint8_t packed = packet[REMOTE_AUDIO_PACKET_HEADER_BYTES + (frame - 1U)];
		(*interleavedStereo)[frame * 2U] = DecodeImaNibble(packed & 0x0FU, &predL, &idxL);
		(*interleavedStereo)[frame * 2U + 1U] = DecodeImaNibble((packed >> 4U) & 0x0FU, &predR, &idxR);
	}
	if (sequence != nullptr)
		*sequence = seq;
	return true;
}

void ResampleStereoLinear(
	const std::int16_t *source,
	std::size_t sourceFrames,
	std::uint32_t sourceRate,
	std::uint32_t targetRate,
	double *phase,
	std::int16_t *previousLeft,
	std::int16_t *previousRight,
	bool *hasPrevious,
	std::vector<std::int16_t> *output)
{
	if (source == nullptr || sourceFrames == 0U || sourceRate == 0U || targetRate == 0U
		|| phase == nullptr || previousLeft == nullptr || previousRight == nullptr
		|| hasPrevious == nullptr || output == nullptr)
	{
		return;
	}
	if (sourceRate == targetRate)
	{
		output->insert(output->end(), source, source + sourceFrames * 2U);
		*previousLeft = source[(sourceFrames - 1U) * 2U];
		*previousRight = source[(sourceFrames - 1U) * 2U + 1U];
		*hasPrevious = true;
		*phase = 0.0;
		return;
	}
	if (!*hasPrevious)
	{
		*previousLeft = source[0];
		*previousRight = source[1];
		*hasPrevious = true;
	}
	const double step = static_cast<double>(sourceRate) / static_cast<double>(targetRate);
	const double lastIndex = static_cast<double>(sourceFrames - 1U);
	double p = *phase;
	while (p <= lastIndex)
	{
		const auto i0 = static_cast<std::ptrdiff_t>(std::floor(p));
		const double frac = p - static_cast<double>(i0);
		std::int16_t l0 = *previousLeft;
		std::int16_t r0 = *previousRight;
		if (i0 >= 0)
		{
			const auto u0 = static_cast<std::size_t>(i0);
			l0 = source[u0 * 2U];
			r0 = source[u0 * 2U + 1U];
		}
		const std::ptrdiff_t i1Raw = i0 + 1;
		const auto u1 = static_cast<std::size_t>(
			(std::min<std::ptrdiff_t>)(i1Raw < 0 ? 0 : i1Raw, static_cast<std::ptrdiff_t>(sourceFrames - 1U)));
		const std::int16_t l1 = source[u1 * 2U];
		const std::int16_t r1 = source[u1 * 2U + 1U];
		const int left = static_cast<int>(std::lround(
			static_cast<double>(l0) + (static_cast<double>(l1) - static_cast<double>(l0)) * frac));
		const int right = static_cast<int>(std::lround(
			static_cast<double>(r0) + (static_cast<double>(r1) - static_cast<double>(r0)) * frac));
		output->push_back(ClampSample(left));
		output->push_back(ClampSample(right));
		p += step;
	}
	*phase = p - static_cast<double>(sourceFrames);
	*previousLeft = source[(sourceFrames - 1U) * 2U];
	*previousRight = source[(sourceFrames - 1U) * 2U + 1U];
}

RDSAudioLoopbackCapturer::~RDSAudioLoopbackCapturer()
{
	stop();
}

bool RDSAudioLoopbackCapturer::start(WakeCallback onPacketReady, std::wstring *errorCode)
{
	stop();
	m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (m_stopEvent == nullptr || readyEvent == nullptr)
	{
		if (readyEvent != nullptr)
			CloseHandle(readyEvent);
		if (m_stopEvent != nullptr)
		{
			CloseHandle(m_stopEvent);
			m_stopEvent = nullptr;
		}
		if (errorCode != nullptr)
			*errorCode = L"initfail";
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_queue.clear();
		m_lastErrorCode.clear();
		m_onPacketReady = std::move(onPacketReady);
	}
	std::wstring initError;
	bool initOk = false;
	m_thread = std::thread(&RDSAudioLoopbackCapturer::captureThreadMain, this, readyEvent, &initError, &initOk);
	const DWORD waited = WaitForSingleObject(readyEvent, WORKER_INIT_TIMEOUT_MS);
	if (waited != WAIT_OBJECT_0 || !initOk)
	{
		stop();
		CloseHandle(readyEvent);
		const std::wstring code = !initError.empty() ? initError : L"initfail";
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_lastErrorCode = code;
		}
		if (errorCode != nullptr)
			*errorCode = code;
		return false;
	}
	CloseHandle(readyEvent);
	return true;
}

void RDSAudioLoopbackCapturer::stop()
{
	if (m_stopEvent != nullptr)
		SetEvent(m_stopEvent);
	if (m_thread.joinable())
		m_thread.join();
	if (m_stopEvent != nullptr)
	{
		CloseHandle(m_stopEvent);
		m_stopEvent = nullptr;
	}
	m_running.store(false, std::memory_order_release);
	std::lock_guard<std::mutex> lock(m_mutex);
	m_queue.clear();
	m_onPacketReady = {};
}

bool RDSAudioLoopbackCapturer::isRunning() const
{
	return m_running.load(std::memory_order_acquire);
}

bool RDSAudioLoopbackCapturer::popPacket(std::vector<std::uint8_t> *packet)
{
	if (packet == nullptr)
		return false;
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_queue.empty())
		return false;
	*packet = std::move(m_queue.front());
	m_queue.pop_front();
	return true;
}

std::wstring RDSAudioLoopbackCapturer::lastErrorCode() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_lastErrorCode;
}

void RDSAudioLoopbackCapturer::enqueuePacket(std::vector<std::uint8_t> &&packet)
{
	WakeCallback wake;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		while (m_queue.size() >= REMOTE_AUDIO_HOST_MAX_QUEUED_PACKETS)
			m_queue.pop_front();
		m_queue.push_back(std::move(packet));
		wake = m_onPacketReady;
	}
	if (wake)
		wake();
}

void RDSAudioLoopbackCapturer::captureThreadMain(HANDLE readyEvent, std::wstring *initError, bool *initOk)
{
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool comInitialized = SUCCEEDED(comHr);
	if (!comInitialized && comHr != RPC_E_CHANGED_MODE)
	{
		*initError = L"initfail";
		*initOk = false;
		SetEvent(readyEvent);
		return;
	}

	Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
	Microsoft::WRL::ComPtr<IMMDevice> device;
	Microsoft::WRL::ComPtr<IAudioClient> audioClient;
	Microsoft::WRL::ComPtr<IAudioCaptureClient> captureClient;
	CoTaskMemWaveFormat mixFormat;
	WasapiSampleFormat sampleFormat = WasapiSampleFormat::Unsupported;

	HRESULT hr = CoCreateInstance(
		__uuidof(MMDeviceEnumerator),
		nullptr,
		CLSCTX_ALL,
		IID_PPV_ARGS(enumerator.GetAddressOf()));
	if (SUCCEEDED(hr))
		hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf());
	if (SUCCEEDED(hr))
		hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(audioClient.GetAddressOf()));
	if (SUCCEEDED(hr))
		hr = audioClient->GetMixFormat(&mixFormat.ptr);
	if (SUCCEEDED(hr))
	{
		sampleFormat = IdentifyMixFormat(mixFormat.ptr);
		if (sampleFormat == WasapiSampleFormat::Unsupported)
			hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
	}
	if (SUCCEEDED(hr))
	{
		// Polling loopback (without AUDCLNT_STREAMFLAGS_EVENTCALLBACK) is required for Win7 SP1 compatibility.
		hr = audioClient->Initialize(
			AUDCLNT_SHAREMODE_SHARED,
			AUDCLNT_STREAMFLAGS_LOOPBACK,
			CAPTURE_BUFFER_HNS,
			0,
			mixFormat.ptr,
			nullptr);
	}
	if (SUCCEEDED(hr))
		hr = audioClient->GetService(IID_PPV_ARGS(captureClient.GetAddressOf()));
	if (SUCCEEDED(hr))
		hr = audioClient->Start();

	if (FAILED(hr))
	{
		*initError = ClassifyWasapiError(hr);
		*initOk = false;
		SetEvent(readyEvent);
		if (comInitialized)
			CoUninitialize();
		return;
	}

	m_running.store(true, std::memory_order_release);
	*initOk = true;
	SetEvent(readyEvent);

	std::vector<std::int16_t> converted;
	std::vector<std::int16_t> resampled;
	resampled.reserve(REMOTE_AUDIO_PACKET_FRAMES * 8U);
	double resamplePhase = 0.0;
	std::int16_t prevLeft = 0;
	std::int16_t prevRight = 0;
	bool hasPrev = false;
	RDSImaAdpcmState encoderState{};
	std::size_t consecutiveSilentPackets = 0U;

	while (WaitForSingleObject(m_stopEvent, WORKER_POLL_INTERVAL_MS) == WAIT_TIMEOUT)
	{
		UINT32 nextFrames = 0;
		hr = captureClient->GetNextPacketSize(&nextFrames);
		if (FAILED(hr))
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_lastErrorCode = ClassifyWasapiError(hr);
			break;
		}
		while (nextFrames > 0U)
		{
			BYTE *data = nullptr;
			UINT32 framesRead = 0;
			DWORD flags = 0;
			hr = captureClient->GetBuffer(&data, &framesRead, &flags, nullptr, nullptr);
			if (FAILED(hr))
				break;
			if (framesRead > 0U)
			{
				ConvertInputToStereoInt16(data, framesRead, flags, mixFormat.ptr, sampleFormat, &converted);
				ResampleStereoLinear(
					converted.data(),
					framesRead,
					mixFormat.ptr->nSamplesPerSec,
					REMOTE_AUDIO_SAMPLE_RATE,
					&resamplePhase,
					&prevLeft,
					&prevRight,
					&hasPrev,
					&resampled);
			}
			(void)captureClient->ReleaseBuffer(framesRead);
			constexpr std::size_t samplesPerPacket = REMOTE_AUDIO_PACKET_FRAMES * 2U;
			std::size_t consumed = 0U;
			while (resampled.size() - consumed >= samplesPerPacket)
			{
				const std::int16_t *chunk = resampled.data() + consumed;
				consumed += samplesPerPacket;
				if (IsPacketSilent(chunk, REMOTE_AUDIO_PACKET_FRAMES))
				{
					if (consecutiveSilentPackets >= SILENCE_HOLDOVER_PACKETS)
						continue;
					++consecutiveSilentPackets;
				}
				else
				{
					consecutiveSilentPackets = 0U;
				}
				std::vector<std::uint8_t> packet;
				if (EncodeImaAdpcmStereoPacket(chunk, REMOTE_AUDIO_PACKET_FRAMES, &encoderState, &packet))
					enqueuePacket(std::move(packet));
			}
			if (consumed > 0U)
			{
				const std::size_t remaining = resampled.size() - consumed;
				if (remaining > 0U)
					std::memmove(resampled.data(), resampled.data() + consumed, remaining * sizeof(std::int16_t));
				resampled.resize(remaining);
			}
			hr = captureClient->GetNextPacketSize(&nextFrames);
			if (FAILED(hr))
				break;
		}
		if (FAILED(hr))
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_lastErrorCode = ClassifyWasapiError(hr);
			break;
		}
	}

	if (audioClient)
		(void)audioClient->Stop();
	captureClient.Reset();
	audioClient.Reset();
	device.Reset();
	enumerator.Reset();
	m_running.store(false, std::memory_order_release);
	if (comInitialized)
		CoUninitialize();
}

RDSAudioPlayer::~RDSAudioPlayer()
{
	stop();
}

bool RDSAudioPlayer::start(std::wstring *errorCode)
{
	stop();
	m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (m_stopEvent == nullptr || readyEvent == nullptr)
	{
		if (readyEvent != nullptr)
			CloseHandle(readyEvent);
		if (m_stopEvent != nullptr)
		{
			CloseHandle(m_stopEvent);
			m_stopEvent = nullptr;
		}
		if (errorCode != nullptr)
			*errorCode = L"initfail";
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ring.assign(REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES * 2U, 0);
		m_readIndex = 0;
		m_bufferedFrames = 0;
		m_targetPrebufferFrames = REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES;
		m_cleanFramesSinceUnderrun = 0;
		m_priming = true;
		m_needFadeIn = true;
	}
	std::wstring initError;
	bool initOk = false;
	m_thread = std::thread(&RDSAudioPlayer::renderThreadMain, this, readyEvent, &initError, &initOk);
	const DWORD waited = WaitForSingleObject(readyEvent, WORKER_INIT_TIMEOUT_MS);
	if (waited != WAIT_OBJECT_0 || !initOk)
	{
		stop();
		CloseHandle(readyEvent);
		if (errorCode != nullptr)
			*errorCode = !initError.empty() ? initError : L"initfail";
		return false;
	}
	CloseHandle(readyEvent);
	return true;
}

void RDSAudioPlayer::stop()
{
	if (m_stopEvent != nullptr)
		SetEvent(m_stopEvent);
	if (m_thread.joinable())
		m_thread.join();
	if (m_stopEvent != nullptr)
	{
		CloseHandle(m_stopEvent);
		m_stopEvent = nullptr;
	}
	m_running.store(false, std::memory_order_release);
	std::lock_guard<std::mutex> lock(m_mutex);
	m_readIndex = 0;
	m_bufferedFrames = 0;
	m_targetPrebufferFrames = REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES;
	m_cleanFramesSinceUnderrun = 0;
	m_priming = true;
	m_needFadeIn = false;
}

bool RDSAudioPlayer::isRunning() const
{
	return m_running.load(std::memory_order_acquire);
}

void RDSAudioPlayer::pushPcmStereo24k(const std::int16_t *interleavedStereo, std::size_t frameCount)
{
	if (interleavedStereo == nullptr || frameCount == 0U || !m_running.load(std::memory_order_acquire))
		return;
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_ring.empty())
		return;
	if (frameCount >= REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES)
	{
		const std::size_t skip = frameCount - REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
		std::memcpy(
			m_ring.data(),
			interleavedStereo + skip * 2U,
			REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES * 2U * sizeof(std::int16_t));
		m_readIndex = 0;
		m_bufferedFrames = REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
		m_priming = false;
		return;
	}
	const std::size_t totalAfter = m_bufferedFrames + frameCount;
	if (totalAfter > REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES)
	{
		const std::size_t drop = totalAfter - REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
		m_readIndex = (m_readIndex + drop) % REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
		m_bufferedFrames -= drop;
	}
	const std::size_t writeIndex = (m_readIndex + m_bufferedFrames) % REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
	const std::size_t firstPart = (std::min)(frameCount, REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES - writeIndex);
	std::memcpy(
		m_ring.data() + writeIndex * 2U,
		interleavedStereo,
		firstPart * 2U * sizeof(std::int16_t));
	const std::size_t secondPart = frameCount - firstPart;
	if (secondPart > 0U)
	{
		std::memcpy(
			m_ring.data(),
			interleavedStereo + firstPart * 2U,
			secondPart * 2U * sizeof(std::int16_t));
	}
	m_bufferedFrames += frameCount;
	if (m_priming && m_bufferedFrames >= m_targetPrebufferFrames)
	{
		m_priming = false;
		m_needFadeIn = true;
	}
}

std::size_t RDSAudioPlayer::popPcmStereo24k(std::int16_t *destination, std::size_t requestedFrames)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_priming || m_bufferedFrames == 0U)
		return 0U;
	const std::size_t toRead = (std::min)(requestedFrames, m_bufferedFrames);
	const std::size_t firstPart = (std::min)(toRead, REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES - m_readIndex);
	std::memcpy(
		destination,
		m_ring.data() + m_readIndex * 2U,
		firstPart * 2U * sizeof(std::int16_t));
	const std::size_t secondPart = toRead - firstPart;
	if (secondPart > 0U)
	{
		std::memcpy(
			destination + firstPart * 2U,
			m_ring.data(),
			secondPart * 2U * sizeof(std::int16_t));
	}
	if (m_needFadeIn && toRead > 0U)
	{
		const std::size_t fadeFrames = (std::min<std::size_t>)(toRead, 48U);
		for (std::size_t k = 0; k < fadeFrames; ++k)
		{
			const double gain = static_cast<double>(k + 1U) / static_cast<double>(fadeFrames);
			destination[k * 2U] = ClampSample(static_cast<int>(std::lround(destination[k * 2U] * gain)));
			destination[k * 2U + 1U] = ClampSample(static_cast<int>(std::lround(destination[k * 2U + 1U] * gain)));
		}
		m_needFadeIn = false;
	}
	m_readIndex = (m_readIndex + toRead) % REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES;
	m_bufferedFrames -= toRead;
	if (toRead < requestedFrames)
	{
		m_priming = true;
		m_cleanFramesSinceUnderrun = 0;
		m_targetPrebufferFrames = (std::min)(
			REMOTE_AUDIO_CLIENT_MAX_PREBUFFER_FRAMES,
			m_targetPrebufferFrames + ADAPTIVE_PREBUFFER_STEP_UP_FRAMES);
	}
	else
	{
		m_cleanFramesSinceUnderrun += toRead;
		if (m_cleanFramesSinceUnderrun >= ADAPTIVE_STABLE_WINDOW_FRAMES)
		{
			m_cleanFramesSinceUnderrun = 0;
			if (m_targetPrebufferFrames > REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES)
			{
				const std::size_t next = m_targetPrebufferFrames > ADAPTIVE_PREBUFFER_STEP_DOWN_FRAMES
					? m_targetPrebufferFrames - ADAPTIVE_PREBUFFER_STEP_DOWN_FRAMES
					: REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES;
				m_targetPrebufferFrames = (std::max)(REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES, next);
			}
		}
	}
	return toRead;
}

void RDSAudioPlayer::renderThreadMain(HANDLE readyEvent, std::wstring *initError, bool *initOk)
{
	const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool comInitialized = SUCCEEDED(comHr);
	if (!comInitialized && comHr != RPC_E_CHANGED_MODE)
	{
		*initError = L"initfail";
		*initOk = false;
		SetEvent(readyEvent);
		return;
	}

	Microsoft::WRL::ComPtr<IAudioClient> audioClient;
	Microsoft::WRL::ComPtr<IAudioRenderClient> renderClient;
	CoTaskMemWaveFormat mixFormat;
	WasapiSampleFormat sampleFormat = WasapiSampleFormat::Unsupported;
	UINT32 bufferFrames = 0;

	HRESULT hr = OpenRenderClient(&audioClient, &renderClient, &mixFormat, &sampleFormat, &bufferFrames);
	if (FAILED(hr))
	{
		*initError = ClassifyWasapiError(hr);
		*initOk = false;
		SetEvent(readyEvent);
		if (comInitialized)
			CoUninitialize();
		return;
	}

	m_running.store(true, std::memory_order_release);
	*initOk = true;
	SetEvent(readyEvent);

	std::vector<std::int16_t> pulled24k;
	std::vector<std::int16_t> resampledOut;
	double resamplePhase = 0.0;
	std::int16_t prevLeft = 0;
	std::int16_t prevRight = 0;
	bool hasPrev = false;

	while (WaitForSingleObject(m_stopEvent, WORKER_POLL_INTERVAL_MS) == WAIT_TIMEOUT)
	{
		if (!audioClient || !renderClient)
		{
			if (WaitForSingleObject(m_stopEvent, DEVICE_REOPEN_DELAY_MS) != WAIT_TIMEOUT)
				break;
			hr = OpenRenderClient(&audioClient, &renderClient, &mixFormat, &sampleFormat, &bufferFrames);
			if (FAILED(hr))
				continue;
			resampledOut.clear();
			resamplePhase = 0.0;
			hasPrev = false;
		}
		UINT32 padding = 0;
		hr = audioClient->GetCurrentPadding(&padding);
		if (FAILED(hr))
		{
			renderClient.Reset();
			audioClient.Reset();
			continue;
		}
		// Keep up to ~45 ms queued in WASAPI so playback rides over scheduler & RDP burst jitter smoothly.
		const UINT32 desiredQueued = static_cast<UINT32>((mixFormat.ptr->nSamplesPerSec * 45UL) / 1000UL);
		const UINT32 targetQueued = (std::min)(
			bufferFrames,
			(std::max)(UINT32{128U}, desiredQueued));
		if (padding >= targetQueued)
			continue;
		const UINT32 framesNeeded = targetQueued - padding;
		const std::uint32_t deviceRate = mixFormat.ptr->nSamplesPerSec;
		while (resampledOut.size() / 2U < framesNeeded)
		{
			const std::size_t missingOut = framesNeeded - (resampledOut.size() / 2U);
			const std::size_t needIn = (std::max<std::size_t>)(
				64U,
				static_cast<std::size_t>(std::ceil(
					static_cast<double>(missingOut) * static_cast<double>(REMOTE_AUDIO_SAMPLE_RATE)
					/ static_cast<double>(deviceRate))) + 4U);
			pulled24k.resize(needIn * 2U);
			const std::size_t got = popPcmStereo24k(pulled24k.data(), needIn);
			if (got == 0U)
				break;
			ResampleStereoLinear(
				pulled24k.data(),
				got,
				REMOTE_AUDIO_SAMPLE_RATE,
				deviceRate,
				&resamplePhase,
				&prevLeft,
				&prevRight,
				&hasPrev,
				&resampledOut);
		}
		BYTE *buffer = nullptr;
		hr = renderClient->GetBuffer(framesNeeded, &buffer);
		if (FAILED(hr) || buffer == nullptr)
		{
			renderClient.Reset();
			audioClient.Reset();
			continue;
		}
		const std::size_t availableOut = resampledOut.size() / 2U;
		if (availableOut == 0U)
		{
			(void)renderClient->ReleaseBuffer(framesNeeded, AUDCLNT_BUFFERFLAGS_SILENT);
			continue;
		}
		const UINT32 activeFrames = static_cast<UINT32>((std::min<std::size_t>)(availableOut, framesNeeded));
		if (activeFrames < framesNeeded)
		{
			const std::size_t oldSamples = resampledOut.size();
			resampledOut.resize(static_cast<std::size_t>(framesNeeded) * 2U, 0);
			// Gentle fade-out on the last active frames before silence avoids audible clicks on underrun.
			const std::size_t fadeFrames = (std::min<std::size_t>)(activeFrames, 32U);
			for (std::size_t k = 0; k < fadeFrames; ++k)
			{
				const std::size_t idx = (activeFrames - fadeFrames + k) * 2U;
				const double gain = static_cast<double>(fadeFrames - 1U - k) / static_cast<double>(fadeFrames);
				resampledOut[idx] = ClampSample(static_cast<int>(std::lround(resampledOut[idx] * gain)));
				resampledOut[idx + 1U] = ClampSample(static_cast<int>(std::lround(resampledOut[idx + 1U] * gain)));
			}
			(void)oldSamples;
		}
		WriteStereoInt16ToOutput(resampledOut.data(), framesNeeded, mixFormat.ptr, sampleFormat, buffer);
		(void)renderClient->ReleaseBuffer(framesNeeded, 0);
		if (availableOut > framesNeeded)
		{
			const std::size_t remainingSamples = (availableOut - framesNeeded) * 2U;
			std::memmove(
				resampledOut.data(),
				resampledOut.data() + static_cast<std::size_t>(framesNeeded) * 2U,
				remainingSamples * sizeof(std::int16_t));
			resampledOut.resize(remainingSamples);
		}
		else
		{
			resampledOut.clear();
		}
	}

	if (audioClient)
		(void)audioClient->Stop();
	renderClient.Reset();
	audioClient.Reset();
	m_running.store(false, std::memory_order_release);
	if (comInitialized)
		CoUninitialize();
}
}
