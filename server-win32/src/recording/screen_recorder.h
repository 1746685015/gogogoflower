/*
 * File: screen_recorder.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Define a visible, user-authorized desktop recording task.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_RECORDING_SCREEN_RECORDER_H_
#define SERVER_WIN32_RECORDING_SCREEN_RECORDER_H_

#include <windows.h>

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
		unsigned int framesPerSecond = 5);
	HRESULT stop();
	bool isRecording() const;

private:
	RDSScreenRecorder(const RDSScreenRecorder &) = delete;
	RDSScreenRecorder &operator=(const RDSScreenRecorder &) = delete;

	std::unique_ptr<RDSRecorderData> m_data;
};
}

#endif // SERVER_WIN32_RECORDING_SCREEN_RECORDER_H_
