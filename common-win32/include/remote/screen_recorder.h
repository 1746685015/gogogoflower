/*
 * File: screen_recorder.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Define a visible, user-authorized desktop/viewer recording task.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SCREEN_RECORDER_H_
#define REMOTE_SCREEN_RECORDER_H_

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace remote
{
class RDSScreenRecorder
{
public:
	struct RDSRecorderData;

	RDSScreenRecorder();
	~RDSScreenRecorder();

	HRESULT start(
		const std::wstring &path,
		const RECT &captureBounds,
		unsigned int framesPerSecond = 5,
		bool compress = false,
		HWND trackWindow = nullptr,
		bool enableAudio = false);
	void pushAudioPcm(const std::int16_t *interleavedStereo24k, std::size_t frameCount);
	HRESULT stop();
	bool isRecording() const;
	bool isAudioEnabled() const;

private:
	RDSScreenRecorder(const RDSScreenRecorder &) = delete;
	RDSScreenRecorder &operator=(const RDSScreenRecorder &) = delete;

	std::unique_ptr<RDSRecorderData> m_data;
};
}

#endif // REMOTE_SCREEN_RECORDER_H_
