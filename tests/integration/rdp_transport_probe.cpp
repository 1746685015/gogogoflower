/*
 * File: rdp_transport_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify RDP Sharing can exchange protocol bytes through the Relay transport stream.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "rdp/rdp_sharing_probe.h"
#include "rdp/rdp_viewer_probe.h"
#include "remote/com_apartment.h"
#include "remote/file_task_controller.h"
#include "remote/invitation_xml.h"
#include "remote/kcp_udp_session.h"
#include "remote/loopback_bridge.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_connection.h"
#include "remote/transport_readiness.h"

namespace
{
class RDSRdpRelayObserver final
	: public remote::IRDSRelayConnectionObserver
	, public remote::IRDSRelayInvitationObserver
	, public remote::IRDSRelayDataOfferObserver
	, public remote::IRDSRelayTaskObserver
{
public:
	RDSRdpRelayObserver();
	virtual ~RDSRdpRelayObserver() override;

	virtual void onRelayEvent(const remote::RDSRelayEvent &event) override;
	virtual void onRelayInvitation(
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) override;
	virtual void onRelayDataOffer(
		const remote::RDSRelaySessionId &sessionId,
		const remote::RDSDataOffer &offer) override;
	virtual void onRelayTaskMessage(
		remote::RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) override;
	bool getDataOffer(remote::RDSDataOffer *offer) const;
	std::vector<std::uint8_t> readyMessage(remote::RDSRelayMessageType type) const;
	bool isPaired() const;
	bool hasFailed() const;
	bool hasInvitation() const;
	unsigned int resetCount() const;
	remote::RDSRelaySessionId sessionId() const;
	std::vector<std::uint8_t> takeInvitation();
	void attachFiles(remote::RDSFileTaskController *files);
	void stopFiles();
	HRESULT offerFile(const std::wstring &path);
	HRESULT pollFiles();
	bool outgoingFileVerified() const;

private:
	std::atomic<bool> m_paired;
	std::atomic<bool> m_failed;
	std::atomic<unsigned int> m_resets;
	mutable std::mutex m_mutex;
	std::vector<std::uint8_t> m_invitation;
	remote::RDSRelaySessionId m_sessionId;
	remote::RDSDataOffer m_offer;
	bool m_hasOffer;
	std::map<remote::RDSRelayMessageType, std::vector<std::uint8_t>> m_readyMessages;
	std::mutex m_fileMutex;
	remote::RDSFileTaskController *m_files;
	std::atomic<bool> m_outgoingFileVerified;
};

RDSRdpRelayObserver::RDSRdpRelayObserver()
	: m_paired(false)
	, m_failed(false)
	, m_resets(0)
	, m_mutex()
	, m_invitation()
	, m_sessionId()
	, m_offer()
	, m_hasOffer(false)
	, m_readyMessages()
	, m_fileMutex()
	, m_files(nullptr)
	, m_outgoingFileVerified(false)
{
}

void RDSRdpRelayObserver::onRelayInvitation(
	const remote::RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (sessionId == m_sessionId)
		m_invitation = invitation;
}

RDSRdpRelayObserver::~RDSRdpRelayObserver() = default;

void RDSRdpRelayObserver::onRelayDataOffer(
	const remote::RDSRelaySessionId &sessionId,
	const remote::RDSDataOffer &offer)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_sessionId = sessionId;
	m_offer = offer;
	m_hasOffer = true;
}

void RDSRdpRelayObserver::onRelayTaskMessage(
	remote::RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const remote::RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	const bool fileMessage = messageType == remote::RDSRelayMessageType::FileOfferRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileAcceptRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileChunkRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileAckRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileFinishRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileVerifyRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == remote::RDSRelayMessageType::TaskErrorRelayMessageType;
	if (fileMessage)
	{
		std::lock_guard<std::mutex> fileLock(m_fileMutex);
		std::wstring status;
		const HRESULT result = m_files != nullptr && sessionId == this->sessionId()
			? m_files->handleMessage(messageType, requestId, payload, &status) : E_UNEXPECTED;
		if (FAILED(result))
		{
			std::wcerr << L"Concurrent file message failed, type=" << static_cast<int>(messageType)
				<< L", HRESULT=" << static_cast<unsigned long>(result) << L".\n";
			m_failed.store(true);
		}
		else if (messageType == remote::RDSRelayMessageType::FileVerifyRelayMessageType)
		{
			m_outgoingFileVerified.store(true);
		}
		return;
	}
	std::lock_guard<std::mutex> lock(m_mutex);
	if ((messageType != remote::RDSRelayMessageType::TransportReadyRelayMessageType
			&& messageType != remote::RDSRelayMessageType::ViewerReadyRelayMessageType
			&& messageType != remote::RDSRelayMessageType::StreamingRelayMessageType
			&& messageType != remote::RDSRelayMessageType::DataLeaseRelayMessageType)
		|| (messageType != remote::RDSRelayMessageType::DataLeaseRelayMessageType
			&& requestId != remote::TRANSPORT_READY_REQUEST_ID) || sessionId != m_sessionId)
	{
		m_failed.store(true);
		return;
	}
	m_readyMessages[messageType] = payload;
}

void RDSRdpRelayObserver::attachFiles(remote::RDSFileTaskController *files)
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	m_files = files;
}

void RDSRdpRelayObserver::stopFiles()
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	if (m_files != nullptr)
		m_files->stop();
	m_files = nullptr;
}

HRESULT RDSRdpRelayObserver::offerFile(const std::wstring &path)
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	std::wstring status;
	return m_files != nullptr ? m_files->offerFile(path, &status) : E_UNEXPECTED;
}

HRESULT RDSRdpRelayObserver::pollFiles()
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	std::wstring status;
	return m_files != nullptr ? m_files->pollPreparation(&status) : S_FALSE;
}

bool RDSRdpRelayObserver::outgoingFileVerified() const
{
	return m_outgoingFileVerified.load();
}

class RDSProbeFileScope final
{
public:
	explicit RDSProbeFileScope(RDSRdpRelayObserver *observer)
		: m_observer(observer)
	{
	}

	~RDSProbeFileScope()
	{
		m_observer->stopFiles();
	}

private:
	RDSProbeFileScope(const RDSProbeFileScope &) = delete;
	RDSProbeFileScope &operator=(const RDSProbeFileScope &) = delete;
	RDSRdpRelayObserver *m_observer;
};

bool WriteProbeFile(const std::wstring &path, std::uint64_t length, std::uint8_t seed)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	std::array<std::uint8_t, 64 * 1024> buffer{};
	for (std::size_t index = 0; index < buffer.size(); ++index)
		buffer[index] = static_cast<std::uint8_t>(index * 17 + seed);
	bool success = true;
	while (length != 0)
	{
		const DWORD count = static_cast<DWORD>((std::min<std::uint64_t>)(length, buffer.size()));
		DWORD written = 0;
		if (!WriteFile(file, buffer.data(), count, &written, nullptr) || written != count)
		{
			success = false;
			break;
		}
		length -= written;
	}
	CloseHandle(file);
	return success;
}

bool RDSRdpRelayObserver::getDataOffer(remote::RDSDataOffer *offer) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (offer == nullptr || !m_hasOffer)
		return false;
	*offer = m_offer;
	return true;
}

std::vector<std::uint8_t> RDSRdpRelayObserver::readyMessage(remote::RDSRelayMessageType type) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto message = m_readyMessages.find(type);
	return message == m_readyMessages.end() ? std::vector<std::uint8_t>() : message->second;
}

void RDSRdpRelayObserver::onRelayEvent(const remote::RDSRelayEvent &event)
{
	if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_sessionId = event.sessionId;
		m_paired.store(true);
	}
	else if (event.type == remote::RDSRelayEventType::SessionResetRelayEventType)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_invitation.clear();
		m_readyMessages.clear();
		m_hasOffer = false;
		m_paired.store(false);
		m_resets.fetch_add(1);
	}
	else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
	{
		std::wcerr << L"Relay reported a probe error: " << event.message << L"\n";
		m_failed.store(true);
	}
	else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType
		&& !m_paired.load())
		m_failed.store(true);
}

bool RDSRdpRelayObserver::isPaired() const
{
	return m_paired.load();
}

bool RDSRdpRelayObserver::hasFailed() const
{
	return m_failed.load();
}

bool RDSRdpRelayObserver::hasInvitation() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return !m_invitation.empty();
}

unsigned int RDSRdpRelayObserver::resetCount() const
{
	return m_resets.load();
}

remote::RDSRelaySessionId RDSRdpRelayObserver::sessionId() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_sessionId;
}

std::vector<std::uint8_t> RDSRdpRelayObserver::takeInvitation()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	std::vector<std::uint8_t> invitation;
	invitation.swap(m_invitation);
	return invitation;
}

bool ParsePort(const wchar_t *text, std::uint16_t *port)
{
	if (text == nullptr || port == nullptr)
		return false;
	wchar_t *end = nullptr;
	const unsigned long parsedPort = std::wcstoul(text, &end, 10);
	if (end == text || *end != L'\0' || parsedPort == 0 || parsedPort > 65535)
		return false;
	*port = static_cast<std::uint16_t>(parsedPort);
	return true;
}

bool WaitWithMessages(
	const std::function<bool()> &completed,
	const std::function<bool()> &failed,
	std::chrono::seconds timeout)
{
	const std::chrono::steady_clock::time_point deadline =
		std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (completed())
			return true;
		if (failed())
			return false;

		MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
		MSG message = {};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	return completed();
}

constexpr COLORREF BASELINE_MARKER_COLOR = RGB(32, 216, 72);
constexpr COLORREF CONTRAST_MARKER_COLOR = RGB(224, 24, 192);
constexpr COLORREF BASELINE_FOOTER_COLOR = RGB(26, 72, 224);
constexpr COLORREF CONTRAST_FOOTER_COLOR = RGB(244, 156, 16);
constexpr UINT VISUAL_SAMPLE_DEADLINE_MS = 12000;
constexpr UINT VISUAL_BURST_DISPLAY_DEADLINE_MS = 30000;
constexpr unsigned int VISUAL_BURST_UPDATES = 24;
constexpr unsigned int VISUAL_BURST_INTERVAL_MS = 35;
constexpr LONG VISUAL_WINDOW_MARGIN = 20;

RECT VisualDocumentBounds(const RECT &work, bool document)
{
	const LONG width = document ? (std::min)(1280L, (work.right - work.left) * 3 / 5) : 280L;
	const LONG height = document ? (std::min)(900L, work.bottom - work.top - 2 * VISUAL_WINDOW_MARGIN) : 180L;
	const LONG left = work.left + VISUAL_WINDOW_MARGIN;
	const LONG top = work.top + VISUAL_WINDOW_MARGIN;
	return RECT{left, top, left + width, top + height};
}

void PaintDocumentPage(HDC context, const RECT &page, bool contrast, unsigned int scrollPosition)
{
	constexpr wchar_t DOCUMENT_LINES[2][3][72] = {
		{L"Remote desktop course report — Spring results",
			L"The quick brown fox jumps over the lazy dog. 0123456789.",
			L"Pairing, authentication, stream readiness, and viewer permissions."},
		{L"Project implementation notes — Summer results",
			L"Pack my box with five dozen liquor jugs. 9876543210.",
			L"Transport recovery, throughput, and desktop update response time."},
	};
	const int saved = SaveDC(context);
	const auto &lines = DOCUMENT_LINES[contrast ? 1U : 0U];
	SelectObject(context, GetStockObject(DEFAULT_GUI_FONT));
	SetBkMode(context, TRANSPARENT);
	RECT column = page;
	for (int columnIndex = 0; columnIndex < 2; ++columnIndex)
	{
		const LONG width = (page.right - page.left) / 2;
		column.left = page.left + columnIndex * width + 15;
		column.right = column.left + width - 30;
		column.top = page.top + static_cast<LONG>(scrollPosition % 21U);
		for (int row = 0; column.top + 24 < page.bottom - 20; ++row)
		{
			RECT line = column;
			line.bottom = line.top + 22;
			const COLORREF color = row % 5 == 0 ? RGB(23, 64, 150) : RGB(36, 38, 44);
			SetTextColor(context, color);
			const unsigned int lineIndex = (row + columnIndex + scrollPosition / 21U) % 3U;
			DrawTextW(context, lines[lineIndex], -1, &line,
				DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
			column.top += row % 5 == 0 ? 32 : 21;
		}
	}
	if (saved != 0)
		RestoreDC(context, saved);
}

// A raster figure changes the cost of exposing a document substantially compared
// with text alone. Use the same generated terrain data in every A/B run.
void PaintDocumentFigure(HDC context, const RECT &page, bool contrast, unsigned int scrollPosition)
{
	constexpr int WIDTH = 512;
	constexpr int HEIGHT = 768;
	constexpr int VISIBLE_ROWS = 288;
	static const auto pixels = []()
	{
		std::vector<std::uint32_t> terrain(WIDTH * HEIGHT);
		std::uint32_t noise = 1;
		for (int y = 0; y < HEIGHT; ++y)
		{
			for (int x = 0; x < WIDTH; ++x)
			{
				noise = noise * 1664525U + 1013904223U;
				const int altitude = static_cast<int>(80 + 32 * std::sin(x * 0.036 + y * 0.017)
					+ 24 * std::cos(y * 0.045) + 18 * std::sin((x + y) * 0.067));
				const int shade = static_cast<int>(noise >> 28U);
				const int red = altitude + 30 + shade;
				const int green = 204 - altitude / 2 + shade;
				const int blue = 218 - altitude + shade;
				terrain[y * WIDTH + x] = static_cast<std::uint32_t>((red << 16) | (green << 8) | blue);
			}
		}
		return terrain;
	}();
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = WIDTH;
	info.bmiHeader.biHeight = -HEIGHT;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	const int firstRow = static_cast<int>((scrollPosition + (contrast ? 177U : 0U)) % (HEIGHT - VISIBLE_ROWS));
	StretchDIBits(context, page.left, page.top, page.right - page.left, page.bottom - page.top,
		0, firstRow, WIDTH, VISIBLE_ROWS, pixels.data(), &info, DIB_RGB_COLORS, contrast ? NOTSRCCOPY : SRCCOPY);
}

LRESULT CALLBACK PaintVisualMarker(HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter)
{
	if (message != WM_PAINT)
		return DefWindowProcW(window, message, wordParameter, longParameter);
	PAINTSTRUCT paint{};
	const HDC context = BeginPaint(window, &paint);
	const UINT_PTR state = static_cast<UINT_PTR>(GetWindowLongPtrW(window, GWLP_USERDATA));
	const bool contrast = (state & 1U) != 0;
	const bool document = (state & 2U) != 0;
	const bool illustrated = (state & 4U) != 0;
	const auto scrollPosition = static_cast<unsigned int>(state >> 3U);
	const COLORREF color = contrast ? CONTRAST_MARKER_COLOR : BASELINE_MARKER_COLOR;
	SetBkColor(context, document ? RGB(247, 246, 241) : color);
	ExtTextOutW(context, 0, 0, ETO_OPAQUE, &paint.rcPaint, nullptr, 0, nullptr);
	if (document)
	{
		RECT page{};
		GetClientRect(window, &page);
		const LONG stripeHeight = 92;
		const LONG lowerStripeTop = page.bottom * 3 / 5;
		RECT header{0, 0, page.right, stripeHeight};
		RECT footer{0, lowerStripeTop, page.right, lowerStripeTop + stripeHeight};
		SetBkColor(context, color);
		ExtTextOutW(context, 0, 0, ETO_OPAQUE, &header, nullptr, 0, nullptr);
		SetBkColor(context, contrast ? CONTRAST_FOOTER_COLOR : BASELINE_FOOTER_COLOR);
		ExtTextOutW(context, 0, 0, ETO_OPAQUE, &footer, nullptr, 0, nullptr);
		page.top += stripeHeight + (contrast ? 28 : 14);
		RECT upperPage = page;
		upperPage.bottom = footer.top;
		PaintDocumentPage(context, upperPage, contrast, scrollPosition);
		if (illustrated)
		{
			const RECT figure{page.right / 2 + 12, upperPage.top + 8, page.right - 12, upperPage.bottom - 8};
			PaintDocumentFigure(context, figure, contrast, scrollPosition);
		}
		page.top = footer.bottom + (contrast ? 28 : 14);
		PaintDocumentPage(context, page, contrast, scrollPosition);
	}
	EndPaint(window, &paint);
	return 0;
}

void DrawVisualMarker(HWND window, bool contrast, bool document, unsigned int scrollPosition, bool illustrated = false)
{
	const auto state = static_cast<LONG_PTR>((scrollPosition << 3U) | (illustrated ? 4U : 0U)
		| (contrast ? 1U : 0U) | (document ? 2U : 0U));
	SetWindowLongPtrW(window, GWLP_USERDATA, state);
	InvalidateRect(window, nullptr, FALSE);
	UpdateWindow(window);
	GdiFlush();
}

bool VisualColorsMatch(COLORREF pixel, COLORREF color)
{
	constexpr int CHANNEL_TOLERANCE = 24;
	return pixel != CLR_INVALID
		&& std::abs(GetRValue(pixel) - GetRValue(color)) <= CHANNEL_TOLERANCE
		&& std::abs(GetGValue(pixel) - GetGValue(color)) <= CHANNEL_TOLERANCE
		&& std::abs(GetBValue(pixel) - GetBValue(color)) <= CHANNEL_TOLERANCE;
}

void PumpVisualMessages()
{
	MsgWaitForMultipleObjects(0, nullptr, FALSE, 5, QS_ALLINPUT);
	MSG message{};
	while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
	{
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
}

bool ObserveVisualChange(
	unsigned int timeoutMilliseconds,
	const std::function<bool()> &visible,
	std::chrono::steady_clock::time_point *observed)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMilliseconds);
	do
	{
		if (visible())
		{
			*observed = std::chrono::steady_clock::now();
			return true;
		}
		PumpVisualMessages();
	} while (std::chrono::steady_clock::now() < deadline);
	return false;
}

bool FindVisualMarker(HDC screen, const RECT &bounds, POINT preferred, COLORREF color, POINT *position)
{
	const int width = bounds.right - bounds.left;
	const int height = bounds.bottom - bounds.top;
	if (width < 16 || height < 16)
		return false;
	BITMAPINFO bitmapInfo{};
	bitmapInfo.bmiHeader.biSize = sizeof(bitmapInfo.bmiHeader);
	bitmapInfo.bmiHeader.biWidth = width;
	bitmapInfo.bmiHeader.biHeight = -height;
	bitmapInfo.bmiHeader.biPlanes = 1;
	bitmapInfo.bmiHeader.biBitCount = 32;
	bitmapInfo.bmiHeader.biCompression = BI_RGB;
	void *storage = nullptr;
	const HBITMAP bitmap = CreateDIBSection(screen, &bitmapInfo, DIB_RGB_COLORS, &storage, nullptr, 0);
	if (bitmap == nullptr)
		return false;
	const HDC capture = CreateCompatibleDC(screen);
	if (capture == nullptr)
	{
		DeleteObject(bitmap);
		return false;
	}
	const HGDIOBJ previous = SelectObject(capture, bitmap);
	int nearest = width + height;
	if (previous != nullptr && previous != HGDI_ERROR && storage != nullptr
		&& BitBlt(capture, 0, 0, width, height, screen, bounds.left, bounds.top, SRCCOPY))
	{
		GdiFlush();
		const auto *pixels = static_cast<const std::uint32_t *>(storage);
		const auto matches = [&](int x, int y) {
			const std::size_t index = static_cast<std::size_t>(y) * width + x;
			const std::uint32_t value = pixels[index];
			return VisualColorsMatch(RGB((value >> 16U) & 0xFFU, (value >> 8U) & 0xFFU, value & 0xFFU), color);
		};
		// Search inside the test window for an interior point that tolerates edge blending.
		for (int y = 6; y < height - 6; y += 3)
		{
			for (int x = 6; x < width - 6; x += 3)
			{
				const POINT candidate{bounds.left + x, bounds.top + y};
				const int distance = std::abs(candidate.x - preferred.x) + std::abs(candidate.y - preferred.y);
				if (distance < nearest && matches(x, y) && matches(x - 6, y) && matches(x + 6, y)
					&& matches(x, y - 6) && matches(x, y + 6))
				{
					nearest = distance;
					*position = candidate;
				}
			}
		}
	}
	if (previous != nullptr && previous != HGDI_ERROR)
		SelectObject(capture, previous);
	DeleteDC(capture);
	DeleteObject(bitmap);
	return nearest < width + height;
}

bool MeasureVisualLatency(
	HWND viewerParent,
	unsigned int sampleCount,
	bool document,
	bool burst,
	remote::RDSViewerProbe *viewer,
	const remote::RDSRdpTransportStream &stream,
	const remote::RDSKcpUdpSession *kcpSession)
{
	constexpr wchar_t MARKER_CLASS[] = L"RDSVisualLatencyMarker";

	MONITORINFO monitor{};
	monitor.cbSize = sizeof(monitor);
	if (!GetMonitorInfoW(MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY), &monitor))
		return false;
	const LONG workWidth = monitor.rcWork.right - monitor.rcWork.left;
	const LONG workHeight = monitor.rcWork.bottom - monitor.rcWork.top;
	const RECT sourceBounds = VisualDocumentBounds(monitor.rcWork, document);
	const LONG markerWidth = sourceBounds.right - sourceBounds.left;
	const LONG markerHeight = sourceBounds.bottom - sourceBounds.top;
	const LONG viewportWidth = (std::min)(640L, workWidth - markerWidth - 3 * VISUAL_WINDOW_MARGIN);
	const LONG viewportHeight = (std::min)(480L, workHeight - 2 * VISUAL_WINDOW_MARGIN);
	if (viewportWidth < 240 || viewportHeight < 160)
		return false;
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = &PaintVisualMarker;
	windowClass.hInstance = instance;
	windowClass.lpszClassName = MARKER_CLASS;
	if (RegisterClassW(&windowClass) == 0)
		return false;

	const long markerLeft = sourceBounds.left;
	const long markerTop = sourceBounds.top;
	using RDSVisualWindow = std::unique_ptr<std::remove_pointer_t<HWND>, decltype(&DestroyWindow)>;
	const auto createMarker = [&](HWND owner)
	{
		return RDSVisualWindow(CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
			MARKER_CLASS, L"RDP visual latency marker", WS_POPUP, markerLeft, markerTop,
			markerWidth, markerHeight, owner, nullptr, instance, nullptr), &DestroyWindow);
	};
	const auto backdrop = burst ? createMarker(nullptr) : RDSVisualWindow(nullptr, &DestroyWindow);
	if (burst)
	{
		if (!backdrop)
			return false;
		DrawVisualMarker(backdrop.get(), true, true, 0, true);
		if (!SetWindowPos(backdrop.get(), HWND_TOPMOST, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE))
		{
			return false;
		}
	}
	const auto marker = createMarker(backdrop.get());
	if (!marker
		|| !SetWindowPos(viewerParent, HWND_TOPMOST, monitor.rcWork.right - viewportWidth - VISUAL_WINDOW_MARGIN,
			markerTop, viewportWidth, viewportHeight, SWP_SHOWWINDOW | SWP_NOACTIVATE)
		|| !SetWindowPos(marker.get(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE))
	{
		return false;
	}
	// The marker coordinates below assume an adaptive/aspect-preserving viewport.
	viewer->setScaleMode(remote::RDSViewerScaleMode::SmartFillScaleMode);
	viewer->resize(viewportWidth, viewportHeight);
	RECT markerBounds{};
	if (!GetWindowRect(marker.get(), &markerBounds))
		return false;
	RECT markerClient{};
	POINT markerOrigin{};
	if (!GetClientRect(marker.get(), &markerClient) || !ClientToScreen(marker.get(), &markerOrigin))
		return false;
	const POINT sourcePoint{
		markerOrigin.x + markerClient.right / 2,
		markerOrigin.y + (document ? 36 : markerClient.bottom / 2)};
	POINT sourceBottom{sourcePoint.x, markerOrigin.y + markerClient.bottom * 3 / 5 + 46};
	const auto releaseContext = [](HDC context) { ReleaseDC(nullptr, context); };
	const std::unique_ptr<std::remove_pointer_t<HDC>, decltype(releaseContext)> screen(GetDC(nullptr), releaseContext);
	if (!screen)
		return false;
	const HWND viewerControl = FindWindowExW(viewerParent, nullptr, L"AtlAxWin", nullptr);
	RECT viewerBounds{};
	const auto mapSourcePoint = [&](POINT source)
	{
		const RECT image = remote::FitViewerToViewport(
			SIZE{viewerBounds.right - viewerBounds.left, viewerBounds.bottom - viewerBounds.top},
			SIZE{markerWidth, markerHeight});
		return POINT{
			viewerBounds.left + image.left + MulDiv(source.x - markerLeft, image.right - image.left, markerWidth),
			viewerBounds.top + image.top + MulDiv(source.y - markerTop, image.bottom - image.top, markerHeight)};
	};
	const auto matchesAt = [&](POINT position, COLORREF color)
	{
		return VisualColorsMatch(GetPixel(screen.get(), position.x, position.y), color);
	};
	DrawVisualMarker(marker.get(), false, document, 0, burst);
	std::chrono::steady_clock::time_point displayed{};
	if (!ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]() {
		return matchesAt(sourcePoint, BASELINE_MARKER_COLOR);
	}, &displayed))
	{
		std::wcerr << L"Visual probe could not see the local test marker.\n";
		return false;
	}
	POINT viewerPoint{};
	const auto findHeader = [&](COLORREF color)
	{
		return GetWindowRect(viewerControl, &viewerBounds)
			&& FindVisualMarker(screen.get(), viewerBounds, mapSourcePoint(sourcePoint), color, &viewerPoint);
	};
	if (!ObserveVisualChange(4000, [&]() { return findHeader(BASELINE_MARKER_COLOR); }, &displayed))
	{
		// The first paint can race Desktop Sharing and the asynchronous Viewer layout.
		DrawVisualMarker(marker.get(), true, document, 23, burst);
		ObserveVisualChange(4000, [&]() { return findHeader(CONTRAST_MARKER_COLOR); }, &displayed);
		DrawVisualMarker(marker.get(), false, document, 0, burst);
		if (!ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]() { return findHeader(BASELINE_MARKER_COLOR); }, &displayed))
		{
			std::wcerr << L"Visual probe could not locate the baseline marker in the Viewer.\n";
			return false;
		}
	}
	POINT viewerBottom = viewerPoint;
	const POINT preferredSourceBottom = sourceBottom;
	if (document && !ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]() {
		return FindVisualMarker(screen.get(), markerBounds, preferredSourceBottom, BASELINE_FOOTER_COLOR, &sourceBottom);
	}, &displayed))
	{
		std::wcerr << L"Visual probe could not see the local document bar. pixel=0x"
			<< std::hex << GetPixel(screen.get(), sourceBottom.x, sourceBottom.y) << std::dec << L".\n";
		return false;
	}
	if (document && !ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]() {
		return FindVisualMarker(screen.get(), viewerBounds, mapSourcePoint(sourceBottom),
			BASELINE_FOOTER_COLOR, &viewerBottom);
	}, &displayed))
	{
		std::wcerr << L"Visual probe could not locate the document footer in the Viewer.\n";
		return false;
	}
	std::wcerr << L"RDS_VISUAL_GEOMETRY source=" << markerWidth << L"x" << markerHeight
		<< L" viewer=" << viewportWidth << L"x" << viewportHeight << L"\n";

	for (unsigned int sample = 1; sample <= sampleCount; ++sample)
	{
		// Separate trials from one another and vary the phase relative to the capture timer.
		Sleep(31U + (sample * 11U) % 41U);
		std::uint64_t initialBytes = 0;
		std::uint64_t bytesAfterInput = 0;
		std::size_t peakPendingReadBytes = 0;
		std::int64_t inputDuration = 0;
		if (burst)
		{
			if (!SetWindowPos(marker.get(), HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE))
			{
				return false;
			}
			const unsigned int pageOffset = sample * 97U;
			DrawVisualMarker(backdrop.get(), true, document, pageOffset, true);
			DrawVisualMarker(marker.get(), false, document, pageOffset, true);
			if (!ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]()
			{
				if (!matchesAt(sourcePoint, BASELINE_MARKER_COLOR) || !matchesAt(sourceBottom, BASELINE_FOOTER_COLOR))
					return false;
				return (matchesAt(viewerPoint, BASELINE_MARKER_COLOR) || FindVisualMarker(screen.get(), viewerBounds,
					mapSourcePoint(sourcePoint), BASELINE_MARKER_COLOR, &viewerPoint))
					&& (matchesAt(viewerBottom, BASELINE_FOOTER_COLOR) || FindVisualMarker(screen.get(), viewerBounds,
						mapSourcePoint(sourceBottom), BASELINE_FOOTER_COLOR, &viewerBottom));
			}, &displayed))
			{
				std::wcerr << L"Visual burst could not restore the document before sample " << sample
					<< L"; source header/footer=" << matchesAt(sourcePoint, BASELINE_MARKER_COLOR)
					<< L"/" << matchesAt(sourceBottom, BASELINE_FOOTER_COLOR) << L".\n";
				return false;
			}
			initialBytes = stream.bytesReceived();
			const auto inputStarted = std::chrono::steady_clock::now();
			for (unsigned int update = 0; update < VISUAL_BURST_UPDATES; ++update)
			{
				DrawVisualMarker(marker.get(), false, document, pageOffset + (update + 1U) * 17U, true);
				const auto nextUpdate = inputStarted + std::chrono::milliseconds((update + 1U) * VISUAL_BURST_INTERVAL_MS);
				while (std::chrono::steady_clock::now() < nextUpdate)
				{
					if (kcpSession != nullptr)
						peakPendingReadBytes = (std::max)(peakPendingReadBytes, kcpSession->pendingReadBytes());
					PumpVisualMessages();
				}
			}
			ShowWindow(marker.get(), SW_HIDE);
			inputDuration = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - inputStarted).count();
			bytesAfterInput = stream.bytesReceived();
		}
		const bool contrast = burst || sample % 2U == 1U;
		const COLORREF color = contrast ? CONTRAST_MARKER_COLOR : BASELINE_MARKER_COLOR;
		const COLORREF footer = contrast ? CONTRAST_FOOTER_COLOR : BASELINE_FOOTER_COLOR;
		if (!burst)
			DrawVisualMarker(marker.get(), contrast, document, 0);
		std::chrono::steady_clock::time_point sourceVisible{};
		std::array<POINT, 9> figurePoints{};
		std::array<COLORREF, 9> figureColors{};
		if (!ObserveVisualChange(VISUAL_SAMPLE_DEADLINE_MS, [&]() {
			if (!matchesAt(sourcePoint, color) || (document && !matchesAt(sourceBottom, footer)))
				return false;
			if (burst)
			{
				for (unsigned int index = 0; index < figurePoints.size(); ++index)
				{
					const POINT source{
						markerLeft + MulDiv(markerWidth, 59 + (index % 3) * 14, 100),
						markerTop + MulDiv(markerHeight, 20 + (index / 3) * 14, 100)};
					figureColors[index] = GetPixel(screen.get(), source.x, source.y);
					figurePoints[index] = mapSourcePoint(source);
				}
			}
			return true;
		}, &sourceVisible) || !ObserveVisualChange(burst ? VISUAL_BURST_DISPLAY_DEADLINE_MS : VISUAL_SAMPLE_DEADLINE_MS, [&]() {
			if (burst && kcpSession != nullptr)
				peakPendingReadBytes = (std::max)(peakPendingReadBytes, kcpSession->pendingReadBytes());
			if (!matchesAt(viewerPoint, color) || (document && !matchesAt(viewerBottom, footer)))
				return false;
			if (burst)
			{
				for (unsigned int index = 0; index < figurePoints.size(); ++index)
				{
					if (!matchesAt(figurePoints[index], figureColors[index]))
						return false;
				}
			}
			return true;
		}, &displayed))
		{
			std::wcerr << L"Visual probe timed out on sample " << sample
				<< L"; source header/footer=" << matchesAt(sourcePoint, color) << L"/"
				<< matchesAt(sourceBottom, footer) << L", viewer header/footer="
				<< matchesAt(viewerPoint, color) << L"/" << matchesAt(viewerBottom, footer)
				<< L", local footer pixel=0x" << std::hex << GetPixel(screen.get(), sourceBottom.x, sourceBottom.y)
				<< std::dec << L".\n";
			return false;
		}
		const auto delay = std::chrono::duration_cast<std::chrono::microseconds>(displayed - sourceVisible);
		std::wcerr << L"RDS_VISUAL sample=" << sample << L" source_to_viewer_us=" << delay.count() << L"\n";
		if (burst)
		{
			std::wcerr << L"RDS_VISUAL_BURST sample=" << sample << L" updates=" << VISUAL_BURST_UPDATES
				<< L" input_us=" << inputDuration << L" rx_before_hide=" << (bytesAfterInput - initialBytes)
				<< L" rx_from_hide=" << (stream.bytesReceived() - bytesAfterInput)
				<< L" peak_pending_read=" << peakPendingReadBytes << L"\n";
		}
	}
	return true;
}

void PrintFailure(const wchar_t *operation, HRESULT result)
{
	std::wcerr << operation << L" failed with HRESULT 0x"
		<< std::hex << std::uppercase << static_cast<unsigned long>(result) << L"\n";
}

bool WideToUtf8(const std::wstring &value, std::vector<std::uint8_t> *utf8Value)
{
	if (utf8Value == nullptr || value.empty())
		return false;
	const int requiredSize = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (requiredSize <= 0)
		return false;
	utf8Value->resize(static_cast<std::size_t>(requiredSize));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		reinterpret_cast<char *>(utf8Value->data()),
		requiredSize,
		nullptr,
		nullptr) == requiredSize;
}

bool Utf8ToWide(const std::vector<std::uint8_t> &value, std::wstring *wideValue)
{
	if (wideValue == nullptr || value.empty())
		return false;
	const char *text = reinterpret_cast<const char *>(value.data());
	const int textSize = static_cast<int>(value.size());
	const int requiredSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textSize,
		nullptr,
		0);
	if (requiredSize <= 0)
		return false;
	wideValue->resize(static_cast<std::size_t>(requiredSize));
	return MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textSize,
		wideValue->data(),
		requiredSize) == requiredSize;
}

void ClearSensitiveBytes(std::vector<std::uint8_t> *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size());
	value->clear();
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
	value->clear();
}

bool StartTestKcpTransport(
	remote::RDSRelayConnection *connection,
	RDSRdpRelayObserver *observer,
	const remote::RDSDataOffer &offer,
	bool withholdReady,
	remote::RDSTransportReadiness *readiness,
	remote::RDSKcpUdpSession *session)
{
	// Fixed fixture secrets are restricted to this probe; production uses authenticated ephemeral ECDH.
	std::array<std::uint8_t, 32> sharedSecret = {};
	std::array<std::uint8_t, 32> transcriptHash = {};
	sharedSecret.fill(0xA1);
	transcriptHash.fill(0xB2);
	const auto sessionId = observer->sessionId();
	remote::RDSAeadKeyMaterial keys;
	if (remote::DeriveAeadKeyMaterial(
		sharedSecret.data(), sharedSecret.size(), transcriptHash.data(), transcriptHash.size(),
		sessionId, offer.routeId, offer.generation, offer.conversationId, offer.role, 1, &keys)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| !readiness->init(sessionId, offer, keys.keyEpoch())
		|| session->start(offer, std::move(keys)) != ERROR_SUCCESS)
	{
		return false;
	}
	const bool active = WaitWithMessages(
		[session]() { return session->state() == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState; },
		[session, observer, sessionId]() {
			return observer->hasFailed()
				|| observer->sessionId() != sessionId
				|| session->state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
		},
		std::chrono::seconds(remote::TRANSPORT_READY_TIMEOUT_SECONDS));
	std::vector<std::uint8_t> payload;
	if (!active)
	{
		return false;
	}
	if (!withholdReady && (!readiness->markLocalReady(&payload)
		|| connection->sendTaskMessage(remote::RDSRelayMessageType::TransportReadyRelayMessageType,
			remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS))
	{
		return false;
	}
	return WaitWithMessages(
		[observer, readiness]() {
			return readiness->receivePeerReady(observer->readyMessage(
				remote::RDSRelayMessageType::TransportReadyRelayMessageType));
		},
		[observer, sessionId]() {
			return observer->hasFailed() || !observer->isPaired() || observer->sessionId() != sessionId;
		},
		std::chrono::seconds(remote::TRANSPORT_READY_TIMEOUT_SECONDS)) && readiness->isReady();
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	// Windows Desktop Sharing uses physical pixels for its capture rectangle.
	SetProcessDPIAware();
	if (argumentCount != 5 && argumentCount != 6)
	{
		std::wcerr << L"Usage: rdp_transport_probe <server|client> <host> <port> <test-key> "
			L"[--withhold-ready|--withhold-viewer-ready|--fallback-ready|--fallback-ack=proxy-port|--lease-hold=seconds]\n";
		return 1;
	}
	const bool withholdReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--withhold-ready";
	const bool withholdViewerReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--withhold-viewer-ready";
	const bool fallbackReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--fallback-ready";
	const std::wstring option = argumentCount == 6 ? arguments[5] : L"";
	const std::wstring ackPrefix = L"--fallback-ack=";
	const bool fallbackAck = option.compare(0, ackPrefix.size(), ackPrefix) == 0;
	const std::wstring leasePrefix = L"--lease-hold=";
	const bool testLease = option.compare(0, leasePrefix.size(), leasePrefix) == 0;
	std::uint16_t leaseHoldSeconds = 0;
	if (testLease && (!ParsePort(option.c_str() + leasePrefix.size(), &leaseHoldSeconds) || leaseHoldSeconds > 120))
		return 1;
	std::uint16_t proxyPort = 0;
	if (fallbackAck && !ParsePort(option.c_str() + ackPrefix.size(), &proxyPort))
		return 1;
	if (argumentCount == 6 && !withholdReady && !withholdViewerReady && !fallbackReady && !fallbackAck && !testLease)
		return 1;

	remote::RDSRelayRole role;
	const std::wstring roleText(arguments[1]);
	if (roleText == L"server")
		role = remote::RDSRelayRole::ServerRelayRole;
	else if (roleText == L"client")
		role = remote::RDSRelayRole::ClientRelayRole;
	else
		return 2;

	std::uint16_t port = 0;
	if (!ParsePort(arguments[3], &port))
		return 3;

	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	bool loopback = false;
	if (!remote::LoadLoopbackBackend(&loopback))
		return 1;
	if (!apartment.isInitialized())
	{
		PrintFailure(L"CoInitializeEx", apartment.result());
		return 4;
	}

	RDSRdpRelayObserver observer;
	remote::RDSRelayConnection connection(&observer);
	remote::RDSFileTaskController files(L"rdp-file-probe", role == remote::RDSRelayRole::ServerRelayRole);
	RDSProbeFileScope fileScope(&observer);
	connection.setInvitationObserver(&observer);
	connection.setDataOfferObserver(&observer);
	connection.setTaskObserver(&observer);
	const auto connectionStarted = std::chrono::steady_clock::now();
	const int startResult = connection.start(role, arguments[2], port, arguments[4]);
	if (startResult != ERROR_SUCCESS)
		return 8;

	const bool paired = WaitWithMessages(
		[&observer]() { return observer.isPaired(); },
		[&observer]() { return observer.hasFailed(); },
		std::chrono::seconds(10));
	if (!paired)
	{
		connection.stop();
		return 9;
	}
	const auto connectionPaired = std::chrono::steady_clock::now();
	remote::RDSRelaySessionId sessionId = observer.sessionId();
	wchar_t fileRoot[32768] = {};
	GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_DIRECTORY", fileRoot, 32768);
	wchar_t visualSampleValue[16] = {};
	std::uint16_t visualSamples = 0;
	const DWORD visualSampleLength = GetEnvironmentVariableW(L"RDS_TEST_VISUAL_SAMPLES", visualSampleValue, 16);
	const bool documentVisual = GetEnvironmentVariableW(L"RDS_TEST_VISUAL_DOCUMENT", nullptr, 0) != 0;
	const bool burstVisual = GetEnvironmentVariableW(L"RDS_TEST_VISUAL_BURST", nullptr, 0) != 0;
	if (visualSampleLength != 0 && (visualSampleLength >= 16
		|| !ParsePort(visualSampleValue, &visualSamples) || visualSamples > 12 || fileRoot[0] == L'\0'))
	{
		return 19;
	}
	wchar_t fileSizeValue[16] = {};
	std::uint16_t fileMiB = 0;
	if (GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_MIB", fileSizeValue, 16) != 0)
	{
		if (!ParsePort(fileSizeValue, &fileMiB) || fileMiB > 1024
			|| GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_DIRECTORY", fileRoot, 32768) == 0)
		{
			return 19;
		}
		SetEnvironmentVariableW(L"RDS_TASK_AUTO_APPROVE", L"1");
		SetEnvironmentVariableW(L"RDS_TASK_RECEIVE_DIRECTORY", fileRoot);
		files.initialize(nullptr, &connection, sessionId);
		observer.attachFiles(&files);
	}
	remote::RDSDataOffer offer;
	remote::RDSKcpUdpSessionConfiguration kcpConfiguration;
	const bool testKeyRotation = GetEnvironmentVariableW(L"RDS_TEST_KEY_ROTATION", nullptr, 0) != 0;
	if (testKeyRotation)
		kcpConfiguration.keyUpdateIntervalMilliseconds = 5000;
	if (fallbackAck)
		kcpConfiguration.acknowledgementTimeoutMilliseconds = 1000;
	remote::RDSKcpUdpSession kcpSession(kcpConfiguration);
	remote::RDSTransportReadiness readiness;
	remote::RDSLoopbackBridge bridge;
	Microsoft::WRL::ComPtr<remote::RDSRdpTransportStream> stream;
	bool usesKcp = false;
	if (observer.getDataOffer(&offer))
	{
		wchar_t testProxy[16] = {};
		if (role == remote::RDSRelayRole::ClientRelayRole
			&& GetEnvironmentVariableW(L"RDS_TEST_UDP_PROXY", testProxy, 16) != 0)
		{
			std::uint16_t testPort = 0;
			if (!ParsePort(testProxy, &testPort))
				return 9;
			offer.address = "127.0.0.1:" + std::to_string(testPort);
		}
		if (fallbackAck && role == remote::RDSRelayRole::ClientRelayRole)
			offer.address = "127.0.0.1:" + std::to_string(proxyPort);
		const bool suppressReady = withholdReady || (fallbackReady && role == remote::RDSRelayRole::ClientRelayRole);
		bool transportReady = StartTestKcpTransport(
			&connection, &observer, offer, suppressReady, &readiness, &kcpSession);
		if (transportReady && testLease)
		{
			bool renewed = false;
			bool leaseFailed = false;
			const auto holdDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(leaseHoldSeconds);
			if (!WaitWithMessages([&]() {
				const auto lease = observer.readyMessage(remote::RDSRelayMessageType::DataLeaseRelayMessageType);
				if (!lease.empty())
				{
					leaseFailed = kcpSession.renewLease(lease) != ERROR_SUCCESS;
					renewed = !leaseFailed;
				}
				return std::chrono::steady_clock::now() >= holdDeadline && renewed && !leaseFailed;
			}, [&]() {
				return leaseFailed || observer.hasFailed()
					|| kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
			}, std::chrono::seconds(leaseHoldSeconds + 2))
				|| static_cast<std::int64_t>(std::time(nullptr)) < offer.expiresAtUnix)
			{
				return 17;
			}
			std::wcerr << L"KCP lease renewed beyond original route expiration.\n";
			if (testKeyRotation)
			{
				const auto metrics = kcpSession.metrics();
				if (metrics.kcp.transmitKeyEpoch < 3 || metrics.kcp.receiveKeyEpoch < 3)
					return 18;
				std::wcerr << L"KCP traffic keys rotated in both directions without replacing the session.\n";
			}
		}
		if (transportReady && fallbackAck)
		{
			const std::array<std::uint8_t, 8> unacknowledgedData = {1, 2, 3, 4, 5, 6, 7, 8};
			if (kcpSession.write(unacknowledgedData.data(), unacknowledgedData.size()) != ERROR_SUCCESS
				|| !WaitWithMessages([&]() {
					return kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
				}, [&]() { return observer.hasFailed(); }, std::chrono::seconds(5))
				|| kcpSession.lastError() != WSAETIMEDOUT
				|| kcpSession.metrics().kcp.pendingSendSegments == 0)
			{
				return 16;
			}
			std::wcerr << L"UDP DATA blackhole detected by ACK timeout.\n";
			transportReady = false;
		}
		if (!transportReady)
		{
			kcpSession.stop();
			if (!fallbackReady && !fallbackAck)
			{
				connection.closeSession(sessionId);
				connection.stop();
				std::wcerr << L"KCP transport readiness failed.\n";
				return 13;
			}
			if (role == remote::RDSRelayRole::ClientRelayRole)
			{
				if (connection.requestTlsFallback(sessionId,
					remote::RDSTransportFailureReason::TimeoutTransportFailureReason) != ERROR_SUCCESS)
				{
					return 15;
				}
			}
			if (!WaitWithMessages([&]() { return observer.isPaired() && observer.sessionId() != sessionId; },
				[&]() { return observer.hasFailed(); }, std::chrono::seconds(20)) || observer.resetCount() != 1)
			{
				connection.stop();
				return 15;
			}
			sessionId = observer.sessionId();
			readiness = remote::RDSTransportReadiness();
			if (!readiness.initTls(sessionId, role == remote::RDSRelayRole::ServerRelayRole
				? remote::RDSDataEndpointRole::ServerDataEndpointRole : remote::RDSDataEndpointRole::ClientDataEndpointRole))
			{
				return 15;
			}
			stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&connection, sessionId);
			std::wcerr << L"Fallback replaced session and stopped KCP before TLS/TCP RDP startup.\n";
		}
		else
		{
			stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&kcpSession);
			usesKcp = true;
			std::wcerr << L"Both KCP transports ready before RDP startup.\n";
		}
	}
	else
	{
		readiness.initTls(sessionId, role == remote::RDSRelayRole::ServerRelayRole
			? remote::RDSDataEndpointRole::ServerDataEndpointRole
			: remote::RDSDataEndpointRole::ClientDataEndpointRole);
		stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&connection, sessionId);
	}
	if (!stream)
	{
		connection.stop();
		return 7;
	}

	remote::RDSSharingProbe sharingProbe;
	remote::RDSViewerProbe viewerProbe;
	HWND viewerParent = nullptr;
	HRESULT result = S_OK;
	if (role == remote::RDSRelayRole::ServerRelayRole)
		result = sharingProbe.init();
	else
	{
		viewerParent = CreateWindowExW(
			0,
			L"STATIC",
			L"RDP transport probe host",
			WS_OVERLAPPED,
			CW_USEDEFAULT,
			CW_USEDEFAULT,
			800,
			600,
			nullptr,
			nullptr,
			GetModuleHandleW(nullptr),
			nullptr);
		if (viewerParent == nullptr)
			result = HRESULT_FROM_WIN32(GetLastError());
		else
			result = viewerProbe.initHosted(viewerParent);
	}
	if (FAILED(result))
	{
		PrintFailure(L"RDP COM initialization", result);
		stream->detachConnection();
		connection.stop();
		return 5;
	}
	std::wcerr << L"RDP COM host initialized.\n";
	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = sharingProbe.open();
		if (SUCCEEDED(result) && visualSamples != 0)
		{
			// Both endpoints run on this desktop. Keep the Viewer out of its own capture.
			MONITORINFO monitor{sizeof(MONITORINFO)};
			result = GetMonitorInfoW(MonitorFromPoint(POINT{}, MONITOR_DEFAULTTOPRIMARY), &monitor)
				? sharingProbe.setSharedDesktopRect(VisualDocumentBounds(monitor.rcWork, documentVisual || burstVisual))
				: HRESULT_FROM_WIN32(GetLastError());
		}
		if (FAILED(result))
		{
			PrintFailure(L"IRDPSRAPISharingSession::Open", result);
			stream->detachConnection();
			connection.stop();
			return 6;
		}
	}

	std::wstring connectionString;
	std::uint16_t localRdpPort = 0;
	std::wstring localRdpAddress;
	if (!readiness.beginViewerStartup())
		return 14;
	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = sharingProbe.createInvitation(&connectionString);
		if (SUCCEEDED(result) && loopback)
			result = remote::GetInvitationTcpEndpoint(connectionString, &localRdpAddress, &localRdpPort);
		std::vector<std::uint8_t> encodedInvitation;
		if (FAILED(result) || !WideToUtf8(connectionString, &encodedInvitation))
		{
			ClearSensitiveString(&connectionString);
			stream->detachConnection();
			connection.stop();
			return 12;
		}
		ClearSensitiveString(&connectionString);
		const int invitationResult = connection.sendInvitation(
			sessionId,
			encodedInvitation);
		ClearSensitiveBytes(&encodedInvitation);
		if (invitationResult != ERROR_SUCCESS)
		{
			stream->detachConnection();
			connection.stop();
			return 12;
		}
	}
	else
	{
		const bool invitationReceived = WaitWithMessages(
			[&observer]() { return observer.hasInvitation(); },
			[&observer]() { return observer.hasFailed(); },
			std::chrono::seconds(10));
		std::vector<std::uint8_t> encodedInvitation = observer.takeInvitation();
		if (!invitationReceived || !Utf8ToWide(encodedInvitation, &connectionString))
		{
			ClearSensitiveBytes(&encodedInvitation);
			stream->detachConnection();
			connection.stop();
			return 12;
		}
		ClearSensitiveBytes(&encodedInvitation);
	}

	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = loopback ? bridge.connect(stream.Get(), localRdpAddress, localRdpPort)
			: sharingProbe.connectUsingTransportStream(stream.Get(), L"RelayViewers", L"RelayViewer");
	}
	else
	{
		if (loopback)
		{
			result = bridge.listen(stream.Get());
			std::wstring localInvitation;
			if (SUCCEEDED(result))
				result = remote::RewriteInvitationForLoopback(connectionString, bridge.port(), &localInvitation);
			if (SUCCEEDED(result))
				result = viewerProbe.connect(localInvitation, L"RelayViewer");
			ClearSensitiveString(&localInvitation);
		}
		else
		{
			result = viewerProbe.connectUsingTransportStream(stream.Get(), connectionString, L"RelayViewer");
		}
	}
	ClearSensitiveString(&connectionString);
	if (FAILED(result))
	{
		PrintFailure(L"RDP custom transport connection", result);
		stream->detachConnection();
		connection.stop();
		return 10;
	}
	std::wcerr << L"RDP custom transport accepted.\n";
	if (loopback)
		std::wcerr << L"Loopback RDP backend active with process-owned local endpoints.\n";

	bool startupFailed = false;
	const bool exchangedRdpBytes = WaitWithMessages(
		[&]() {
			std::vector<std::uint8_t> payload;
			if (role == remote::RDSRelayRole::ClientRelayRole)
			{
				if (viewerProbe.connectionState() == remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState
					&& !readiness.isViewerReady() && !withholdViewerReady)
				{
					startupFailed = !readiness.markViewerReady(&payload)
						|| connection.sendTaskMessage(remote::RDSRelayMessageType::ViewerReadyRelayMessageType,
							remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS;
				}
				const auto streaming = observer.readyMessage(remote::RDSRelayMessageType::StreamingRelayMessageType);
				if (!streaming.empty() && !readiness.isStreaming())
					startupFailed = !readiness.receiveStreaming(streaming);
			}
			else
			{
				const auto viewerReady = observer.readyMessage(remote::RDSRelayMessageType::ViewerReadyRelayMessageType);
				if (!viewerReady.empty() && !readiness.isViewerReady())
					startupFailed = !readiness.receiveViewerReady(viewerReady);
				int changedAttendees = 0;
				if (readiness.isViewerReady() && !readiness.isStreaming()
					&& SUCCEEDED(sharingProbe.setAttendeeControlLevel(L"RelayViewer", CTRL_LEVEL_VIEW, &changedAttendees)))
				{
					startupFailed = !readiness.markStreaming(&payload)
						|| connection.sendTaskMessage(remote::RDSRelayMessageType::StreamingRelayMessageType,
							remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS;
				}
			}
			return !startupFailed && readiness.isStreaming() && stream->bytesSent() > 0 && stream->bytesReceived() > 0;
		},
		[&]() { return startupFailed || observer.hasFailed() || readiness.hasExpired(std::chrono::steady_clock::now()); },
		std::chrono::seconds(remote::VIEWER_READY_TIMEOUT_SECONDS));
	if (exchangedRdpBytes)
	{
		const auto streamingObserved = std::chrono::steady_clock::now();
		const auto connectTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			connectionPaired - connectionStarted);
		const auto streamingTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			streamingObserved - connectionPaired);
		const auto totalTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			streamingObserved - connectionStarted);
		std::wcerr << L"RDP_STARTUP transport=" << (usesKcp ? L"kcp" : L"tcp")
			<< L" start_to_pair_ms=" << connectTime.count()
			<< L" pair_to_streaming_ms=" << streamingTime.count()
			<< L" start_to_streaming_ms=" << totalTime.count() << L"\n";
	}
	std::wcerr << L"Viewer authentication/streaming barrier=" << readiness.isStreaming() << L".\n";
	std::wcerr << L"RDP byte wait completed; sent=" << stream->bytesSent()
		<< L", received=" << stream->bytesReceived() << L".\n";
	bool liveHoldPassed = true;
	bool fileFailed = false;
	const bool serverRole = role == remote::RDSRelayRole::ServerRelayRole;
	if (exchangedRdpBytes && !serverRole && visualSamples != 0)
	{
		liveHoldPassed = MeasureVisualLatency(viewerParent, visualSamples, documentVisual || burstVisual,
			burstVisual, &viewerProbe, *stream.Get(), usesKcp ? &kcpSession : nullptr);
	}
	const auto sourcePath = std::filesystem::path(fileRoot) / (serverRole ? L"server-stream.bin" : L"client-stream.bin");
	const auto peerSourcePath = std::filesystem::path(fileRoot) / (serverRole ? L"client-stream.bin" : L"server-stream.bin");
	const auto receivedPath = std::filesystem::path(fileRoot)
		/ (serverRole ? L"received-client-stream.bin" : L"received-server-stream.bin");
	if (exchangedRdpBytes && fileMiB != 0)
	{
		fileFailed = !WriteProbeFile(sourcePath.wstring(), static_cast<std::uint64_t>(fileMiB) * 1024 * 1024,
			serverRole ? 0x64 : 0x31) || FAILED(observer.offerFile(sourcePath.wstring()));
	}
	wchar_t liveHoldValue[16] = {};
	if (exchangedRdpBytes && GetEnvironmentVariableW(L"RDS_TEST_STREAM_HOLD", liveHoldValue, 16) != 0)
	{
		std::uint16_t seconds = 0;
		if (!ParsePort(liveHoldValue, &seconds) || seconds > 28800)
			return 19;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		liveHoldPassed = WaitWithMessages([&]() {
			const HRESULT fileResult = observer.pollFiles();
			if (FAILED(fileResult))
			{
				std::wcerr << L"Concurrent file worker failed, HRESULT=" << static_cast<unsigned long>(fileResult) << L".\n";
				fileFailed = true;
			}
			const auto lease = observer.readyMessage(remote::RDSRelayMessageType::DataLeaseRelayMessageType);
			if (!lease.empty() && kcpSession.renewLease(lease) != ERROR_SUCCESS)
				return false;
			return std::chrono::steady_clock::now() >= deadline && (fileMiB == 0
				|| (observer.outgoingFileVerified() && std::filesystem::is_regular_file(receivedPath)));
		}, [&]() {
			return fileFailed || observer.hasFailed() || kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState
				|| (loopback && FAILED(bridge.result()))
				|| (role == remote::RDSRelayRole::ClientRelayRole
					&& viewerProbe.connectionState() != remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState);
		}, std::chrono::seconds(seconds + 20 + fileMiB * 2));
		if (!liveHoldPassed)
			std::wcerr << L"Live hold failed, file=" << fileFailed << L", relay=" << observer.hasFailed()
				<< L", KCP=" << static_cast<int>(kcpSession.state()) << L", error=" << kcpSession.lastError()
				<< L", Viewer=" << static_cast<int>(viewerProbe.connectionState()) << L".\n";
		if (liveHoldPassed && testKeyRotation)
		{
			const auto metrics = kcpSession.metrics();
			liveHoldPassed = metrics.kcp.transmitKeyEpoch >= 3 && metrics.kcp.receiveKeyEpoch >= 3;
			if (liveHoldPassed)
				std::wcerr << L"KCP traffic keys rotated in both directions without replacing the session.\n";
		}
		if (liveHoldPassed)
			std::wcerr << L"Authenticated RDP Streaming remained active throughout the live hold.\n";
	}
	if (liveHoldPassed && fileMiB != 0)
	{
		remote::RDSSha256Digest expected{};
		remote::RDSSha256Digest actual{};
		std::uint64_t expectedSize = 0;
		std::uint64_t actualSize = 0;
		liveHoldPassed = SUCCEEDED(remote::ComputeFileSha256(peerSourcePath.wstring(), &expected, &expectedSize))
			&& SUCCEEDED(remote::ComputeFileSha256(receivedPath.wstring(), &actual, &actualSize))
			&& expectedSize == actualSize && expected == actual;
		if (liveHoldPassed)
			std::wcerr << L"Concurrent bidirectional file transfer verified while RDP remained Streaming.\n";
	}
	if ((liveHoldPassed || visualSamples != 0) && fileRoot[0] != L'\0')
	{
		const auto completed = std::filesystem::path(fileRoot) / (serverRole ? L"server-done" : L"client-done");
		const auto peerCompleted = std::filesystem::path(fileRoot) / (serverRole ? L"client-done" : L"server-done");
		auto nextCaptureSample = std::chrono::steady_clock::now();
		const bool peerFinished = WriteProbeFile(completed.wstring(), 1, 1) && WaitWithMessages([&]() {
			const auto now = std::chrono::steady_clock::now();
			if (serverRole && visualSamples != 0 && usesKcp && now >= nextCaptureSample)
			{
				nextCaptureSample = now + std::chrono::seconds(1);
				const auto metrics = kcpSession.metrics();
				std::wcerr << L"RDS_VISUAL_LINK tx_bytes=" << metrics.sentBytes << L" queued="
					<< metrics.kcp.pendingSendSegments << L" cwnd=" << metrics.kcp.congestionWindow
					<< L" peer_window=" << metrics.kcp.remoteWindow << L" rtt_ms=" << metrics.kcp.smoothedRttMilliseconds
					<< L" rto_ms=" << metrics.kcp.retransmissionTimeoutMilliseconds
					<< L" timeouts=" << metrics.kcp.timeoutRetransmissions << L" rejected=" << metrics.rejectedDatagrams << L"\n";
				const auto queueMs = metrics.estimatedSendQueueMilliseconds();
				const HRESULT pacing = sharingProbe.updateCapturePacing(queueMs);
				if (pacing == S_OK)
					std::wcerr << L"RDP capture interval adjusted; estimated send queue ms=" << queueMs << L"\n";
				else if (FAILED(pacing))
					PrintFailure(L"FrameCaptureIntervalInMs", pacing);
			}
			return std::filesystem::is_regular_file(peerCompleted);
		}, []() { return false; }, visualSamples == 0 ? std::chrono::seconds(20)
			: std::chrono::seconds(65U + visualSamples * (burstVisual ? 45U : 24U)));
		liveHoldPassed = liveHoldPassed && peerFinished;
	}

	observer.stopFiles();
	std::wcerr << L"Disconnecting RDP objects.\n";
	viewerProbe.disconnect();
	bridge.stop();
	std::wcerr << L"Viewer disconnected.\n";
	if (viewerParent != nullptr)
		DestroyWindow(viewerParent);
	sharingProbe.close();
	std::wcerr << L"Sharing session closed.\n";
	stream->Close();
	stream->detachConnection();
	stream->detachKcpSession();
	kcpSession.stop();
	connection.stop();
	std::wcerr << L"Relay transport stopped.\n";
	if (!exchangedRdpBytes || !liveHoldPassed)
	{
		std::wcerr << L"RDP stack did not reach authenticated Streaming with bidirectional bytes; sent="
			<< stream->bytesSent() << L", received=" << stream->bytesReceived() << L".\n";
		return readiness.hasExpired(std::chrono::steady_clock::now()) ? 14 : 11;
	}

	std::wcout << L"RDP Relay transport probe passed; bytes sent="
		<< stream->bytesSent() << L", received=" << stream->bytesReceived() << L".\n";
	return 0;
}
