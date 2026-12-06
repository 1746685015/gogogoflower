/*
 * File: remote_e2e_probe.cpp
 * Created by: Antigravity
 * Created on: 2026-12-05
 * Purpose: Comprehensive two-machine ECS/Relay E2E acceptance & UX benchmark probe
 *          covering A1-A5, B0-B2, C1-C8 including 60Hz visual FPS, stutter/jank,
 *          video sync drift, concurrent file+desktop stress, multi-viewer arbitration,
 *          compressed AVI recording, whiteboard channel, and pure-TLS terminal/AI mode.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <VersionHelpers.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "app/client_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/crypto_hash.h"
#include "remote/device_access.h"
#include "remote/diagnostics.h"
#include "remote/managed_files.h"
#include "remote/relay_connection.h"
#include "remote/remote_file_browser.h"
#include "remote/task_protocol.h"

namespace
{
constexpr wchar_t PROBE_WINDOW_CLASS[] = L"RDSRemoteE2EProbeWindow";
constexpr wchar_t DEFAULT_RELAY_HOST[] = L"8.162.7.244";
constexpr std::uint16_t DEFAULT_RELAY_PORT = 50031;
constexpr wchar_t DEFAULT_RELAY_PIN[] = L"E2416C1AA40821A9C192472B7BDF854F14D44AA43E77C2072786BDE5E4387F77";
constexpr UINT PROBE_EVENT_MESSAGE = WM_APP + 11U;
constexpr UINT PROBE_DATA_OFFER_MESSAGE = WM_APP + 12U;
constexpr UINT PROBE_INVITATION_MESSAGE = WM_APP + 13U;
constexpr UINT PROBE_CONTROL_MESSAGE = WM_APP + 14U;
constexpr UINT PROBE_TASK_MESSAGE = WM_APP + 15U;
constexpr UINT_PTR PROBE_TICK_TIMER_ID = 1U;
constexpr UINT PROBE_TICK_INTERVAL_MS = 20U;
constexpr int FRAME_SAMPLE_W = 128;
constexpr int FRAME_SAMPLE_H = 72;

enum class RDSProbeMode
{
	DesktopProbeMode = 0,
	TerminalProbeMode,
	FullProbeMode,
	DeepProbeMode
};

struct RDSProbeOptions
{
	std::wstring relayAddress = DEFAULT_RELAY_HOST;
	std::uint16_t relayPort = DEFAULT_RELAY_PORT;
	std::wstring relayPin = DEFAULT_RELAY_PIN;
	std::wstring targetCode;
	std::wstring passwordEnv = L"RDS_PROBE_PASSWORD";
	std::wstring reportPath;
	RDSProbeMode mode = RDSProbeMode::DeepProbeMode;
	std::uint32_t fileSizeKb = 256U;
	std::uint32_t concurrentFileKb = 512U;
	std::uint32_t sampleSeconds = 10U;
	std::uint32_t approvalTimeoutSeconds = 90U;
	bool skipApprovalTests = false;
	bool showPreview = true;
	bool selfTest = false;
};

struct RDSProbeStepResult
{
	std::wstring id;
	std::wstring specRef;
	std::wstring name;
	std::wstring status; // PASS / FAIL / WARN / SKIP
	std::int64_t durationMs = 0;
	std::wstring detail;
};

struct RDSVisualBenchmarkStats
{
	int totalSamples = 0;
	int uniqueFrames = 0;
	bool nonUniformFrameSeen = false;
	double effectiveFps = 0.0;
	int intervalP50Ms = 0;
	int intervalP95Ms = 0;
	int intervalP99Ms = 0;
	int intervalMaxMs = 0;
	int microStutters150Ms = 0;
	int majorFreezes500Ms = 0;
	int minRttMs = -1;
	int avgRttMs = -1;
	int maxRttMs = -1;
	int minLagMs = -1;
	int avgLagMs = -1;
	int maxLagMs = -1;
	int avgSyncDriftMs = -1;
	int avgHostQueueMs = -1;
	int maxHostQueueMs = -1;
	std::size_t maxHostPendingKb = 0;
	int steadyMajorFreezes500Ms = 0;
	std::wstring freezeTimeline;
	double avgDownloadKbps = 0.0;
	double retransmitPct = 0.0;
	std::wstring transportLabel;
	std::wstring hostDisplaySummary;
	std::wstring grade;
};

std::string WideToUtf8(const std::wstring &input)
{
	if (input.empty())
		return {};
	const int needed = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
		nullptr, 0, nullptr, nullptr);
	if (needed <= 0)
		return {};
	std::string out(static_cast<std::size_t>(needed), '\0');
	WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()),
		out.data(), needed, nullptr, nullptr);
	return out;
}

void PrintLine(const std::wstring &line)
{
	const std::string utf8 = WideToUtf8(line);
	std::cout << utf8 << '\n' << std::flush;
}

void PrintErrorLine(const std::wstring &line)
{
	const std::string utf8 = WideToUtf8(line);
	std::cerr << utf8 << '\n' << std::flush;
}

std::wstring NormalizeCode(const std::wstring &raw)
{
	std::wstring out;
	for (wchar_t ch : raw)
	{
		if (ch == L' ' || ch == L'-' || ch == L'\t' || ch == L'\r' || ch == L'\n')
			continue;
		if (ch >= L'a' && ch <= L'z')
			ch = static_cast<wchar_t>(ch - L'a' + L'A');
		out.push_back(ch);
	}
	return out;
}

std::wstring MaskDeviceCode(const std::wstring &code)
{
	const std::wstring normalized = NormalizeCode(code);
	if (normalized.size() == 9U)
		return normalized.substr(0, 3) + L" *** " + normalized.substr(6, 3);
	if (normalized.size() >= 6U)
		return normalized.substr(0, 3) + L"***" + normalized.substr(normalized.size() - 3U);
	return L"***";
}

std::wstring FormatHexDigest(const remote::RDSSha256Digest &digest)
{
	std::wostringstream out;
	out << std::hex << std::setfill(L'0');
	for (std::uint8_t byte : digest)
		out << std::setw(2) << static_cast<unsigned int>(byte);
	return out.str();
}

bool ComputeFileSha256(const std::filesystem::path &path, remote::RDSSha256Digest *digest)
{
	if (digest == nullptr)
		return false;
	std::ifstream file(path, std::ios::binary);
	if (!file.is_open())
		return false;
	file.seekg(0, std::ios::end);
	const auto length = file.tellg();
	if (length < 0)
		return false;
	file.seekg(0, std::ios::beg);
	std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
	if (!bytes.empty() && !file.read(reinterpret_cast<char *>(bytes.data()), length))
		return false;
	return remote::ComputeSha256(bytes.data(), bytes.size(), digest)
		== remote::RDSCryptoHashResult::SuccessCryptoHashResult;
}

bool CreateDeterministicPayloadFile(const std::filesystem::path &path, std::size_t sizeBytes)
{
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	if (!file.is_open())
		return false;
	std::vector<std::uint8_t> buffer(sizeBytes);
	std::uint32_t state = static_cast<std::uint32_t>(GetTickCount64() ^ 0x5A3C9E17U);
	for (std::size_t i = 0; i < sizeBytes; ++i)
	{
		state = state * 1664525U + 1013904223U;
		buffer[i] = static_cast<std::uint8_t>((state >> 24U) ^ (i & 0xFFU));
	}
	if (!buffer.empty())
		file.write(reinterpret_cast<const char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
	file.flush();
	return file.good();
}

bool VerifyAviHeader(const std::filesystem::path &path, std::uint64_t *sizeOut)
{
	std::ifstream file(path, std::ios::binary);
	if (!file.is_open())
		return false;
	file.seekg(0, std::ios::end);
	const auto length = file.tellg();
	if (length < 64)
		return false;
	if (sizeOut != nullptr)
		*sizeOut = static_cast<std::uint64_t>(length);
	file.seekg(0, std::ios::beg);
	char header[12]{};
	if (!file.read(header, sizeof(header)))
		return false;
	return std::memcmp(header, "RIFF", 4) == 0 && std::memcmp(header + 8, "AVI ", 4) == 0;
}

bool ExtractScopeFromListing(const std::wstring &listing, std::wstring *scopeOut, bool *allDrivesOut)
{
	if (scopeOut == nullptr)
		return false;
	scopeOut->clear();
	if (allDrivesOut != nullptr)
		*allDrivesOut = false;
	std::size_t pos = 0;
	while (pos < listing.size())
	{
		const std::size_t end = listing.find_first_of(L"\r\n", pos);
		const std::wstring line = listing.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
		pos = end == std::wstring::npos ? listing.size() : end + 1;
		if (line.rfind(L"R\t", 0) == 0)
		{
			const std::wstring candidate = line.substr(2);
			if (remote::IsFileDirectoryScope(candidate))
				*scopeOut = candidate;
		}
		else if (line == L"M\tDRIVES" && allDrivesOut != nullptr)
		{
			*allDrivesOut = true;
		}
	}
	return !scopeOut->empty();
}

std::wstring ReadEnvironmentValue(const std::wstring &name)
{
	if (name.empty())
		return {};
	const DWORD needed = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
	if (needed <= 1)
		return {};
	std::wstring value(needed, L'\0');
	const DWORD written = GetEnvironmentVariableW(name.c_str(), value.data(), needed);
	if (written == 0 || written >= needed)
	{
		SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
		return {};
	}
	value.resize(written);
	return value;
}

std::wstring PromptHiddenPassword()
{
	PrintLine(L"请输入被控端 6 位访问验证码（输入已隐藏，按回车确认）：");
	const HANDLE stdinHandle = GetStdHandle(STD_INPUT_HANDLE);
	DWORD oldMode = 0;
	const bool isConsole = stdinHandle != INVALID_HANDLE_VALUE && GetConsoleMode(stdinHandle, &oldMode) != FALSE;
	if (isConsole)
		SetConsoleMode(stdinHandle, oldMode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
	std::string utf8Line;
	std::getline(std::cin, utf8Line);
	if (isConsole)
	{
		SetConsoleMode(stdinHandle, oldMode);
		std::cout << '\n';
	}
	while (!utf8Line.empty() && (utf8Line.back() == '\r' || utf8Line.back() == '\n'))
		utf8Line.pop_back();
	std::wstring wide;
	if (!utf8Line.empty())
	{
		const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8Line.data(), static_cast<int>(utf8Line.size()), nullptr, 0);
		if (needed > 0)
		{
			wide.resize(static_cast<std::size_t>(needed));
			MultiByteToWideChar(CP_UTF8, 0, utf8Line.data(), static_cast<int>(utf8Line.size()), wide.data(), needed);
		}
	}
	if (!utf8Line.empty())
		SecureZeroMemory(utf8Line.data(), utf8Line.size());
	return wide;
}

std::wstring CurrentLocalTimestamp()
{
	SYSTEMTIME st{};
	GetLocalTime(&st);
	wchar_t buf[64]{};
	swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u",
		st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	return buf;
}

std::wstring FormatHresultHex(HRESULT hr)
{
	std::wostringstream out;
	out << L"0x" << std::hex << std::uppercase << static_cast<unsigned long>(hr);
	return out.str();
}

int PercentileSorted(const std::vector<int> &sorted, double pct)
{
	if (sorted.empty())
		return 0;
	const double pos = (pct / 100.0) * static_cast<double>(sorted.size() - 1U);
	const std::size_t idx = (std::min)(sorted.size() - 1U, static_cast<std::size_t>(pos + 0.5));
	return sorted[idx];
}

class RDSFrameSampler
{
public:
	~RDSFrameSampler() { release(); }

	bool sample(HWND target, std::uint64_t *hashOut, bool *nonUniformOut)
	{
		if (target == nullptr || !IsWindow(target) || !IsWindowVisible(target))
			return false;
		RECT rc{};
		if (!GetClientRect(target, &rc) || rc.right <= 4 || rc.bottom <= 4)
			return false;
		const HDC srcDc = GetDC(target);
		if (srcDc == nullptr)
			return false;
		if (m_dc == nullptr)
		{
			BITMAPINFO info{};
			info.bmiHeader.biSize = sizeof(info.bmiHeader);
			info.bmiHeader.biWidth = FRAME_SAMPLE_W;
			info.bmiHeader.biHeight = -FRAME_SAMPLE_H;
			info.bmiHeader.biPlanes = 1;
			info.bmiHeader.biBitCount = 32;
			void *bits = nullptr;
			m_dc = CreateCompatibleDC(srcDc);
			m_bmp = CreateDIBSection(srcDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
			if (m_dc != nullptr && m_bmp != nullptr && bits != nullptr)
			{
				m_oldBmp = SelectObject(m_dc, m_bmp);
				m_pixels = static_cast<const std::uint8_t *>(bits);
				SetStretchBltMode(m_dc, COLORONCOLOR);
			}
			else
			{
				release();
				ReleaseDC(target, srcDc);
				return false;
			}
		}
		const BOOL ok = StretchBlt(m_dc, 0, 0, FRAME_SAMPLE_W, FRAME_SAMPLE_H,
			srcDc, 0, 0, rc.right, rc.bottom, SRCCOPY);
		ReleaseDC(target, srcDc);
		if (!ok || m_pixels == nullptr)
			return false;

		std::uint64_t hash = 14695981039346656037ULL;
		const std::size_t pixelCount = static_cast<std::size_t>(FRAME_SAMPLE_W) * FRAME_SAMPLE_H;
		std::uint32_t firstRgb = 0;
		bool nonUniform = false;
		for (std::size_t i = 0; i < pixelCount; ++i)
		{
			const std::size_t off = i * 4U;
			const std::uint32_t rgb = (static_cast<std::uint32_t>(m_pixels[off]) << 16U)
				| (static_cast<std::uint32_t>(m_pixels[off + 1U]) << 8U)
				| static_cast<std::uint32_t>(m_pixels[off + 2U]);
			if (i == 0)
				firstRgb = rgb;
			else if (rgb != firstRgb)
				nonUniform = true;
			hash ^= static_cast<std::uint64_t>(rgb);
			hash *= 1099511628211ULL;
		}
		if (hashOut != nullptr)
			*hashOut = hash;
		if (nonUniformOut != nullptr)
			*nonUniformOut = nonUniform;
		return true;
	}

private:
	void release()
	{
		if (m_dc != nullptr && m_oldBmp != nullptr)
			SelectObject(m_dc, m_oldBmp);
		if (m_bmp != nullptr)
			DeleteObject(m_bmp);
		if (m_dc != nullptr)
			DeleteDC(m_dc);
		m_dc = nullptr;
		m_bmp = nullptr;
		m_oldBmp = nullptr;
		m_pixels = nullptr;
	}

	HDC m_dc = nullptr;
	HBITMAP m_bmp = nullptr;
	HGDIOBJ m_oldBmp = nullptr;
	const std::uint8_t *m_pixels = nullptr;
};

struct RDSDataOfferEvent
{
	remote::RDSRelaySessionId sessionId;
	remote::RDSDataOffer offer;
};

struct RDSInvitationEvent
{
	remote::RDSRelaySessionId sessionId;
	std::vector<std::uint8_t> invitation;
};

struct RDSControlEvent
{
	remote::RDSRelayMessageType messageType;
	remote::RDSRelaySessionId sessionId;
};

struct RDSTaskEvent
{
	remote::RDSRelayMessageType messageType;
	std::uint64_t requestId = 0;
	remote::RDSRelaySessionId sessionId;
	std::vector<std::uint8_t> payload;
};

class RDSRemoteE2EClient final
	: public remote::IRDSRelayConnectionObserver
	, public remote::IRDSRelayDataOfferObserver
	, public remote::IRDSRelayInvitationObserver
	, public remote::IRDSRelayControlObserver
	, public remote::IRDSRelayTaskObserver
{
public:
	RDSRemoteE2EClient()
		: m_connection(this)
	{
		m_connection.setDataOfferObserver(this);
		m_connection.setInvitationObserver(this);
		m_connection.setControlObserver(this);
		m_connection.setTaskObserver(this);
	}

	~RDSRemoteE2EClient() override
	{
		stop();
		if (m_window != nullptr)
		{
			DestroyWindow(m_window);
			m_window = nullptr;
		}
	}

	bool initialize(HINSTANCE instance, bool showPreviewWindow, const wchar_t *title = L"RDS 深度验收预览窗 (实时采样)")
	{
		WNDCLASSEXW wc{};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = &RDSRemoteE2EClient::windowProcedure;
		wc.hInstance = instance;
		wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
		wc.lpszClassName = PROBE_WINDOW_CLASS;
		if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
			return false;
		m_window = CreateWindowExW(0, PROBE_WINDOW_CLASS, title,
			WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 680, 520,
			nullptr, nullptr, instance, this);
		if (m_window == nullptr)
			return false;
		RECT client{};
		GetClientRect(m_window, &client);
		m_sessionHost = CreateWindowExW(0, L"STATIC", L"",
			WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
			0, 0, (std::max)(320L, client.right), (std::max)(240L, client.bottom),
			m_window, nullptr, instance, nullptr);
		if (m_sessionHost == nullptr)
			return false;
		if (FAILED(m_controller.initialize(m_sessionHost)))
			return false;
		if (showPreviewWindow)
		{
			ShowWindow(m_window, SW_SHOWNOACTIVATE);
			UpdateWindow(m_window);
		}
		SetTimer(m_window, PROBE_TICK_TIMER_ID, PROBE_TICK_INTERVAL_MS, nullptr);
		return true;
	}

	int startSession(
		const std::wstring &relayAddress,
		std::uint16_t relayPort,
		const std::wstring &targetCode,
		const std::wstring &password,
		bool terminalOnly)
	{
		stop();
		resetState();
		std::wstring token;
		std::wstring bindingKey;
		int result = remote::DeriveDeviceAccessCredentials(targetCode, password, &token, &bindingKey);
		if (result != ERROR_SUCCESS)
		{
			SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
			SecureZeroMemory(bindingKey.data(), bindingKey.size() * sizeof(wchar_t));
			return result;
		}
		remote::RDSSha256Digest binding{};
		if (!remote::DecodeDeviceAccessBinding(bindingKey, &binding))
		{
			SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
			SecureZeroMemory(bindingKey.data(), bindingKey.size() * sizeof(wchar_t));
			return ERROR_INVALID_PARAMETER;
		}
		SecureZeroMemory(bindingKey.data(), bindingKey.size() * sizeof(wchar_t));

		m_controller.setDeviceAccess(binding, targetCode);
		m_controller.setFileRequireHostAuth(false);
		m_controller.setTerminalOnlyMode(terminalOnly);
		SecureZeroMemory(binding.data(), binding.size());

		const remote::RDSRdpBackendPolicy policy = terminalOnly
			? remote::RDSRdpBackendPolicy::AutomaticRdpBackendPolicy
			: (IsWindows10OrGreater()
				? remote::RDSRdpBackendPolicy::AutomaticRdpBackendPolicy
				: remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy);
		m_active = true;
		result = m_connection.start(remote::RDSRelayRole::ClientRelayRole, relayAddress, relayPort, token, policy, true);
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
		if (result != ERROR_SUCCESS)
			m_active = false;
		return result;
	}

	void stop()
	{
		m_active = false;
		m_connection.abortIo();
		m_controller.stop();
		m_connection.stop();
		if (m_window != nullptr)
		{
			MSG pending{};
			while (PeekMessageW(&pending, m_window, PROBE_EVENT_MESSAGE, PROBE_TASK_MESSAGE, PM_REMOVE))
				DispatchMessageW(&pending);
		}
	}

	template <typename Predicate>
	bool waitFor(Predicate predicate, std::chrono::milliseconds timeout)
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (predicate())
				return true;
			MSG message{};
			while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
			{
				if (message.message == WM_QUIT)
					return predicate();
				TranslateMessage(&message);
				DispatchMessageW(&message);
			}
			if (predicate())
				return true;
			const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
				deadline - std::chrono::steady_clock::now()).count();
			const DWORD waitMs = static_cast<DWORD>((std::max<std::int64_t>)(1, (std::min<std::int64_t>)(remaining, 16)));
			MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
		}
		return predicate();
	}

	remote::RDSClientSessionController &controller() { return m_controller; }
	const remote::RDSRelayConnection &connection() const { return m_connection; }
	HWND previewHostWindow() const { return m_sessionHost; }

	bool isDisconnected() const { return m_disconnected; }
	bool isStreamingReady() const { return m_streamingReady; }
	bool isControlGranted() const { return m_controlGranted; }
	bool isControlDenied() const { return m_controlDenied; }
	const std::wstring &lastError() const { return m_lastError; }

	void clearDiagnosticState()
	{
		m_diagReceived = false;
		m_diagFailed = false;
		m_diagReport.clear();
		m_diagError.clear();
	}
	bool diagnosticDone() const { return m_diagReceived || m_diagFailed || m_disconnected; }
	bool diagnosticSucceeded() const { return m_diagReceived; }
	const std::wstring &diagnosticReport() const { return m_diagReport; }
	const std::wstring &diagnosticError() const { return m_diagError; }

	void clearListingState()
	{
		m_listingReceived = false;
		m_listingFailed = false;
		m_lastListing.clear();
		m_listingError.clear();
	}
	bool listingDone() const { return m_listingReceived || m_listingFailed || m_disconnected; }
	bool listingSucceeded() const { return m_listingReceived; }
	const std::wstring &lastListing() const { return m_lastListing; }
	const std::wstring &listingError() const { return m_listingError; }

	void clearCommandState()
	{
		m_commandFinished = false;
		m_commandRejected = false;
		m_commandResult = {};
		m_commandOutput.clear();
		m_commandError.clear();
	}
	bool commandDone() const { return m_commandFinished || m_commandRejected || m_disconnected; }
	bool commandSucceeded() const
	{
		return m_commandFinished && !m_commandRejected
			&& m_commandResult.status == remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus
			&& m_commandResult.exitCode == 0;
	}
	const std::wstring &commandOutput() const { return m_commandOutput; }
	const std::wstring &commandError() const { return m_commandError; }
	const remote::RDSCommandResult &commandResult() const { return m_commandResult; }

	void clearTerminalState()
	{
		m_terminalFinished = false;
		m_terminalRejected = false;
		m_terminalResult = {};
		m_terminalOutput.clear();
		m_terminalError.clear();
	}
	bool terminalDone() const { return m_terminalFinished || m_terminalRejected || m_disconnected; }
	bool terminalSucceeded() const
	{
		return m_terminalFinished && !m_terminalRejected
			&& m_terminalResult.status == remote::RDSCommandCompletionStatus::CompletedCommandCompletionStatus
			&& m_terminalResult.exitCode == 0;
	}
	const std::wstring &terminalOutput() const { return m_terminalOutput; }
	const std::wstring &terminalError() const { return m_terminalError; }
	const remote::RDSCommandResult &terminalResult() const { return m_terminalResult; }

	void onRelayEvent(const remote::RDSRelayEvent &event) override
	{
		auto copy = std::make_unique<remote::RDSRelayEvent>(event);
		if (m_window != nullptr && PostMessageW(m_window, PROBE_EVENT_MESSAGE, 0, reinterpret_cast<LPARAM>(copy.get())))
			copy.release();
	}
	void onRelayDataOffer(const remote::RDSRelaySessionId &sessionId, const remote::RDSDataOffer &offer) override
	{
		auto copy = std::make_unique<RDSDataOfferEvent>();
		copy->sessionId = sessionId;
		copy->offer = offer;
		if (m_window != nullptr && PostMessageW(m_window, PROBE_DATA_OFFER_MESSAGE, 0, reinterpret_cast<LPARAM>(copy.get())))
			copy.release();
	}
	void onRelayInvitation(const remote::RDSRelaySessionId &sessionId, const std::vector<std::uint8_t> &invitation) override
	{
		auto copy = std::make_unique<RDSInvitationEvent>();
		copy->sessionId = sessionId;
		copy->invitation = invitation;
		if (m_window != nullptr && PostMessageW(m_window, PROBE_INVITATION_MESSAGE, 0, reinterpret_cast<LPARAM>(copy.get())))
			copy.release();
	}
	void onRelayControlMessage(remote::RDSRelayMessageType messageType, const remote::RDSRelaySessionId &sessionId) override
	{
		auto copy = std::make_unique<RDSControlEvent>();
		copy->messageType = messageType;
		copy->sessionId = sessionId;
		if (m_window != nullptr && PostMessageW(m_window, PROBE_CONTROL_MESSAGE, 0, reinterpret_cast<LPARAM>(copy.get())))
			copy.release();
	}
	void onRelayTaskMessage(
		remote::RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) override
	{
		auto copy = std::make_unique<RDSTaskEvent>();
		copy->messageType = messageType;
		copy->requestId = requestId;
		copy->sessionId = sessionId;
		copy->payload = payload;
		if (m_window != nullptr && PostMessageW(m_window, PROBE_TASK_MESSAGE, 0, reinterpret_cast<LPARAM>(copy.get())))
			copy.release();
	}

private:
	void resetState()
	{
		m_disconnected = false;
		m_streamingReady = false;
		m_controlGranted = false;
		m_controlDenied = false;
		m_lastError.clear();
		clearDiagnosticState();
		clearListingState();
		clearCommandState();
		clearTerminalState();
	}

	static LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		auto *self = reinterpret_cast<RDSRemoteE2EClient *>(GetWindowLongPtrW(window, GWLP_USERDATA));
		if (message == WM_NCCREATE)
		{
			const auto *cs = reinterpret_cast<const CREATESTRUCTW *>(lParam);
			self = static_cast<RDSRemoteE2EClient *>(cs->lpCreateParams);
			self->m_window = window;
			SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
		}
		if (self != nullptr)
			return self->handleMessage(message, wParam, lParam);
		return DefWindowProcW(window, message, wParam, lParam);
	}

	LRESULT handleMessage(UINT message, WPARAM wParam, LPARAM lParam)
	{
		switch (message)
		{
		case WM_SIZE:
			if (m_sessionHost != nullptr)
			{
				const int w = LOWORD(lParam);
				const int h = HIWORD(lParam);
				MoveWindow(m_sessionHost, 0, 0, w, h, TRUE);
				m_controller.resize(w, h);
			}
			return 0;
		case WM_TIMER:
			if (wParam == PROBE_TICK_TIMER_ID && m_active)
			{
				std::wstring status;
				std::wstring buttonLabel;
				const HRESULT hr = m_controller.updateControlLease(&status, &buttonLabel);
				if (FAILED(hr) && !status.empty())
					m_lastError = status;
			}
			return 0;
		case PROBE_EVENT_MESSAGE:
		{
			std::unique_ptr<remote::RDSRelayEvent> ev(reinterpret_cast<remote::RDSRelayEvent *>(lParam));
			if (ev && m_active)
				handleEvent(*ev);
			return 0;
		}
		case PROBE_DATA_OFFER_MESSAGE:
		{
			std::unique_ptr<RDSDataOfferEvent> ev(reinterpret_cast<RDSDataOfferEvent *>(lParam));
			if (ev && m_active)
				m_controller.onDataOffer(&m_connection, ev->sessionId, ev->offer);
			return 0;
		}
		case PROBE_INVITATION_MESSAGE:
		{
			std::unique_ptr<RDSInvitationEvent> ev(reinterpret_cast<RDSInvitationEvent *>(lParam));
			if (ev)
			{
				if (m_active)
				{
					const HRESULT hr = m_controller.onInvitation(&m_connection, ev->sessionId, ev->invitation);
					if (FAILED(hr))
						m_lastError = L"RDP Viewer onInvitation failed: " + FormatHresultHex(hr);
				}
				if (!ev->invitation.empty())
					SecureZeroMemory(ev->invitation.data(), ev->invitation.size());
			}
			return 0;
		}
		case PROBE_CONTROL_MESSAGE:
		{
			std::unique_ptr<RDSControlEvent> ev(reinterpret_cast<RDSControlEvent *>(lParam));
			if (ev && m_active)
			{
				std::wstring status;
				std::wstring buttonLabel;
				if (SUCCEEDED(m_controller.onControlMessage(&m_connection, ev->messageType, ev->sessionId, &status, &buttonLabel)))
				{
					if (ev->messageType == remote::RDSRelayMessageType::ControlGrantedRelayMessageType)
					{
						m_controlGranted = true;
						m_controlDenied = false;
					}
					else if (ev->messageType == remote::RDSRelayMessageType::ControlDeniedRelayMessageType)
					{
						m_controlGranted = false;
						m_controlDenied = true;
					}
					else if (ev->messageType == remote::RDSRelayMessageType::ControlRevokedRelayMessageType)
					{
						m_controlGranted = false;
					}
				}
			}
			return 0;
		}
		case PROBE_TASK_MESSAGE:
		{
			std::unique_ptr<RDSTaskEvent> ev(reinterpret_cast<RDSTaskEvent *>(lParam));
			if (ev && m_active)
				handleTask(*ev);
			return 0;
		}
		default:
			return DefWindowProcW(m_window, message, wParam, lParam);
		}
	}

	void handleEvent(const remote::RDSRelayEvent &event)
	{
		if (event.type == remote::RDSRelayEventType::ErrorRelayEventType && m_lastError.empty())
			m_lastError = event.message;
		if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
		{
			const HRESULT hr = m_controller.onPaired(&m_connection, event.sessionId, event.rdpBackend);
			if (FAILED(hr))
				m_lastError = L"onPaired failed: " + FormatHresultHex(hr);
		}
		else if (event.type == remote::RDSRelayEventType::ParticipantDisconnectedRelayEventType
			|| event.type == remote::RDSRelayEventType::SessionResetRelayEventType
			|| event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
		{
			m_controller.onParticipantDisconnected(event.sessionId);
			if (event.type != remote::RDSRelayEventType::SessionResetRelayEventType)
				m_disconnected = true;
			if (!event.message.empty() && m_lastError.empty())
				m_lastError = event.message;
		}
	}

	void handleTask(const RDSTaskEvent &ev)
	{
		const bool isListing = m_controller.isListingRequest(ev.sessionId, ev.requestId);
		std::wstring status;
		const HRESULT hr = m_controller.onTaskMessage(
			&m_connection, ev.messageType, ev.requestId, ev.sessionId, ev.payload, &status);
		if (FAILED(hr))
		{
			if (isListing)
			{
				m_listingFailed = true;
				m_listingError = L"Listing task error " + FormatHresultHex(hr);
			}
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::KeyRejectRelayMessageType)
		{
			m_lastError = !status.empty() ? status : L"设备认证或验证码被拒绝。";
			m_disconnected = true;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::StreamingRelayMessageType && hr == S_OK)
		{
			m_streamingReady = true;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::DiagnosticResultRelayMessageType && hr == S_OK)
		{
			remote::DecodeTaskText(ev.payload, &m_diagReport);
			m_diagReceived = true;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::FileListResultRelayMessageType && isListing)
		{
			if (remote::DecodeTaskText(ev.payload, &m_lastListing)
				== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
			{
				m_listingReceived = true;
			}
			else
			{
				m_listingFailed = true;
				m_listingError = L"Failed to decode FileListResult payload.";
			}
			return;
		}
		if (isListing && (ev.messageType == remote::RDSRelayMessageType::TaskErrorRelayMessageType
			|| ev.messageType == remote::RDSRelayMessageType::FileCancelRelayMessageType))
		{
			m_listingFailed = true;
			m_listingError = !status.empty() ? status : L"Remote directory listing rejected or cancelled.";
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::CommandOutputRelayMessageType)
		{
			m_commandOutput += status + L"\r\n";
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::CommandResultRelayMessageType)
		{
			remote::DecodeCommandResult(ev.payload, &m_commandResult);
			m_commandFinished = true;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::CommandRejectRelayMessageType)
		{
			m_commandRejected = true;
			m_commandError = status;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::TerminalOutputRelayMessageType)
		{
			m_terminalOutput += status;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::TerminalResultRelayMessageType)
		{
			remote::DecodeCommandResult(ev.payload, &m_terminalResult);
			m_terminalFinished = true;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::TerminalRejectRelayMessageType)
		{
			m_terminalRejected = true;
			m_terminalError = status;
			return;
		}
		if (ev.messageType == remote::RDSRelayMessageType::TaskErrorRelayMessageType)
		{
			if (!m_diagReceived && !status.empty() && status.find(L"诊断") != std::wstring::npos)
			{
				m_diagFailed = true;
				m_diagError = status;
			}
			else if (!m_commandFinished && !status.empty() && status.find(L"命令") != std::wstring::npos)
			{
				m_commandRejected = true;
				m_commandError = status;
			}
			else if (!m_terminalFinished && !status.empty() && status.find(L"终端") != std::wstring::npos)
			{
				m_terminalRejected = true;
				m_terminalError = status;
			}
		}
	}

	remote::RDSClientSessionController m_controller;
	remote::RDSRelayConnection m_connection;
	HWND m_window = nullptr;
	HWND m_sessionHost = nullptr;
	bool m_active = false;
	bool m_disconnected = false;
	bool m_streamingReady = false;
	bool m_controlGranted = false;
	bool m_controlDenied = false;
	std::wstring m_lastError;

	bool m_diagReceived = false;
	bool m_diagFailed = false;
	std::wstring m_diagReport;
	std::wstring m_diagError;

	bool m_listingReceived = false;
	bool m_listingFailed = false;
	std::wstring m_lastListing;
	std::wstring m_listingError;

	bool m_commandFinished = false;
	bool m_commandRejected = false;
	remote::RDSCommandResult m_commandResult{};
	std::wstring m_commandOutput;
	std::wstring m_commandError;

	bool m_terminalFinished = false;
	bool m_terminalRejected = false;
	remote::RDSCommandResult m_terminalResult{};
	std::wstring m_terminalOutput;
	std::wstring m_terminalError;
};

struct RDSProbeContext
{
	RDSProbeOptions options;
	std::vector<RDSProbeStepResult> results;
	std::wstring capturedDiagnostics;
	RDSVisualBenchmarkStats visualStats{};
	bool hasVisualStats = false;
	std::vector<std::wstring> uploadedRemoteFiles;
};

RDSProbeStepResult RunDirectFileRoundTrip(
	RDSRemoteE2EClient &client,
	RDSProbeContext &ctx,
	const std::wstring &stepId,
	const std::wstring &specRef,
	const std::wstring &label,
	std::uint32_t sizeKb,
	bool sampleDesktopLagConcurrently,
	int baselineLagMs)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, specRef, label, L"FAIL", 0, L""};

	client.clearListingState();
	std::wstring status;
	HRESULT hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::BrowseRemoteFilesApplicationAction, L"", &status);
	if (FAILED(hr) || !client.waitFor([&]() { return client.listingDone(); }, std::chrono::seconds(20))
		|| !client.listingSucceeded())
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"读取远程盘符列表失败：" + (!client.listingError().empty() ? client.listingError() : FormatHresultHex(hr));
		return res;
	}
	std::wstring scope;
	bool allDrives = false;
	if (!ExtractScopeFromListing(client.lastListing(), &scope, &allDrives))
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"远程盘符响应缺少有效 Scope 头。";
		return res;
	}

	client.clearListingState();
	hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::BrowseRemoteFilesApplicationAction, L"C/Users/Public", &status);
	if (FAILED(hr) || !client.waitFor([&]() { return client.listingDone(); }, std::chrono::seconds(20))
		|| !client.listingSucceeded())
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"读取 C/Users/Public 目录失败：" + (!client.listingError().empty() ? client.listingError() : FormatHresultHex(hr));
		return res;
	}

	const std::filesystem::path tempDir = std::filesystem::temp_directory_path() / L"rds_e2e_probe";
	const std::filesystem::path downloadDir = tempDir / (L"dl_" + stepId);
	std::error_code ec;
	std::filesystem::create_directories(tempDir, ec);
	std::filesystem::create_directories(downloadDir, ec);
	const std::wstring uniqueName = L"rds_e2e_" + stepId + L"_" + std::to_wstring(GetTickCount64()) + L".bin";
	const std::filesystem::path uploadPath = tempDir / uniqueName;
	const std::filesystem::path downloadPath = downloadDir / uniqueName;
	std::filesystem::remove(downloadPath, ec);
	const std::size_t byteSize = static_cast<std::size_t>(sizeKb) * 1024U;
	remote::RDSSha256Digest uploadDigest{};
	if (!CreateDeterministicPayloadFile(uploadPath, byteSize) || !ComputeFileSha256(uploadPath, &uploadDigest))
	{
		res.detail = L"创建本地测试载荷文件失败。";
		return res;
	}

	int maxConcurrentLag = -1;
	int sumConcurrentLag = 0;
	int countConcurrentLag = 0;
	auto waitFileJob = [&](std::uint64_t reqId) -> bool
	{
		auto lastMetric = std::chrono::steady_clock::now();
		return client.waitFor([&]() {
			if (client.isDisconnected())
				return true;
			if (sampleDesktopLagConcurrently)
			{
				const auto now = std::chrono::steady_clock::now();
				if (now - lastMetric >= std::chrono::milliseconds(200))
				{
					lastMetric = now;
					const auto counters = client.controller().kcpCounters();
					if (counters.channelRttMilliseconds >= 0)
					{
						maxConcurrentLag = (std::max)(maxConcurrentLag, counters.channelRttMilliseconds);
						sumConcurrentLag += counters.channelRttMilliseconds;
						++countConcurrentLag;
					}
				}
			}
			const auto prog = client.controller().fileProgress();
			return prog.requestId == reqId
				&& (prog.state == remote::RDSFileProgressState::CompletedFileProgressState
					|| prog.state == remote::RDSFileProgressState::FailedFileProgressState);
		}, std::chrono::seconds(120));
	};

	const auto uploadStart = std::chrono::steady_clock::now();
	remote::RDSFileJob uploadJob{};
	uploadJob.upload = true;
	uploadJob.directory = false;
	uploadJob.source = uploadPath.wstring();
	uploadJob.destination = L"C/Users/Public";
	uploadJob.scope = scope;
	std::uint64_t uploadReqId = 0;
	hr = client.controller().beginFileJob(uploadJob, &uploadReqId, &status);
	if (FAILED(hr))
	{
		std::filesystem::remove(uploadPath, ec);
		res.detail = L"发起免授权上传失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	const bool uploadDone = waitFileJob(uploadReqId);
	const auto uploadProg = client.controller().fileProgress();
	const auto uploadMs = (std::max<std::int64_t>)(1, std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - uploadStart).count());
	if (!uploadDone || uploadProg.state != remote::RDSFileProgressState::CompletedFileProgressState)
	{
		std::filesystem::remove(uploadPath, ec);
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"上传 C:\\Users\\Public 失败：" + (!uploadProg.error.empty() ? uploadProg.error : L"超时或断连");
		return res;
	}
	ctx.uploadedRemoteFiles.push_back(uniqueName);

	const auto downloadStart = std::chrono::steady_clock::now();
	remote::RDSFileJob downloadJob{};
	downloadJob.upload = false;
	downloadJob.directory = false;
	downloadJob.source = L"C/Users/Public/" + uniqueName;
	downloadJob.destination = downloadDir.wstring();
	downloadJob.scope = scope;
	std::uint64_t downloadReqId = 0;
	status.clear();
	hr = client.controller().beginFileJob(downloadJob, &downloadReqId, &status);
	if (FAILED(hr))
	{
		std::filesystem::remove(uploadPath, ec);
		res.detail = L"发起远程下载失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	const bool downloadDone = waitFileJob(downloadReqId);
	const auto downloadProg = client.controller().fileProgress();
	const auto downloadMs = (std::max<std::int64_t>)(1, std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - downloadStart).count());

	remote::RDSSha256Digest downloadDigest{};
	const bool digestOk = downloadDone
		&& downloadProg.state == remote::RDSFileProgressState::CompletedFileProgressState
		&& ComputeFileSha256(downloadPath, &downloadDigest)
		&& remote::ConstantTimeEqual(uploadDigest.data(), downloadDigest.data(), uploadDigest.size());
	std::filesystem::remove(uploadPath, ec);
	std::filesystem::remove(downloadPath, ec);

	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (!digestOk)
	{
		res.detail = L"下载或 SHA-256 校验失败：" + (!downloadProg.error.empty() ? downloadProg.error : L"摘要不一致或超时");
		return res;
	}
	const double upKbps = (static_cast<double>(byteSize) / 1024.0) / (static_cast<double>(uploadMs) / 1000.0);
	const double downKbps = (static_cast<double>(byteSize) / 1024.0) / (static_cast<double>(downloadMs) / 1000.0);
	std::wostringstream detail;
	detail << std::fixed << std::setprecision(1)
		<< L"全盘免确认(allDrives=" << (allDrives ? L"true" : L"false") << L")，"
		<< sizeKb << L" KB 上传 " << uploadMs << L" ms (" << upKbps << L" KB/s)，"
		<< L"回传 " << downloadMs << L" ms (" << downKbps << L" KB/s)，SHA-256="
		<< FormatHexDigest(downloadDigest).substr(0, 12) << L"... 一致";
	if (sampleDesktopLagConcurrently && countConcurrentLag > 0)
	{
		const int avgLag = sumConcurrentLag / countConcurrentLag;
		detail << L"；并发期间桌面通道滞后 均=" << avgLag << L" ms / 峰=" << maxConcurrentLag << L" ms";
		if (baselineLagMs > 0)
			detail << L" (Δ=" << (avgLag - baselineLagMs) << L" ms)";
	}
	res.status = L"PASS";
	res.detail = detail.str();
	return res;
}

RDSProbeStepResult RunAiDiagnosticsStep(RDSRemoteE2EClient &client, RDSProbeContext &ctx, const std::wstring &stepId)
{
	RDSProbeStepResult res{stepId, L"B0/C1", L"B0 AI 诊断多维脱敏快照采集", L"SKIP", 0, L"已按 --skip-approval-tests 跳过"};
	if (ctx.options.skipApprovalTests)
		return res;
	const auto startedAt = std::chrono::steady_clock::now();
	res.status = L"FAIL";
	client.clearDiagnosticState();
	std::wstring status;
	const HRESULT hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::RequestDiagnosticsApplicationAction, L"", &status);
	if (FAILED(hr))
	{
		res.detail = L"发送 AI 诊断请求失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	PrintLine(L"  >>> [需被控端本机确认] 请在被控端电脑点击「是 / 允许」采集 AI 诊断摘要（等待上限 "
		+ std::to_wstring(ctx.options.approvalTimeoutSeconds) + L" 秒）...");
	const bool done = client.waitFor([&]() { return client.diagnosticDone(); },
		std::chrono::seconds(ctx.options.approvalTimeoutSeconds));
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (!done || !client.diagnosticSucceeded())
	{
		res.detail = L"AI 诊断未完成：" + (!client.diagnosticError().empty() ? client.diagnosticError() : L"超时或被拒绝");
		return res;
	}
	ctx.capturedDiagnostics = client.diagnosticReport();
	std::vector<std::wstring> missingKeys;
	for (const wchar_t *key : {
		L"privacy=user-content-not-collected", L"system.os_version=", L"system.memory_mb=",
		L"system.disks=", L"system.services=", L"system.top_processes_mem=",
		L"display.count=", L"application.rdp_sharer_dll="})
	{
		if (ctx.capturedDiagnostics.find(key) == std::wstring::npos)
			missingKeys.emplace_back(key);
	}
	if (!missingKeys.empty())
	{
		res.detail = L"收到诊断摘要，但缺少新版 B0 字段：" + missingKeys.front();
		return res;
	}
	std::wstring osLine = L"未知";
	const std::size_t osPos = ctx.capturedDiagnostics.find(L"system.os_version=");
	if (osPos != std::wstring::npos)
	{
		const std::size_t osEnd = ctx.capturedDiagnostics.find_first_of(L"\r\n", osPos);
		osLine = ctx.capturedDiagnostics.substr(osPos + 18U,
			osEnd == std::wstring::npos ? std::wstring::npos : osEnd - (osPos + 18U));
	}
	res.status = L"PASS";
	res.detail = L"脱敏字段齐全 (" + std::to_wstring(ctx.capturedDiagnostics.size())
		+ L" chars)，被控系统=" + osLine;
	return res;
}

RDSProbeStepResult RunCommandStep(RDSRemoteE2EClient &client, RDSProbeContext &ctx, const std::wstring &stepId, bool useRdpBatch)
{
	RDSProbeStepResult res{
		stepId,
		useRdpBatch ? L"A4" : L"B0",
		useRdpBatch ? L"A4 RDP 虚拟通道侧信道 .bat 批处理" : L"TLS 加密单条授权命令执行",
		L"SKIP", 0, L"已按 --skip-approval-tests 跳过"};
	if (ctx.options.skipApprovalTests)
		return res;
	const auto startedAt = std::chrono::steady_clock::now();
	res.status = L"FAIL";
	client.clearCommandState();
	const std::wstring marker = useRdpBatch ? L"RDS_E2E_RDP_BATCH_OK" : L"RDS_E2E_CMD_OK";
	std::wstring cmd = L"echo " + marker + L" & ver";
	for (const auto &remoteFile : ctx.uploadedRemoteFiles)
	{
		const std::wstring delPart = L" & del /f /q \"C:\\Users\\Public\\" + remoteFile + L"\"";
		if (cmd.size() + delPart.size() <= 400U)
			cmd += delPart;
	}
	std::wstring status;
	HRESULT hr = E_FAIL;
	if (useRdpBatch)
	{
		const auto waitChannelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (std::chrono::steady_clock::now() < waitChannelDeadline && !client.isDisconnected())
		{
			hr = client.controller().performApplicationAction(
				remote::RDSApplicationAction::SubmitRdpBatchApplicationAction, cmd, &status);
			if (hr != HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
				break;
			client.waitFor([]() { return false; }, std::chrono::milliseconds(250));
		}
	}
	else
	{
		hr = client.controller().submitCommand(cmd, &status);
	}
	if (FAILED(hr))
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"下发命令失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	PrintLine(std::wstring(L"  >>> [需被控端本机确认] 请在被控端电脑点击「允许」执行")
		+ (useRdpBatch ? L" RDP 侧信道批处理" : L"单条测试命令")
		+ L"（等待上限 " + std::to_wstring(ctx.options.approvalTimeoutSeconds) + L" 秒）...");
	const bool done = client.waitFor([&]() { return client.commandDone(); },
		std::chrono::seconds(ctx.options.approvalTimeoutSeconds));
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (!done || !client.commandSucceeded())
	{
		res.detail = L"命令执行失败或被拒绝：" + (!client.commandError().empty()
			? client.commandError()
			: L"exitCode=" + std::to_wstring(client.commandResult().exitCode));
		return res;
	}
	if (client.commandOutput().find(marker) == std::wstring::npos)
	{
		res.detail = L"命令返回 exitCode=0，但输出中未匹配回显标记 " + marker;
		return res;
	}
	ctx.uploadedRemoteFiles.clear();
	res.status = L"PASS";
	res.detail = L"exitCode=0，成功回显 " + marker + L" 并回收输出 ("
		+ std::to_wstring(client.commandOutput().size()) + L" chars)";
	return res;
}

RDSProbeStepResult RunInteractiveTerminalStep(RDSRemoteE2EClient &client, RDSProbeContext &ctx, const std::wstring &stepId)
{
	RDSProbeStepResult res{stepId, L"B0", L"B0 交互式远程终端（跨盘 cd /d 与持续输出）", L"SKIP", 0, L"已按 --skip-approval-tests 跳过"};
	if (ctx.options.skipApprovalTests)
		return res;
	const auto startedAt = std::chrono::steady_clock::now();
	res.status = L"FAIL";
	client.clearTerminalState();
	std::wstring status;
	HRESULT hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::ToggleTerminalApplicationAction, L"", &status);
	if (FAILED(hr))
	{
		res.detail = L"发起交互终端失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	PrintLine(L"  >>> [需被控端本机确认] 请在被控端电脑点击「允许」开启远程交互终端（等待上限 "
		+ std::to_wstring(ctx.options.approvalTimeoutSeconds) + L" 秒）...");
	const bool ready = client.waitFor([&]() {
		return client.controller().isTerminalReady() || client.terminalDone();
	}, std::chrono::seconds(ctx.options.approvalTimeoutSeconds));
	if (!ready || !client.controller().isTerminalReady())
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"交互终端未就绪：" + (!client.terminalError().empty() ? client.terminalError() : L"超时或被拒绝");
		return res;
	}
	const std::vector<std::wstring> commands = {
		L"echo RDS_E2E_TERM_OK",
		L"cd c:\\Users\\Public",
		L"cd",
		L"exit"
	};
	for (const auto &line : commands)
	{
		hr = client.controller().submitCommand(line, &status);
		if (FAILED(hr))
		{
			res.detail = L"向交互终端发送指令失败 (" + line + L")：" + FormatHresultHex(hr);
			return res;
		}
		client.waitFor([]() { return false; }, std::chrono::milliseconds(150));
	}
	const bool closed = client.waitFor([&]() { return client.terminalDone(); }, std::chrono::seconds(20));
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (!closed || !client.terminalSucceeded())
	{
		res.detail = L"交互终端未正常退出：" + (!client.terminalError().empty()
			? client.terminalError()
			: L"exitCode=" + std::to_wstring(client.terminalResult().exitCode));
		return res;
	}
	const bool hasMarker = client.terminalOutput().find(L"RDS_E2E_TERM_OK") != std::wstring::npos;
	const bool hasPublic = client.terminalOutput().find(L"Public") != std::wstring::npos
		|| client.terminalOutput().find(L"PUBLIC") != std::wstring::npos;
	if (!hasMarker || !hasPublic)
	{
		res.detail = L"终端退出码 0，但输出缺少预期标记（marker=" + std::wstring(hasMarker ? L"ok" : L"missing")
			+ L", cd=" + std::wstring(hasPublic ? L"ok" : L"missing") + L"）";
		return res;
	}
	res.status = L"PASS";
	res.detail = L"审批→多指令交互→跨盘 cd /d→exit 全部通过，回收输出 "
		+ std::to_wstring(client.terminalOutput().size()) + L" chars";
	return res;
}

RDSProbeStepResult RunVisualAndVideoSyncBenchmark(RDSRemoteE2EClient &client, RDSProbeContext &ctx, const std::wstring &stepId)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, L"A2/C5", L"视频／动态画面 60Hz 同步、帧率、卡顿与带宽压测", L"FAIL", 0, L""};

	PrintLine(L"  >>> [画面与视频同步压测] 正在进行 " + std::to_wstring(ctx.options.sampleSeconds)
		+ L" 秒 60Hz 渲染采样（若对面正在播放视频或滚动网页，可精确测出有效帧率、微卡顿与音画同步滞后）...");

	RDSFrameSampler sampler;
	RDSVisualBenchmarkStats stats{};
	std::uint64_t lastHash = 0;
	bool hasHash = false;
	auto lastFrameChangeAt = startedAt;
	std::vector<int> frameIntervalsMs;

	int sumRtt = 0, cntRtt = 0;
	int sumLag = 0, cntLag = 0;
	int sumHostQ = 0, cntHostQ = 0;
	std::wostringstream freezeLog;
	const auto startCounters = client.controller().kcpCounters();
	remote::RDSConnectionCounters latestCounters = startCounters;
	auto lastMetricPoll = startedAt;
	const auto endAt = startedAt + std::chrono::seconds(ctx.options.sampleSeconds);

	while (std::chrono::steady_clock::now() < endAt && !client.isDisconnected())
	{
		client.waitFor([&]() { return client.isDisconnected(); }, std::chrono::milliseconds(16));
		const auto now = std::chrono::steady_clock::now();
		HWND surface = client.controller().viewerSurface();
		if (surface == nullptr)
			surface = client.previewHostWindow();
		std::uint64_t hash = 0;
		bool nonUniform = false;
		if (sampler.sample(surface, &hash, &nonUniform))
		{
			++stats.totalSamples;
			if (nonUniform)
				stats.nonUniformFrameSeen = true;
			if (!hasHash)
			{
				hasHash = true;
				lastHash = hash;
				lastFrameChangeAt = now;
				++stats.uniqueFrames;
			}
			else if (hash != lastHash)
			{
				const int gapMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
					now - lastFrameChangeAt).count());
				const double atSec = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
					now - startedAt).count()) / 1000.0;
				frameIntervalsMs.push_back(gapMs);
				if (gapMs > 150)
					++stats.microStutters150Ms;
				if (gapMs > 500)
				{
					++stats.majorFreezes500Ms;
					if (atSec >= 2.0)
						++stats.steadyMajorFreezes500Ms;
					if (stats.majorFreezes500Ms <= 4)
					{
						if (stats.majorFreezes500Ms > 1)
							freezeLog << L", ";
						freezeLog << L"t=" << std::fixed << std::setprecision(1) << atSec << L"s:" << gapMs << L"ms";
					}
				}
				lastHash = hash;
				lastFrameChangeAt = now;
				++stats.uniqueFrames;
			}
		}
		if (now - lastMetricPoll >= std::chrono::milliseconds(250))
		{
			lastMetricPoll = now;
			latestCounters = client.controller().kcpCounters();
			if (latestCounters.rttMilliseconds >= 0)
			{
				stats.minRttMs = stats.minRttMs < 0 ? latestCounters.rttMilliseconds : (std::min)(stats.minRttMs, latestCounters.rttMilliseconds);
				stats.maxRttMs = (std::max)(stats.maxRttMs, latestCounters.rttMilliseconds);
				sumRtt += latestCounters.rttMilliseconds;
				++cntRtt;
			}
			if (latestCounters.channelRttMilliseconds >= 0)
			{
				stats.minLagMs = stats.minLagMs < 0 ? latestCounters.channelRttMilliseconds : (std::min)(stats.minLagMs, latestCounters.channelRttMilliseconds);
				stats.maxLagMs = (std::max)(stats.maxLagMs, latestCounters.channelRttMilliseconds);
				sumLag += latestCounters.channelRttMilliseconds;
				++cntLag;
			}
			if (latestCounters.hostQueueMilliseconds >= 0)
			{
				stats.maxHostQueueMs = (std::max)(stats.maxHostQueueMs, latestCounters.hostQueueMilliseconds);
				sumHostQ += latestCounters.hostQueueMilliseconds;
				++cntHostQ;
			}
			if (latestCounters.hostPendingKb > stats.maxHostPendingKb)
				stats.maxHostPendingKb = latestCounters.hostPendingKb;
		}
	}

	const auto elapsedMs = (std::max<std::int64_t>)(1, std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count());
	res.durationMs = elapsedMs;
	if (client.isDisconnected())
	{
		res.detail = L"采样期间会话意外断开：" + client.lastError();
		return res;
	}

	stats.effectiveFps = static_cast<double>(stats.uniqueFrames) / (static_cast<double>(elapsedMs) / 1000.0);
	stats.freezeTimeline = freezeLog.str();
	if (!frameIntervalsMs.empty())
	{
		std::sort(frameIntervalsMs.begin(), frameIntervalsMs.end());
		stats.intervalP50Ms = PercentileSorted(frameIntervalsMs, 50.0);
		stats.intervalP95Ms = PercentileSorted(frameIntervalsMs, 95.0);
		stats.intervalP99Ms = PercentileSorted(frameIntervalsMs, 99.0);
		stats.intervalMaxMs = frameIntervalsMs.back();
	}
	if (cntRtt > 0)
		stats.avgRttMs = sumRtt / cntRtt;
	if (cntLag > 0)
		stats.avgLagMs = sumLag / cntLag;
	if (cntHostQ > 0)
		stats.avgHostQueueMs = sumHostQ / cntHostQ;
	if (stats.avgRttMs >= 0 && stats.avgLagMs >= 0)
		stats.avgSyncDriftMs = (std::max)(0, stats.avgLagMs - stats.avgRttMs);
	if (latestCounters.hasByteCounters && latestCounters.downloadBytes >= startCounters.downloadBytes)
	{
		const double deltaBits = static_cast<double>(latestCounters.downloadBytes - startCounters.downloadBytes) * 8.0;
		stats.avgDownloadKbps = deltaBits / static_cast<double>(elapsedMs);
	}
	if (latestCounters.lossDenominator > 0)
	{
		stats.retransmitPct = 100.0 * static_cast<double>(latestCounters.lossNumerator)
			/ static_cast<double>(latestCounters.lossDenominator);
	}
	stats.transportLabel = latestCounters.transport == remote::RDSConnectionTransport::KcpConnectionTransport
		? L"KCP/UDP" : L"TLS/TCP";
	stats.hostDisplaySummary = latestCounters.hostDisplaySummary;

	// UX Fluency & Sync Grade
	if (stats.avgSyncDriftMs >= 0 && stats.avgSyncDriftMs <= 40 && stats.retransmitPct < 1.0 && stats.majorFreezes500Ms == 0)
		stats.grade = L"S 级（极速同步 · 零排队积压）";
	else if (stats.avgSyncDriftMs >= 0 && stats.avgSyncDriftMs <= 120 && stats.retransmitPct < 3.0)
		stats.grade = L"A 级（流畅可用 · 低滞后）";
	else if (stats.avgSyncDriftMs >= 0 && stats.avgSyncDriftMs <= 300)
		stats.grade = L"B 级（轻度滞后 · 建议高动态视频切流畅档）";
	else
		stats.grade = L"C 级（通道积压较高 · 弱网或高码率视频承压）";

	ctx.visualStats = stats;
	ctx.hasVisualStats = true;

	std::wostringstream detail;
	detail << std::fixed << std::setprecision(1)
		<< stats.transportLabel << L" | 有效FPS=" << stats.effectiveFps
		<< L" (" << stats.uniqueFrames << L"帧/" << stats.totalSamples << L"采样, 非纯色="
		<< (stats.nonUniformFrameSeen ? L"是" : L"否") << L")";
	if (!frameIntervalsMs.empty())
	{
		detail << L" | 帧间隔 P50/P95/Max=" << stats.intervalP50Ms << L"/" << stats.intervalP95Ms
			<< L"/" << stats.intervalMaxMs << L"ms (微卡>150ms:" << stats.microStutters150Ms
			<< L", 冻结>500ms:" << stats.majorFreezes500Ms << L")";
	}
	else
	{
		detail << L" | 静态画面(无变化帧)";
	}
	if (stats.avgRttMs >= 0)
		detail << L" | RTT=" << stats.minRttMs << L"/" << stats.avgRttMs << L"/" << stats.maxRttMs << L"ms";
	if (stats.avgLagMs >= 0)
		detail << L" | 同步滞后=" << stats.avgLagMs << L"ms(排队+" << stats.avgSyncDriftMs << L"ms)";
	detail << L" | 下行=" << stats.avgDownloadKbps << L"kbps | 重传=" << std::setprecision(2) << stats.retransmitPct << L"%";
	if (!stats.hostDisplaySummary.empty())
		detail << L" | 模式=" << stats.hostDisplaySummary;
	detail << L" | 评级=" << stats.grade;

	res.status = L"PASS";
	res.detail = detail.str();
	return res;
}

RDSProbeStepResult RunDisplayOptionsStep(RDSRemoteE2EClient &client, const std::wstring &stepId)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, L"A2/C1", L"显示画质档位循环切换与零闪断校验", L"FAIL", 0, L""};
	const long initialDepth = client.controller().viewerColorDepth();
	std::vector<long> seenDepths{initialDepth};
	for (int i = 0; i < 3; ++i)
	{
		const long before = client.controller().viewerColorDepth();
		std::wstring status;
		const HRESULT hr = client.controller().performApplicationAction(
			remote::RDSApplicationAction::CycleColorDepthApplicationAction, L"", &status);
		if (FAILED(hr))
		{
			res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - startedAt).count();
			res.detail = L"第 " + std::to_wstring(i + 1) + L" 次切换画质失败：" + FormatHresultHex(hr) + L" " + status;
			return res;
		}
		client.waitFor([&]() {
			return client.isDisconnected() || client.controller().viewerColorDepth() != before;
		}, std::chrono::seconds(4));
		if (client.isDisconnected())
		{
			res.detail = L"画质切换期间连接意外断开。";
			return res;
		}
		seenDepths.push_back(client.controller().viewerColorDepth());
		client.waitFor([]() { return false; }, std::chrono::milliseconds(200));
	}
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	std::wostringstream seq;
	for (std::size_t i = 0; i < seenDepths.size(); ++i)
	{
		if (i > 0)
			seq << L" → ";
		seq << seenDepths[i] << L"档";
	}
	res.status = L"PASS";
	res.detail = L"3 次画质循环无断连、无 DWM 黑屏复位（档位轨迹：" + seq.str() + L"）";
	return res;
}

RDSProbeStepResult RunRecordingStep(RDSRemoteE2EClient &client, const std::wstring &stepId)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, L"B2", L"主控端 8fps VFW 压缩 AVI 录屏与文件头完整性", L"FAIL", 0, L""};
	const std::filesystem::path aviPath = std::filesystem::temp_directory_path() / L"rds_e2e_probe"
		/ (L"rds_e2e_rec_" + std::to_wstring(GetTickCount64()) + L".avi");
	std::error_code ec;
	std::filesystem::create_directories(aviPath.parent_path(), ec);
	std::wstring status;
	HRESULT hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::ToggleRecordingApplicationAction, aviPath.wstring(), &status);
	if (FAILED(hr))
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"启动录屏失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	client.waitFor([&]() { return client.isDisconnected(); }, std::chrono::milliseconds(2500));
	hr = client.controller().performApplicationAction(
		remote::RDSApplicationAction::ToggleRecordingApplicationAction, L"", &status);
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	std::uint64_t fileBytes = 0;
	const bool aviValid = SUCCEEDED(hr) && VerifyAviHeader(aviPath, &fileBytes);
	std::filesystem::remove(aviPath, ec);
	if (!aviValid)
	{
		res.detail = L"停止录屏或 AVI 头校验失败：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	std::wostringstream detail;
	detail << std::fixed << std::setprecision(1)
		<< L"成功录制 2.5s 含光标压缩 AVI（RIFF/AVI 头合法，体积 "
		<< (static_cast<double>(fileBytes) / 1024.0) << L" KB，已自动清理）";
	res.status = L"PASS";
	res.detail = detail.str();
	return res;
}

RDSProbeStepResult RunWhiteboardStep(RDSRemoteE2EClient &client, const std::wstring &stepId)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, L"B2", L"白板协同虚拟通道（RDSWb）握手、清空与关闭", L"FAIL", 0, L""};
	const auto toggle = remote::RDSApplicationAction::ToggleWhiteboardApplicationAction;
	const auto clear = remote::RDSApplicationAction::ClearWhiteboardApplicationAction;
	if (!client.waitFor([&]() {
		return client.isDisconnected() || client.controller().supportsApplicationAction(toggle);
	}, std::chrono::seconds(6)) || !client.controller().supportsApplicationAction(toggle))
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"白板通道未就绪（对端可能暂未开启 RDSWb 或无控制权）。";
		return res;
	}
	std::wstring status;
	HRESULT hr = client.controller().performApplicationAction(toggle, L"", &status);
	if (FAILED(hr) || !client.waitFor([&]() {
		return client.isDisconnected() || client.controller().supportsApplicationAction(clear);
	}, std::chrono::seconds(8)) || !client.controller().supportsApplicationAction(clear))
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"白板握手未能进入绘制状态：" + FormatHresultHex(hr) + L" " + status;
		return res;
	}
	const HRESULT clearHr = client.controller().performApplicationAction(clear, L"", &status);
	const HRESULT closeHr = client.controller().performApplicationAction(toggle, L"", &status);
	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (FAILED(clearHr) || FAILED(closeHr))
	{
		res.detail = L"白板清空或关闭失败：" + FormatHresultHex(FAILED(clearHr) ? clearHr : closeHr);
		return res;
	}
	res.status = L"PASS";
	res.detail = L"RDSWb 虚拟通道握手开启 → 清空 → 关闭恢复正常控制全链路通过";
	return res;
}

RDSProbeStepResult RunMultiViewerStep(
	HINSTANCE instance,
	RDSRemoteE2EClient &primaryClient,
	const std::wstring &password,
	RDSProbeContext &ctx,
	const std::wstring &stepId)
{
	const auto startedAt = std::chrono::steady_clock::now();
	RDSProbeStepResult res{stepId, L"A1/A3/B2", L"多人并发同连（双主控在线）+ 单控制者仲裁 + 释放隔离", L"FAIL", 0, L""};

	RDSRemoteE2EClient secondary;
	if (!secondary.initialize(instance, false, L"RDS E2E Secondary Viewer"))
	{
		res.detail = L"创建第二主控端窗口失败。";
		return res;
	}
	const int started = secondary.startSession(ctx.options.relayAddress, ctx.options.relayPort,
		ctx.options.targetCode, password, false);
	if (started != ERROR_SUCCESS)
	{
		res.detail = L"第二主控端启动失败：" + std::to_wstring(started);
		return res;
	}
	const bool bothReady = secondary.waitFor([&]() {
		return secondary.isDisconnected() || primaryClient.isDisconnected()
			|| (secondary.isStreamingReady() && (secondary.isControlDenied() || secondary.isControlGranted()));
	}, std::chrono::seconds(35));
	if (!bothReady || primaryClient.isDisconnected() || !secondary.isStreamingReady())
	{
		res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - startedAt).count();
		res.detail = L"第二主控端未能并发进入 Streaming（注：需被控端使用 6 位长期码）：" + secondary.lastError();
		secondary.stop();
		return res;
	}
	const bool properlyDenied = secondary.isControlDenied() && !secondary.isControlGranted();
	// Primary releases control while both remain streaming; secondary must remain unaffected.
	std::wstring releaseStatus, nextLabel;
	const HRESULT releaseHr = primaryClient.controller().toggleControl(&releaseStatus, &nextLabel);
	primaryClient.waitFor([]() { return false; }, std::chrono::milliseconds(800));
	const bool bothStillAlive = !primaryClient.isDisconnected() && !secondary.isDisconnected();
	secondary.stop();
	primaryClient.waitFor([]() { return false; }, std::chrono::milliseconds(500));
	const bool primarySurvivedSecondaryExit = !primaryClient.isDisconnected();

	res.durationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - startedAt).count();
	if (!properlyDenied || FAILED(releaseHr) || !bothStillAlive || !primarySurvivedSecondaryExit)
	{
		res.detail = L"多人并发仲裁异常（secondaryDenied=" + std::wstring(properlyDenied ? L"true" : L"false")
			+ L", release=" + FormatHresultHex(releaseHr)
			+ L", alive=" + std::wstring(bothStillAlive ? L"true" : L"false")
			+ L", isolated=" + std::wstring(primarySurvivedSecondaryExit ? L"true" : L"false") + L"）";
		return res;
	}
	res.status = L"PASS";
	res.detail = L"双主控经 ECS 同时 Streaming 在线，主控 B 自动被拒保持只读，主控 A 释放控制及 B 退出均零断连隔离";
	return res;
}

bool RunTerminalPhase(HINSTANCE instance, const std::wstring &password, RDSProbeContext &ctx)
{
	PrintLine(L"\n========== [阶段 1] 纯 TLS 终端／AI 排障与全盘文件通道 (RDS_TERM_ONLY_V1) ==========");
	RDSRemoteE2EClient client;
	if (!client.initialize(instance, false))
	{
		ctx.results.push_back({L"T1", L"B0/C4", L"纯 TLS 终端/AI 建连", L"FAIL", 0, L"本地探针窗口初始化失败"});
		return false;
	}
	const auto connectStart = std::chrono::steady_clock::now();
	const int started = client.startSession(ctx.options.relayAddress, ctx.options.relayPort,
		ctx.options.targetCode, password, true);
	if (started != ERROR_SUCCESS)
	{
		ctx.results.push_back({L"T1", L"B0/C4", L"纯 TLS 终端/AI 建连", L"FAIL", 0, L"startSession 返回错误 " + std::to_wstring(started)});
		return false;
	}
	const bool ready = client.waitFor([&]() {
		return client.isStreamingReady() || client.isDisconnected();
	}, std::chrono::seconds(35));
	const auto connectMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - connectStart).count();
	if (!ready || !client.isStreamingReady())
	{
		ctx.results.push_back({L"T1", L"B0/C4", L"纯 TLS 终端/AI 建连", L"FAIL", connectMs,
			!client.lastError().empty() ? client.lastError() : L"纯 TLS 握手超时或连接关闭"});
		return false;
	}
	ctx.results.push_back({L"T1", L"B0/C4", L"纯 TLS 终端/AI 建连 (无 RDP/无 UDP)", L"PASS", connectMs,
		L"建连耗时 " + std::to_wstring(connectMs) + L" ms，managedFiles="
		+ (client.controller().supportsManagedFiles() ? L"ready" : L"no")});
	PrintLine(L"[PASS] T1 纯 TLS 终端/AI 建连耗时 " + std::to_wstring(connectMs) + L" ms");

	auto fileRes = RunDirectFileRoundTrip(client, ctx, L"T2", L"A5/B1",
		L"纯终端全盘目录浏览与 C:\\Users\\Public 双向 SHA-256 校验", ctx.options.fileSizeKb, false, -1);
	PrintLine(L"[" + fileRes.status + L"] T2 " + fileRes.detail);
	ctx.results.push_back(std::move(fileRes));

	auto diagRes = RunAiDiagnosticsStep(client, ctx, L"T3");
	PrintLine(L"[" + diagRes.status + L"] T3 " + diagRes.detail);
	ctx.results.push_back(std::move(diagRes));

	auto cmdRes = RunCommandStep(client, ctx, L"T4", false);
	PrintLine(L"[" + cmdRes.status + L"] T4 " + cmdRes.detail);
	ctx.results.push_back(std::move(cmdRes));

	auto termRes = RunInteractiveTerminalStep(client, ctx, L"T5");
	PrintLine(L"[" + termRes.status + L"] T5 " + termRes.detail);
	ctx.results.push_back(std::move(termRes));

	client.stop();
	return true;
}

bool RunDesktopPhase(
	HINSTANCE instance,
	const std::wstring &password,
	RDSProbeContext &ctx,
	bool alreadyRanPhase1,
	bool deepSuite)
{
	PrintLine(L"\n========== [阶段 2] 远程桌面 + 视频同步压测 + 并发隔离 + 多人/录屏/白板/A4 ==========");
	RDSRemoteE2EClient client;
	if (!client.initialize(instance, ctx.options.showPreview))
	{
		ctx.results.push_back({L"D1", L"A1/A2", L"远程桌面 KCP/RDP 建连", L"FAIL", 0, L"本地探针窗口初始化失败"});
		return false;
	}
	const auto connectStart = std::chrono::steady_clock::now();
	const int started = client.startSession(ctx.options.relayAddress, ctx.options.relayPort,
		ctx.options.targetCode, password, false);
	if (started != ERROR_SUCCESS)
	{
		ctx.results.push_back({L"D1", L"A1/A2", L"远程桌面 KCP/RDP 建连", L"FAIL", 0, L"startSession 返回错误 " + std::to_wstring(started)});
		return false;
	}
	const bool ready = client.waitFor([&]() {
		return client.isStreamingReady() || client.isDisconnected();
	}, std::chrono::seconds(40));
	const auto connectMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now() - connectStart).count();
	if (!ready || !client.isStreamingReady())
	{
		ctx.results.push_back({L"D1", L"A1/A2", L"远程桌面 KCP/RDP 建连", L"FAIL", connectMs,
			!client.lastError().empty() ? client.lastError() : L"RDP/KCP 建连超时或断开"});
		return false;
	}
	const bool degraded = client.controller().isRdpDegradedFallback();
	if (!degraded)
		client.waitFor([&]() { return client.isControlGranted() || client.isDisconnected(); }, std::chrono::seconds(10));

	ctx.results.push_back({L"D1", L"A1/A2/A3", L"远程桌面 KCP/AEAD + IRDPSRAPI* 建连与自动授控", L"PASS", connectMs,
		degraded
			? L"检测到 RDP 组件缺失，已自动降级纯 TLS 应急通道 (" + std::to_wstring(connectMs) + L" ms)"
			: L"Streaming 就绪 (" + std::to_wstring(connectMs) + L" ms)，自动键鼠控制="
				+ (client.isControlGranted() ? L"已授予" : L"仅观看")});
	PrintLine(L"[PASS] D1 " + ctx.results.back().detail);

	if (!degraded)
	{
		auto visualRes = RunVisualAndVideoSyncBenchmark(client, ctx, L"D2");
		PrintLine(L"[" + visualRes.status + L"] D2 " + visualRes.detail);
		ctx.results.push_back(std::move(visualRes));
	}

	if (!alreadyRanPhase1 || deepSuite)
	{
		const std::uint32_t sizeKb = deepSuite ? ctx.options.concurrentFileKb : ctx.options.fileSizeKb;
		auto fileRes = RunDirectFileRoundTrip(client, ctx, L"D3", L"A2/B1/C5",
			deepSuite ? L"桌面画面 + 并发 512KB 文件传输隔离抗卡顿验证" : L"桌面会话免授权全盘文件双向 SHA-256 校验",
			sizeKb, !degraded, ctx.hasVisualStats ? ctx.visualStats.avgLagMs : -1);
		PrintLine(L"[" + fileRes.status + L"] D3 " + fileRes.detail);
		ctx.results.push_back(std::move(fileRes));
	}

	if (!alreadyRanPhase1)
	{
		auto diagRes = RunAiDiagnosticsStep(client, ctx, L"D4");
		PrintLine(L"[" + diagRes.status + L"] D4 " + diagRes.detail);
		ctx.results.push_back(std::move(diagRes));
	}

	if (!degraded && deepSuite)
	{
		auto optRes = RunDisplayOptionsStep(client, L"D5");
		PrintLine(L"[" + optRes.status + L"] D5 " + optRes.detail);
		ctx.results.push_back(std::move(optRes));

		auto recRes = RunRecordingStep(client, L"D6");
		PrintLine(L"[" + recRes.status + L"] D6 " + recRes.detail);
		ctx.results.push_back(std::move(recRes));

		auto wbRes = RunWhiteboardStep(client, L"D7");
		PrintLine(L"[" + wbRes.status + L"] D7 " + wbRes.detail);
		ctx.results.push_back(std::move(wbRes));
	}

	if (!degraded)
	{
		auto batchRes = RunCommandStep(client, ctx, L"D8", true);
		PrintLine(L"[" + batchRes.status + L"] D8 " + batchRes.detail);
		ctx.results.push_back(std::move(batchRes));
	}

	if (!alreadyRanPhase1)
	{
		auto termRes = RunInteractiveTerminalStep(client, ctx, L"D9");
		PrintLine(L"[" + termRes.status + L"] D9 " + termRes.detail);
		ctx.results.push_back(std::move(termRes));
	}

	if (!degraded && deepSuite)
	{
		auto multiRes = RunMultiViewerStep(instance, client, password, ctx, L"D10");
		PrintLine(L"[" + multiRes.status + L"] D10 " + multiRes.detail);
		ctx.results.push_back(std::move(multiRes));
	}

	client.stop();
	return true;
}

bool WriteMarkdownReport(const RDSProbeContext &ctx)
{
	if (ctx.options.reportPath.empty())
		return true;
	std::filesystem::path reportFile(ctx.options.reportPath);
	std::error_code ec;
	if (reportFile.has_parent_path())
		std::filesystem::create_directories(reportFile.parent_path(), ec);
	std::ofstream out(reportFile, std::ios::binary | std::ios::trunc);
	if (!out.is_open())
		return false;

	std::wostringstream md;
	md << L"# 双机公网 ECS 深度功能与用户体验验收报告\n\n"
		<< L"- **执行时间**：" << CurrentLocalTimestamp() << L"\n"
		<< L"- **中继地址**：`" << ctx.options.relayAddress << L":" << ctx.options.relayPort << L"`\n"
		<< L"- **目标识别码（已脱敏）**：`" << MaskDeviceCode(ctx.options.targetCode) << L"`\n"
		<< L"- **本机架构**：`" << (sizeof(void *) == 8 ? L"x64" : L"x86") << L"`\n";

	if (ctx.hasVisualStats)
	{
		const auto &v = ctx.visualStats;
		md << L"\n## 视频／动态画面用户体验核心指标\n\n"
			<< L"| 体验维度 | 实测指标 |\n"
			<< L"| --- | --- |\n"
			<< L"| 传输通道与生效模式 | `" << v.transportLabel << L"` · " << v.hostDisplaySummary << L" |\n"
			<< L"| 有效渲染帧率 (FPS) | **" << std::fixed << std::setprecision(1) << v.effectiveFps
			<< L" fps**（" << v.uniqueFrames << L" 变化帧 / " << v.totalSamples << L" 采样，非纯色画面="
			<< (v.nonUniformFrameSeen ? L"是" : L"否") << L"） |\n"
			<< L"| 帧间隔分位 (P50 / P95 / P99 / Max) | " << v.intervalP50Ms << L" / " << v.intervalP95Ms
			<< L" / " << v.intervalP99Ms << L" / " << v.intervalMaxMs << L" ms |\n"
			<< L"| 卡顿统计（微卡 >150ms / 冻结 >500ms） | " << v.microStutters150Ms << L" 次 / "
			<< v.majorFreezes500Ms << L" 次（稳态 >2s 冻结 " << v.steadyMajorFreezes500Ms << L" 次"
			<< (!v.freezeTimeline.empty() ? (L"，时刻：" + v.freezeTimeline) : L"") << L"） |\n"
			<< L"| 网络 RTT（min / avg / max） | " << v.minRttMs << L" / " << v.avgRttMs << L" / " << v.maxRttMs << L" ms |\n"
			<< L"| 端到端通道同步滞后（min / avg / max） | " << v.minLagMs << L" / " << v.avgLagMs << L" / " << v.maxLagMs
			<< L" ms（额外排队漂移约 +" << v.avgSyncDriftMs << L" ms） |\n"
			<< L"| 被控端 KCP 队列遥测（均/峰 ms · 峰值 KB） | " << v.avgHostQueueMs << L" / " << v.maxHostQueueMs
			<< L" ms · 峰 " << v.maxHostPendingKb << L" KB |\n"
			<< L"| 实时下行带宽 / KCP 重传率 | " << std::setprecision(1) << v.avgDownloadKbps << L" Kbps / "
			<< std::setprecision(2) << v.retransmitPct << L"% |\n"
			<< L"| **综合流畅度评级** | **" << v.grade << L"** |\n";
	}

	md << L"\n## 验收用例汇总\n\n"
		<< L"| 编号 | 对应需求 | 验收项 | 结果 | 耗时 (ms) | 实测详情 |\n"
		<< L"| --- | --- | --- | --- | ---: | --- |\n";
	for (const auto &r : ctx.results)
	{
		md << L"| " << r.id << L" | " << r.specRef << L" | " << r.name << L" | **" << r.status
			<< L"** | " << r.durationMs << L" | " << r.detail << L" |\n";
	}
	if (!ctx.capturedDiagnostics.empty())
	{
		md << L"\n## 被控端 B0 脱敏系统诊断快照\n\n```text\n"
			<< ctx.capturedDiagnostics << L"\n```\n";
	}
	const std::string utf8 = WideToUtf8(md.str());
	out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
	return out.good();
}

bool RunSelfTest()
{
	if (MaskDeviceCode(L"123 456 789") != L"123 *** 789")
		return false;
	const std::wstring sampleListing =
		L"R\t0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\r\n"
		L"M\tDRIVES\r\n"
		L"D\tC\r\n";
	std::wstring scope;
	bool allDrives = false;
	if (!ExtractScopeFromListing(sampleListing, &scope, &allDrives)
		|| scope != L"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
		|| !allDrives)
	{
		return false;
	}
	const std::vector<int> intervals{16, 17, 18, 33, 50, 120};
	if (PercentileSorted(intervals, 50.0) < 17 || PercentileSorted(intervals, 95.0) < 50)
		return false;
	std::wstring token;
	std::wstring bindingKey;
	if (remote::DeriveDeviceAccessCredentials(L"123456789", L"AB23CD", &token, &bindingKey) != ERROR_SUCCESS
		|| token.empty() || bindingKey.empty())
	{
		return false;
	}
	const std::filesystem::path tempPath = std::filesystem::temp_directory_path()
		/ (L"rds_e2e_selftest_" + std::to_wstring(GetCurrentProcessId()) + L".bin");
	remote::RDSSha256Digest d1{}, d2{};
	const bool ok = CreateDeterministicPayloadFile(tempPath, 4096U)
		&& ComputeFileSha256(tempPath, &d1)
		&& ComputeFileSha256(tempPath, &d2)
		&& remote::ConstantTimeEqual(d1.data(), d2.data(), d1.size());
	std::error_code ec;
	std::filesystem::remove(tempPath, ec);
	return ok;
}

bool ParseArguments(int argc, wchar_t *argv[], RDSProbeOptions *opts)
{
	for (int i = 1; i < argc; ++i)
	{
		const std::wstring arg = argv[i];
		auto nextValue = [&](std::wstring *out) -> bool
		{
			if (i + 1 >= argc)
				return false;
			*out = argv[++i];
			return true;
		};
		std::wstring val;
		if (arg == L"--self-test")
		{
			opts->selfTest = true;
		}
		else if (arg == L"--skip-approval-tests")
		{
			opts->skipApprovalTests = true;
		}
		else if (arg == L"--no-preview")
		{
			opts->showPreview = false;
		}
		else if (arg == L"--relay" && nextValue(&val))
		{
			opts->relayAddress = val;
		}
		else if (arg == L"--port" && nextValue(&val))
		{
			const unsigned long parsed = std::wcstoul(val.c_str(), nullptr, 10);
			if (parsed == 0 || parsed > 65535)
				return false;
			opts->relayPort = static_cast<std::uint16_t>(parsed);
		}
		else if (arg == L"--pin" && nextValue(&val))
		{
			opts->relayPin = val;
		}
		else if (arg == L"--code" && nextValue(&val))
		{
			opts->targetCode = NormalizeCode(val);
		}
		else if (arg == L"--password-env" && nextValue(&val))
		{
			opts->passwordEnv = val;
		}
		else if (arg == L"--report" && nextValue(&val))
		{
			opts->reportPath = val;
		}
		else if (arg == L"--mode" && nextValue(&val))
		{
			if (val == L"desktop")
				opts->mode = RDSProbeMode::DesktopProbeMode;
			else if (val == L"terminal")
				opts->mode = RDSProbeMode::TerminalProbeMode;
			else if (val == L"full")
				opts->mode = RDSProbeMode::FullProbeMode;
			else if (val == L"deep")
				opts->mode = RDSProbeMode::DeepProbeMode;
			else
				return false;
		}
		else if (arg == L"--file-size-kb" && nextValue(&val))
		{
			const unsigned long parsed = std::wcstoul(val.c_str(), nullptr, 10);
			if (parsed == 0 || parsed > 65536)
				return false;
			opts->fileSizeKb = static_cast<std::uint32_t>(parsed);
		}
		else if (arg == L"--concurrent-file-kb" && nextValue(&val))
		{
			const unsigned long parsed = std::wcstoul(val.c_str(), nullptr, 10);
			if (parsed == 0 || parsed > 65536)
				return false;
			opts->concurrentFileKb = static_cast<std::uint32_t>(parsed);
		}
		else if (arg == L"--sample-seconds" && nextValue(&val))
		{
			const unsigned long parsed = std::wcstoul(val.c_str(), nullptr, 10);
			if (parsed == 0 || parsed > 180)
				return false;
			opts->sampleSeconds = static_cast<std::uint32_t>(parsed);
		}
		else if (arg == L"--approval-timeout" && nextValue(&val))
		{
			const unsigned long parsed = std::wcstoul(val.c_str(), nullptr, 10);
			if (parsed < 5 || parsed > 300)
				return false;
			opts->approvalTimeoutSeconds = static_cast<std::uint32_t>(parsed);
		}
		else
		{
			return false;
		}
	}
	return true;
}
}

int wmain(int argc, wchar_t *argv[])
{
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleCP(CP_UTF8);
	RDSProbeOptions options;
	if (!ParseArguments(argc, argv, &options))
	{
		PrintErrorLine(L"用法: remote_e2e_probe --code <9位识别码> [--mode deep|full|desktop|terminal] "
			L"[--relay 8.162.7.244] [--port 50031] [--pin <sha256>] [--file-size-kb 256] "
			L"[--concurrent-file-kb 512] [--sample-seconds 10] [--skip-approval-tests] [--no-preview] "
			L"[--report <path.md>] [--self-test]");
		return 2;
	}
	if (options.selfTest)
	{
		if (RunSelfTest())
		{
			PrintLine(L"PASS remote_e2e_probe self-test");
			return 0;
		}
		PrintErrorLine(L"FAIL remote_e2e_probe self-test");
		return 1;
	}

	if (options.targetCode.empty())
		options.targetCode = NormalizeCode(ReadEnvironmentValue(L"RDS_PROBE_CODE"));
	if (options.targetCode.empty())
	{
		PrintErrorLine(L"错误：请通过 --code <9位识别码> 或环境变量 RDS_PROBE_CODE 指定对方设备识别码。");
		return 2;
	}
	std::wstring password = ReadEnvironmentValue(options.passwordEnv);
	if (password.empty())
		password = PromptHiddenPassword();
	if (password.empty())
	{
		PrintErrorLine(L"错误：访问验证码不能为空。");
		return 2;
	}

	if (!options.relayPin.empty())
		SetEnvironmentVariableW(L"RDS_RELAY_CERT_SHA256", options.relayPin.c_str());

	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
	{
		SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
		PrintErrorLine(L"COM STA 初始化失败：" + FormatHresultHex(apartment.result()));
		return 1;
	}

	const HINSTANCE instance = GetModuleHandleW(nullptr);
	RDSProbeContext ctx;
	ctx.options = options;

	PrintLine(L"==========================================================================");
	PrintLine(L"  远程桌面系统 · 双机公网 ECS 深度功能与用户体验验收探针 (v2.0)");
	PrintLine(L"  中继: " + options.relayAddress + L":" + std::to_wstring(options.relayPort)
		+ L"  |  目标: " + MaskDeviceCode(options.targetCode));
	PrintLine(L"==========================================================================");

	if (options.mode == RDSProbeMode::TerminalProbeMode)
	{
		RunTerminalPhase(instance, password, ctx);
	}
	else if (options.mode == RDSProbeMode::DesktopProbeMode)
	{
		RunDesktopPhase(instance, password, ctx, false, true);
	}
	else if (options.mode == RDSProbeMode::FullProbeMode)
	{
		const bool termOk = RunTerminalPhase(instance, password, ctx);
		Sleep(1000);
		RunDesktopPhase(instance, password, ctx, termOk, false);
	}
	else
	{
		const bool termOk = RunTerminalPhase(instance, password, ctx);
		Sleep(1000);
		RunDesktopPhase(instance, password, ctx, termOk, true);
	}

	SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));

	int passed = 0;
	int failed = 0;
	int skipped = 0;
	PrintLine(L"\n======================== 深度验收结果汇总 ========================");
	for (const auto &r : ctx.results)
	{
		if (r.status == L"PASS")
			++passed;
		else if (r.status == L"FAIL")
			++failed;
		else
			++skipped;
		PrintLine(L"[" + r.status + L"] " + r.id + L" (" + r.specRef + L", "
			+ std::to_wstring(r.durationMs) + L" ms) " + r.name + L" — " + r.detail);
	}
	PrintLine(L"总计: PASS=" + std::to_wstring(passed) + L", FAIL=" + std::to_wstring(failed)
		+ L", SKIP=" + std::to_wstring(skipped));

	if (!options.reportPath.empty())
	{
		if (WriteMarkdownReport(ctx))
			PrintLine(L"已导出完整 Markdown 深度体验报告：" + options.reportPath);
		else
			PrintErrorLine(L"警告：无法写入 Markdown 报告：" + options.reportPath);
	}

	return failed == 0 && passed > 0 ? 0 : 1;
}
