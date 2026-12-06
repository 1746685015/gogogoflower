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
constexpr int SAMPLE_GRID_COLS = 2;
constexpr int SAMPLE_GRID_ROWS = 2;
constexpr int SAMPLE_TILE_SIZE = 8;
constexpr int SAMPLE_WIDTH = SAMPLE_GRID_COLS * SAMPLE_TILE_SIZE;
constexpr int SAMPLE_HEIGHT = SAMPLE_GRID_ROWS * SAMPLE_TILE_SIZE;
constexpr UINT_PTR DETAILS_TIMER = 1;
constexpr UINT FALLBACK_SAMPLE_MS = 33;
constexpr UINT METRIC_PERIOD_MS = 1000;
constexpr double ACTIVE_VIDEO_KBPS_THRESHOLD = 32.0;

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
		SetWindowPos(m_dialog, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		ShowWindow(m_dialog, SW_SHOWNOACTIVATE);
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
	m_useFallbackSampling = static_cast<bool>(m_surface) && !m_previous.hasViewerPaintCounter;
	m_zeroPaintActiveTicks = 0;
	m_dialog = CreateDialogParamW(instance, MAKEINTRESOURCEW(IDD_CONNECTION_METRICS), owner,
		dialogProcedure, reinterpret_cast<LPARAM>(this));
	if (m_dialog == nullptr)
		return;
	const auto unavailable = LoadDetailsText(instance, IDS_METRICS_UNAVAILABLE);
	for (const int control : {IDC_METRICS_TRANSPORT, IDC_METRICS_RTT, IDC_METRICS_LOSS,
		IDC_METRICS_FPS, IDC_METRICS_UPLOAD, IDC_METRICS_DOWNLOAD, IDC_METRICS_CHANNEL_LAG,
		IDC_METRICS_QUEUE, IDC_METRICS_HOST_MODE})
	{
		SetDlgItemTextW(m_dialog, control, unavailable.c_str());
	}
	if (owner != nullptr)
	{
		RECT ownerRect{};
		RECT dialogRect{};
		MONITORINFO monitor{};
		monitor.cbSize = sizeof(monitor);
		if (GetWindowRect(owner, &ownerRect) && GetWindowRect(m_dialog, &dialogRect)
			&& GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor))
		{
			const int width = dialogRect.right - dialogRect.left;
			const int height = dialogRect.bottom - dialogRect.top;
			const RECT &work = monitor.rcWork;
			// Prefer docking outside the right edge of the viewer window so the remote desktop stays unobstructed;
			// otherwise place neatly at the bottom-right corner rather than covering the top-left work area.
			int targetX = ownerRect.right + 8;
			int targetY = ownerRect.top;
			if (targetX + width > work.right)
			{
				targetX = ownerRect.right - width - 16;
				targetY = ownerRect.bottom - height - 32;
			}
			targetX = (std::max)(static_cast<int>(work.left), (std::min)(targetX, static_cast<int>(work.right) - width));
			targetY = (std::max)(static_cast<int>(work.top), (std::min)(targetY, static_cast<int>(work.bottom) - height));
			SetWindowPos(m_dialog, nullptr, targetX, targetY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
		}
	}
	SetTimer(m_dialog, DETAILS_TIMER, m_useFallbackSampling ? FALLBACK_SAMPLE_MS : METRIC_PERIOD_MS, nullptr);
	ShowWindow(m_dialog, SW_SHOWNOACTIVATE);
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
		m_zeroPaintActiveTicks = 0;
	}
	if (m_useFallbackSampling)
	{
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
	const double downKbps = measuredBytes
		? static_cast<double>(counters.downloadBytes - m_previous.downloadBytes) * 8.0 / period
		: 0.0;
	const auto upload = measuredBytes
		? FormatMetric(static_cast<double>(counters.uploadBytes - m_previous.uploadBytes) * 8.0 / period, L" kbps")
		: unavailable;
	const auto download = measuredBytes
		? FormatMetric(downKbps, L" kbps")
		: unavailable;
	auto loss = unavailable;
	if (comparable && counters.lossDenominator > m_previous.lossDenominator
		&& counters.lossNumerator >= m_previous.lossNumerator)
	{
		const double numerator = static_cast<double>(counters.lossNumerator - m_previous.lossNumerator);
		const double denominator = static_cast<double>(counters.lossDenominator - m_previous.lossDenominator);
		loss = FormatMetric((std::min)(100.0, numerator * 100.0 / denominator), L" %");
	}
	const bool hasPaintDelta = comparable
		&& counters.hasViewerPaintCounter && m_previous.hasViewerPaintCounter
		&& counters.viewerPaintFrames >= m_previous.viewerPaintFrames;
	const std::uint64_t paintDelta = hasPaintDelta
		? (counters.viewerPaintFrames - m_previous.viewerPaintFrames)
		: 0ULL;
	if (hasPaintDelta && paintDelta > 0ULL)
	{
		m_zeroPaintActiveTicks = 0;
	}
	else if (hasPaintDelta && measuredBytes && downKbps > ACTIVE_VIDEO_KBPS_THRESHOLD)
	{
		if (m_zeroPaintActiveTicks < 10U)
			++m_zeroPaintActiveTicks;
	}
	else if (counters.hasViewerPaintCounter)
	{
		m_zeroPaintActiveTicks = 0;
	}
	const bool wantFallbackSampling = static_cast<bool>(m_surface) && viewer != nullptr
		&& (!counters.hasViewerPaintCounter || m_zeroPaintActiveTicks >= 1U);
	std::wstring fps = unavailable;
	if (hasPaintDelta && (!m_useFallbackSampling || paintDelta > 0ULL))
		fps = FormatMetric(static_cast<double>(paintDelta) * 1000.0 / period, L" fps");
	else if (m_samples >= 2)
		fps = FormatMetric(m_changedSamples * 1000.0 / period, L" fps");
	if (wantFallbackSampling != m_useFallbackSampling)
	{
		m_useFallbackSampling = wantFallbackSampling;
		if (!m_useFallbackSampling)
		{
			m_hasSignature = false;
			releaseCapture();
		}
		SetTimer(m_dialog, DETAILS_TIMER,
			m_useFallbackSampling ? FALLBACK_SAMPLE_MS : METRIC_PERIOD_MS, nullptr);
	}
	auto channelLagText = unavailable;
	const bool waitingForEcho = counters.channelProbeWaitMilliseconds >= 350;
	if (waitingForEcho)
	{
		channelLagText = LoadDetailsText(m_instance, IDS_METRICS_PROBE_WAITING) + L" "
			+ std::to_wstring(counters.channelProbeWaitMilliseconds) + L" ms";
	}
	else if (counters.channelProbeTimedOut)
	{
		channelLagText = LoadDetailsText(m_instance, IDS_METRICS_PROBE_TIMEOUT);
	}
	if (counters.channelRttMilliseconds >= 0)
	{
		const auto lastRtt = std::to_wstring(counters.channelRttMilliseconds) + L" ms";
		if (waitingForEcho || counters.channelProbeTimedOut)
		{
			channelLagText += L" · " + LoadDetailsText(m_instance, IDS_METRICS_PROBE_LAST) + L" " + lastRtt;
		}
		else
		{
			channelLagText = lastRtt;
			if (counters.peakChannelRttMilliseconds > counters.channelRttMilliseconds)
			{
				channelLagText += L" · " + LoadDetailsText(m_instance, IDS_METRICS_PROBE_PEAK) + L" "
					+ std::to_wstring(counters.peakChannelRttMilliseconds) + L" ms";
			}
		}
	}
	auto queueText = unavailable;
	if (counters.transport == RDSConnectionTransport::KcpConnectionTransport)
	{
		const double recvKb = static_cast<double>(counters.pendingReceiveBytes) / 1024.0;
		const std::wstring recvText = counters.kcpReceiveQueueBytes >= 1024U
			? (FormatMetric(recvKb, L"") + L"+" + FormatMetric(static_cast<double>(counters.kcpReceiveQueueBytes) / 1024.0, L" KB"))
			: FormatMetric(recvKb, L" KB");
		if (counters.hostQueueMilliseconds >= 0)
		{
			queueText = L"对端发送 " + std::to_wstring(counters.hostQueueMilliseconds) + L" ms ("
				+ std::to_wstring(counters.hostPendingKb) + L" KB) · 本地接收 "
				+ recvText;
		}
		else
		{
			int estimatedMs = counters.sendQueueMilliseconds >= 0 ? counters.sendQueueMilliseconds : 0;
			if (counters.pendingReceiveBytes > 0 && measuredBytes)
			{
				const double downBytesPerSec = static_cast<double>(counters.downloadBytes - m_previous.downloadBytes) * 1000.0 / period;
				if (downBytesPerSec > 1024.0)
				{
					const int recvMs = static_cast<int>((static_cast<double>(counters.pendingReceiveBytes) * 1000.0) / downBytesPerSec);
					estimatedMs = (std::max)(estimatedMs, recvMs);
				}
			}
			queueText = std::to_wstring(estimatedMs) + L" ms（本地接收缓存 " + recvText + L"）";
		}
		if (counters.clientBridgeBlockedMs >= 50)
			queueText += L" · 渲染阻塞 " + std::to_wstring(counters.clientBridgeBlockedMs) + L" ms";
	}
	const auto hostModeText = !counters.hostDisplaySummary.empty()
		? counters.hostDisplaySummary
		: unavailable;
	SetDlgItemTextW(m_dialog, IDC_METRICS_TRANSPORT, transport.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_RTT, rtt.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_LOSS, loss.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_FPS, fps.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_UPLOAD, upload.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_DOWNLOAD, download.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_CHANNEL_LAG, channelLagText.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_QUEUE, queueText.c_str());
	SetDlgItemTextW(m_dialog, IDC_METRICS_HOST_MODE, hostModeText.c_str());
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
	// Sample a 2x2 grid of tiny 8x8 1:1 BitBlt tiles (1 KB total, no GdiFlush) instead of a full-screen
	// StretchBlt (8.3 MB at 1080p) so opening Connection Details never contends with mstscax GDI painting.
	const int tileW = (std::min)(SAMPLE_TILE_SIZE, static_cast<int>(bounds.right));
	const int tileH = (std::min)(SAMPLE_TILE_SIZE, static_cast<int>(bounds.bottom));
	const int maxSrcX = (std::max)(0, static_cast<int>(bounds.right) - tileW);
	const int maxSrcY = (std::max)(0, static_cast<int>(bounds.bottom) - tileH);
	bool sampled = (m_pixels != nullptr && tileW > 0 && tileH > 0);
	for (int row = 0; sampled && row < SAMPLE_GRID_ROWS; ++row)
	{
		const int srcY = (maxSrcY * (2 * row + 1)) / (2 * SAMPLE_GRID_ROWS);
		for (int col = 0; sampled && col < SAMPLE_GRID_COLS; ++col)
		{
			const int srcX = (maxSrcX * (2 * col + 1)) / (2 * SAMPLE_GRID_COLS);
			sampled = BitBlt(
				m_capture,
				col * SAMPLE_TILE_SIZE,
				row * SAMPLE_TILE_SIZE,
				tileW,
				tileH,
				source,
				srcX,
				srcY,
				SRCCOPY) != FALSE;
		}
	}
	ReleaseDC(viewer, source);
	if (!sampled)
		return false;
	std::uint64_t hash = 14695981039346656037ULL;
	for (int row = 0; row < SAMPLE_GRID_ROWS; ++row)
	{
		for (int dy = 0; dy < tileH; ++dy)
		{
			const std::size_t rowBase = static_cast<std::size_t>(row * SAMPLE_TILE_SIZE + dy) * SAMPLE_WIDTH;
			for (int col = 0; col < SAMPLE_GRID_COLS; ++col)
			{
				const std::size_t tileBase = (rowBase + static_cast<std::size_t>(col * SAMPLE_TILE_SIZE)) * 4U;
				for (int dx = 0; dx < tileW; ++dx)
				{
					const std::size_t offset = tileBase + static_cast<std::size_t>(dx) * 4U;
					hash = (hash ^ m_pixels[offset]) * 1099511628211ULL;
					hash = (hash ^ m_pixels[offset + 1]) * 1099511628211ULL;
					hash = (hash ^ m_pixels[offset + 2]) * 1099511628211ULL;
				}
			}
		}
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
