/*
 * File: connection_details.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Display live connection statistics and sampled visual refresh.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_CONNECTION_DETAILS_H_
#define REMOTE_CONNECTION_DETAILS_H_

#include <windows.h>

#include <functional>

#include "remote/connection_counters.h"

namespace remote
{
class RDSConnectionDetails
{
public:
	RDSConnectionDetails() = default;
	~RDSConnectionDetails();
	void show(HWND owner, HINSTANCE instance, std::function<RDSConnectionCounters()> counters,
		std::function<HWND()> surface);
	void close();
	HWND handle() const { return m_dialog; }

private:
	RDSConnectionDetails(const RDSConnectionDetails &) = delete;
	RDSConnectionDetails &operator=(const RDSConnectionDetails &) = delete;

	static INT_PTR CALLBACK dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter);
	void updateMetrics();
	bool sampleFrame(HWND viewer, std::uint64_t *signature);
	void releaseCapture();

	HWND m_dialog = nullptr;
	HINSTANCE m_instance = nullptr;
	HDC m_capture = nullptr;
	HBITMAP m_bitmap = nullptr;
	HGDIOBJ m_previousBitmap = nullptr;
	const std::uint8_t *m_pixels = nullptr;
	HWND m_lastViewer = nullptr;
	std::uint64_t m_lastSignature = 0;
	bool m_hasSignature = false;
	unsigned int m_samples = 0;
	unsigned int m_changedSamples = 0;
	bool m_useFallbackSampling = false;
	unsigned int m_zeroPaintActiveTicks = 0;
	ULONGLONG m_lastUpdate = 0;
	RDSConnectionCounters m_previous{};
	std::function<RDSConnectionCounters()> m_counters;
	std::function<HWND()> m_surface;
};
}

#endif // REMOTE_CONNECTION_DETAILS_H_
