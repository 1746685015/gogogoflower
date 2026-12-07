/*
 * File: remote_audio_engine.h
 * Purpose: Provide pure C++ IMA-ADPCM 4:1 audio codec, stereo linear resampling, WASAPI loopback capture, and WASAPI playback.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_REMOTE_AUDIO_ENGINE_H_
#define REMOTE_REMOTE_AUDIO_ENGINE_H_

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace remote
{
constexpr std::uint32_t REMOTE_AUDIO_SAMPLE_RATE = 24000U;
constexpr std::uint32_t REMOTE_AUDIO_CHANNELS = 2U;
// 15 ms @ 24 kHz stereo = 360 frames -> 10 B header + 359 B IMA-ADPCM = 369 B raw
// -> exact 492 Base64 ASCII chars -> 493 wchar_t (986 B <= CONST_MAX_CHANNEL_MESSAGE_SIZE 1024 B).
constexpr std::size_t REMOTE_AUDIO_PACKET_FRAMES = 360U;
constexpr std::size_t REMOTE_AUDIO_PACKET_HEADER_BYTES = 10U;
constexpr std::size_t REMOTE_AUDIO_PACKET_BYTES =
	REMOTE_AUDIO_PACKET_HEADER_BYTES + (REMOTE_AUDIO_PACKET_FRAMES - 1U);
constexpr std::size_t REMOTE_AUDIO_HOST_MAX_QUEUED_PACKETS = 48U;     // 720 ms cap (survives RDP video bursts)
constexpr std::size_t REMOTE_AUDIO_CLIENT_MAX_BUFFER_FRAMES = 43200U; // 1800 ms ring cap
constexpr std::size_t REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES = 1800U;   // 75 ms baseline pre-buffer
constexpr std::size_t REMOTE_AUDIO_CLIENT_MAX_PREBUFFER_FRAMES = 15600U; // 650 ms adaptive jitter ceiling

struct RDSImaAdpcmState
{
	std::int16_t stepIndexLeft = 0;
	std::int16_t stepIndexRight = 0;
	std::uint16_t sequence = 0;
};

bool EncodeImaAdpcmStereoPacket(
	const std::int16_t *interleavedStereo,
	std::size_t frameCount,
	RDSImaAdpcmState *state,
	std::vector<std::uint8_t> *packet);

bool DecodeImaAdpcmStereoPacket(
	const std::uint8_t *packet,
	std::size_t length,
	std::vector<std::int16_t> *interleavedStereo,
	std::uint16_t *sequence = nullptr);

void ResampleStereoLinear(
	const std::int16_t *source,
	std::size_t sourceFrames,
	std::uint32_t sourceRate,
	std::uint32_t targetRate,
	double *phase,
	std::int16_t *previousLeft,
	std::int16_t *previousRight,
	bool *hasPrevious,
	std::vector<std::int16_t> *output);

class RDSAudioLoopbackCapturer final
{
public:
	using WakeCallback = std::function<void()>;

	RDSAudioLoopbackCapturer() = default;
	~RDSAudioLoopbackCapturer();

	bool start(WakeCallback onPacketReady, std::wstring *errorCode = nullptr);
	void stop();
	bool isRunning() const;
	bool popPacket(std::vector<std::uint8_t> *packet);
	std::wstring lastErrorCode() const;

private:
	RDSAudioLoopbackCapturer(const RDSAudioLoopbackCapturer &) = delete;
	RDSAudioLoopbackCapturer &operator=(const RDSAudioLoopbackCapturer &) = delete;

	void captureThreadMain(HANDLE readyEvent, std::wstring *initError, bool *initOk);
	void enqueuePacket(std::vector<std::uint8_t> &&packet);

	mutable std::mutex m_mutex;
	std::deque<std::vector<std::uint8_t>> m_queue;
	std::wstring m_lastErrorCode;
	WakeCallback m_onPacketReady;
	HANDLE m_stopEvent = nullptr;
	std::thread m_thread;
	std::atomic<bool> m_running{false};
};

class RDSAudioPlayer final
{
public:
	RDSAudioPlayer() = default;
	~RDSAudioPlayer();

	bool start(std::wstring *errorCode = nullptr);
	void stop();
	bool isRunning() const;
	void pushPcmStereo24k(const std::int16_t *interleavedStereo, std::size_t frameCount);

private:
	RDSAudioPlayer(const RDSAudioPlayer &) = delete;
	RDSAudioPlayer &operator=(const RDSAudioPlayer &) = delete;

	void renderThreadMain(HANDLE readyEvent, std::wstring *initError, bool *initOk);
	std::size_t popPcmStereo24k(std::int16_t *destination, std::size_t requestedFrames);

	mutable std::mutex m_mutex;
	std::vector<std::int16_t> m_ring;
	std::size_t m_readIndex = 0;
	std::size_t m_bufferedFrames = 0;
	std::size_t m_targetPrebufferFrames = REMOTE_AUDIO_CLIENT_PREBUFFER_FRAMES;
	std::size_t m_cleanFramesSinceUnderrun = 0;
	bool m_priming = true;
	bool m_needFadeIn = false;
	HANDLE m_stopEvent = nullptr;
	std::thread m_thread;
	std::atomic<bool> m_running{false};
};
}

#endif // REMOTE_REMOTE_AUDIO_ENGINE_H_
