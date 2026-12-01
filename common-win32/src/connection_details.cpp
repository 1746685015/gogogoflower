/*
 * File: connection_details.cpp
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Render measured link counters and sample the viewer only while details are open.
 * SPDX-License-Identifier: MIT
 */

#include "remote/connection_details.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>

#include "remote/connection_details_ids.h"

namespace
{
constexpr int SAMPLE_WIDTH = 64;
constexpr int SAMPLE_HEIGHT = 36;
constexpr UINT_PTR DETAILS_TIMER = 1;
constexpr UINT FRAME_SAMPLE_MS = 16;
constexpr UINT METRIC_PERIOD_MS = 1000;

std::wstring LoadDetailsText(HINSTANCE instance, UINT id)
{
	std::array<wchar_t, 192> buffer{};
	const int units = LoadStringW(instance, id, buffer.data(), static_cast<int>(buffer.size()));
	return std::wstring(buffer.data(), static_cast<std::size_t>(units));
}

std::wstring FormatMetric(double value, const wchar_t *unit)
{
	std::wostringstream output;
	output << std::fixed << std::setprecision(1) << value << unit;
	return output.str();
}
}

namespace remote
{
RDSConnectionDetails::~RDSConnectionDetails()
{
	close();
}

void RDSConnectionDetails::show(HWND owner, HINSTANCE instance,
	std::function<RDSConnectionCounters()> counters, std::function<HWND()> surface)
{
	if (m_dialog != nullptr)
	{
		SetForegroundWindow(m_dialog);
		return;
	}
	m_instance = instance;
	m_counters = std::move(counters);
	m_surface = std::move(surface);
	m_previous = m_counters();
	m_lastUpdate = GetTickCount64();
	m_lastViewer = nullptr;
	m_hasSignature = false;
	m_samples = 0;
	m_changedSamples = 0;
	m_dialog = CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_CONNECTION_METRICS), owner,
		dialogProcedure, reinterpret_cast<LPARAM>(this));
	if (m_dialog == nullptr)
		return;
	const auto unavailable = LoadDetailsText(instance, IDS_METRICS_UNAVAILABLE);
	for (const int control : {IDC_METRICS_TRANSPORT, IDC_METRICS_RTT, IDC_METRICS_LOSS,
		IDC_METRICS_FPS, IDC_METRICS_UPLOAD, IDC_METRICS_DOWNLOAD})
	{
		SetDlgItemTextW(m_dialog, control, unavailable.c_str());
	}
	SetTimer(m_dialog, DETAILS_TIMER, m_surface ? FRAME_SAMPLE_MS : METRIC_PERIOD_MS, nullptr);
	ShowWindow(m_dialog, SW_SHOW);
}

void RDSConnectionDetails::close()
{
	if (m_dialog != nullptr)
		DestroyWindow(m_dialog);
	releaseCapture();
}

INT_PTR CALLBACK RDSConnectionDetails::dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter)
{
	if (message == WM_INITDIALOG)
	{
		SetWindowLongPtrW(dialog, DWLP_USER, parameter);
		return TRUE;
	}
	auto *details = reinterpret_cast<RDSConnectionDetails *>(GetWindowLongPtrW(dialog, DWLP_USER));
	if (details == nullptr)
		return FALSE;
	if (message == WM_TIMER && word == DETAILS_TIMER)
	{
		details->updateMetrics();
		return TRUE;
	}
	if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(word) == IDCANCEL))
	{
		details->close();
		return TRUE;
	}
	if (message == WM_NCDESTROY)
	{
		details->m_dialog = nullptr;
		details->releaseCapture();
	}
	return FALSE;
}

void RDSConnectionDetails::updateMetrics()
{
	const HWND viewer = m_surface ? m_surface() : nullptr;
	if (viewer != m_lastViewer)
	{
		m_lastViewer = viewer;
		m_hasSignature = false;
		m_samples = 0;
		m_changedSamples = 0;
	}
	std::uint64_t signature = 0;
	if (sampleFrame(viewer, &signature))
	{
		++m_samples;
		if (m_hasSignature && m_lastSignature != signature)
			++m_changedSamples;
		m_lastSignature = signature;
		m_hasSignature = true;
	}
	else
	{
		m_hasSignature = false;
	}
	const auto tick = GetTickCount64();
	const auto elapsed = tick - m_lastUpdate;
	if (elapsed < METRIC_PERIOD_MS)
		return;
	const auto counters = m_counters();
	const auto unavailable = LoadDetailsText(m_instance, IDS_METRICS_UNAVAILABLE);
	const bool comparable = counters.transport == m_previous.transport;
	const bool measuredBytes = comparable && counters.hasByteCounters && m_previous.hasByteCounters
		&& counters.uploadBytes >= m_previous.uploadBytes && counters.downloadBytes >= m_previous.downloadBytes;
	const auto transport = LoadDetailsText(m_instance,
		counters.transport == RDSConnectionTransport::KcpConnectionTransport ? IDS_METRICS_KCP
		: (counters.transport == RDSConnectionTransport::TlsConnectionTransport ? IDS_METRICS_TLS : IDS_METRICS_OFFLINE));
	const auto rtt = counters.rttMilliseconds >= 0 ? std::to_wstring(counters.rttMilliseconds) + L" ms" : unavailable;
	const double period = static_cast<double>(elapsed);
	const auto upload = measuredBytes
		? FormatMetric(static_cast<double>(counters.uploadBytes - m_previous.uploadBytes) * 8.0 / period, L" kbps")
		: unavailable;
	const auto download = measuredBytes
		? FormatMetric(static_cast<double>(counters.downloadBytes - m_previous.downloadBytes) * 8.0 / period, L" kbps")
		: unavailable;
	auto loss = unavailable;
	if (comparable && counters.lossDenominator > m_previous.lossDenominator
		&& counters.lossNumerator >= m_previous.lossNumerator)
	{
		const double numerator = static_cast<double>(counters.lossNumerator - m_previous.lossNumerator);
		const double denominator = static_cast<double>(counters.lossDenominator - m_previous.lossDenominator);
		loss = FormatMetric((std::min)(100.0, numerator * 100.0 / denominator), L" %");
	}
	const auto fps = m_samples >= 2 ? FormatMetric(m_changedSamples * 1000.0 / period, L" fps") : unavailable;
	SetDlgItemTextW(m_dialog, IDC_METRICS_TRANSPORT, transport.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_RTT, rtt.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_LOSS, loss.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_FPS, fps.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_UPLOAD, upload.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_DOWNLOAD, download.c_str());
	m_previous = counters;
	m_lastUpdate = tick;
	m_samples = 0;
	m_changedSamples = 0;
}

bool RDSConnectionDetails::sampleFrame(HWND viewer, std::uint64_t *signature)
{
	if (viewer == nullptr || !IsWindowVisible(viewer) || IsIconic(GetAncestor(viewer, GA_ROOT)))
		return false;
	RECT bounds{};
	if (!GetClientRect(viewer, &bounds) || bounds.right <= 0 || bounds.bottom <= 0)
		return false;
	const HDC source = GetDC(viewer);
	if (source == nullptr)
		return false;
	if (m_capture == nullptr)
	{
		BITMAPINFO info{};
		info.bmiHeader.biSize = sizeof(info.bmiHeader);
		info.bmiHeader.biWidth = SAMPLE_WIDTH;
		info.bmiHeader.biHeight = -SAMPLE_HEIGHT;
		info.bmiHeader.biPlanes = 1;
		info.bmiHeader.biBitCount = 32;
		void *pixels = nullptr;
		m_capture = CreateCompatibleDC(source);
		m_bitmap = CreateDIBSection(source, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
		if (m_capture != nullptr && m_bitmap != nullptr)
		{
			m_previousBitmap = SelectObject(m_capture, m_bitmap);
			if (m_previousBitmap != nullptr && m_previousBitmap != HGDI_ERROR)
			{
				m_pixels = static_cast<const std::uint8_t *>(pixels);
				SetStretchBltMode(m_capture, COLORONCOLOR);
			}
			else
			{
				m_previousBitmap = nullptr;
				releaseCapture();
			}
		}
		else
		{
			releaseCapture();
		}
	}
	const bool sampled = m_pixels != nullptr && StretchBlt(m_capture, 0, 0, SAMPLE_WIDTH, SAMPLE_HEIGHT,
		source, 0, 0, bounds.right, bounds.bottom, SRCCOPY) != FALSE;
	ReleaseDC(viewer, source);
	if (!sampled)
		return false;
	GdiFlush();
	std::uint64_t hash = 14695981039346656037ULL;
	for (std::size_t offset = 0; offset < SAMPLE_WIDTH * SAMPLE_HEIGHT * 4; offset += 4)
	{
		hash = (hash ^ m_pixels[offset]) * 1099511628211ULL;
		hash = (hash ^ m_pixels[offset + 1]) * 1099511628211ULL;
		hash = (hash ^ m_pixels[offset + 2]) * 1099511628211ULL;
	}
	*signature = hash;
	return true;
}

void RDSConnectionDetails::releaseCapture()
{
	if (m_capture != nullptr && m_previousBitmap != nullptr)
		SelectObject(m_capture, m_previousBitmap);
	if (m_bitmap != nullptr)
		DeleteObject(m_bitmap);
	if (m_capture != nullptr)
		DeleteDC(m_capture);
	m_previousBitmap = nullptr;
	m_bitmap = nullptr;
	m_capture = nullptr;
	m_pixels = nullptr;
}
}
