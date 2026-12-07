/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Run one authenticated UDP/KCP session on a single owner thread.
 */

#include "remote/kcp_udp_session.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "remote/kcp_channel.h"

namespace
{

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

#ifndef PROCESS_POWER_THROTTLING_EXECUTION_SPEED
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#endif

constexpr std::size_t KCP_WORKER_READ_CHUNK_SIZE = 32U * 1024U;
constexpr std::size_t KCP_WORKER_WRITE_CHUNK_SIZE = 16U * 1024U;
constexpr std::size_t KCP_MINIMUM_UNSENT_BUDGET_BYTES = 16U * 1024U;
constexpr std::size_t KCP_INITIAL_UNSENT_BUDGET_BYTES = 32U * 1024U;
constexpr std::size_t KCP_MAXIMUM_UNSENT_BUDGET_BYTES = 320U * 1024U;
constexpr std::uint64_t KCP_TARGET_UNSENT_QUEUE_MS = 40ULL;
constexpr std::size_t KCP_SEGMENT_PAYLOAD_MSS = remote::KCP_MAXIMUM_DATAGRAM_SIZE - 24U;
constexpr std::size_t KCP_RECEIVE_STAGING_BYTES = 512U * 1024U;
constexpr std::size_t KCP_RECEIVE_PRESSURE_DIVISOR = 4U;
constexpr std::size_t KCP_MAXIMUM_RECEIVE_BATCH = 512;
constexpr int KCP_UDP_SOCKET_BUFFER_BYTES = 4 * 1024 * 1024;
constexpr auto KCP_FAST_REBIND_PROBE_IDLE = std::chrono::milliseconds(2000);
constexpr auto KCP_FAST_REBIND_PROBE_COOLDOWN = std::chrono::milliseconds(1500);
constexpr auto KCP_SOCKET_RECREATE_COOLDOWN = std::chrono::milliseconds(1000);
constexpr auto KCP_SILENT_NAT_RECREATE_IDLE = std::chrono::milliseconds(10000);
constexpr auto KCP_SILENT_NAT_RECREATE_COOLDOWN = std::chrono::milliseconds(10000);

bool IsTransientUdpNetworkError(int errorCode)
{
	return errorCode == WSAECONNRESET
		|| errorCode == WSAENETRESET
		|| errorCode == WSAENETUNREACH
		|| errorCode == WSAEHOSTUNREACH
		|| errorCode == WSAEADDRNOTAVAIL;
}

class RDSWsaEvent final
{
public:
	RDSWsaEvent()
		: m_event(WSA_INVALID_EVENT)
	{
	}

	explicit RDSWsaEvent(WSAEVENT eventHandle)
		: m_event(eventHandle)
	{
	}

	~RDSWsaEvent()
	{
		reset(WSA_INVALID_EVENT);
	}

	void reset(WSAEVENT eventHandle)
	{
		if (m_event != WSA_INVALID_EVENT)
			WSACloseEvent(m_event);
		m_event = eventHandle;
	}

	WSAEVENT get() const
	{
		return m_event;
	}

private:
	RDSWsaEvent(const RDSWsaEvent &) = delete;
	RDSWsaEvent &operator=(const RDSWsaEvent &) = delete;

	WSAEVENT m_event;
};

class RDSScopedHighResolutionTimer final
{
public:
	RDSScopedHighResolutionTimer()
		: m_module(nullptr)
		, m_endPeriod(nullptr)
		, m_active(false)
	{
		// Windows 11 throttles timeBeginPeriod(1) back to 15.6 ms whenever a window is
		// minimized or occluded behind another app (the normal state of a remote host!).
		// Explicitly opt this active transport process out of timer-resolution throttling.
		DisableBackgroundTimerThrottling();

		m_module = LoadLibraryW(L"winmm.dll");
		if (m_module == nullptr)
			return;
		using PeriodFunction = UINT (WINAPI *)(UINT);
		const auto beginPeriod = reinterpret_cast<PeriodFunction>(
			GetProcAddress(m_module, "timeBeginPeriod"));
		m_endPeriod = reinterpret_cast<PeriodFunction>(
			GetProcAddress(m_module, "timeEndPeriod"));
		if (beginPeriod != nullptr && m_endPeriod != nullptr
			&& beginPeriod(1U) == 0U)
		{
			m_active = true;
		}
	}

	~RDSScopedHighResolutionTimer()
	{
		if (m_active && m_endPeriod != nullptr)
			m_endPeriod(1U);
		if (m_module != nullptr)
			FreeLibrary(m_module);
	}

private:
	static void DisableBackgroundTimerThrottling()
	{
		const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
		if (kernel32 == nullptr)
			return;
		using SetProcessInfoFunction = BOOL (WINAPI *)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
		const auto setProcessInfo = reinterpret_cast<SetProcessInfoFunction>(
			GetProcAddress(kernel32, "SetProcessInformation"));
		if (setProcessInfo == nullptr)
			return;
		PROCESS_POWER_THROTTLING_STATE state{};
		state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
		state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
			| PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
		state.StateMask = 0;
		(void)setProcessInfo(
			GetCurrentProcess(),
			ProcessPowerThrottling,
			&state,
			sizeof(state));
	}

	RDSScopedHighResolutionTimer(const RDSScopedHighResolutionTimer &) = delete;
	RDSScopedHighResolutionTimer &operator=(const RDSScopedHighResolutionTimer &) = delete;

	HMODULE m_module;
	UINT (WINAPI *m_endPeriod)(UINT);
	bool m_active;
};

class RDSKernelHandle final
{
public:
	explicit RDSKernelHandle(HANDLE handle = nullptr)
		: m_handle(handle)
	{
	}

	~RDSKernelHandle()
	{
		if (m_handle != nullptr)
			CloseHandle(m_handle);
	}

	HANDLE get() const
	{
		return m_handle;
	}

private:
	RDSKernelHandle(const RDSKernelHandle &) = delete;
	RDSKernelHandle &operator=(const RDSKernelHandle &) = delete;

	HANDLE m_handle;
};

struct RDSAddressInfoDeleter
{
	void operator()(ADDRINFOA *addressInfo) const
	{
		if (addressInfo != nullptr)
			freeaddrinfo(addressInfo);
	}
};

class RDSSocket
{
public:
	RDSSocket()
		: m_value(INVALID_SOCKET)
	{
	}

	~RDSSocket()
	{
		reset(INVALID_SOCKET);
	}

	void reset(SOCKET value)
	{
		if (m_value != INVALID_SOCKET)
			closesocket(m_value);
		m_value = value;
	}

	SOCKET get() const
	{
		return m_value;
	}

private:
	RDSSocket(const RDSSocket &) = delete;
	RDSSocket &operator=(const RDSSocket &) = delete;

	SOCKET m_value;
};

bool SplitEndpointAddress(
	const std::string &address,
	std::string *host,
	std::string *port)
{
	if (host == nullptr || port == nullptr || address.empty())
		return false;
	if (address.front() == '[')
	{
		const std::size_t closingBracket = address.find(']');
		if (closingBracket == std::string::npos
			|| closingBracket <= 1U
			|| closingBracket + 1U >= address.size()
			|| address[closingBracket + 1U] != ':')
			return false;
		*host = address.substr(1U, closingBracket - 1U);
		*port = address.substr(closingBracket + 2U);
		return !port->empty();
	}

	const std::size_t separator = address.rfind(':');
	if (separator == std::string::npos || separator == 0U
		|| address.find(':') != separator)
		return false;
	*host = address.substr(0, separator);
	*port = address.substr(separator + 1U);
	return !port->empty();
}

bool GenerateRandomBytes(std::uint8_t *data, std::size_t length)
{
	return data != nullptr
		&& length <= (std::numeric_limits<ULONG>::max)()
		&& BCRYPT_SUCCESS(BCryptGenRandom(
			nullptr,
			data,
			static_cast<ULONG>(length),
			BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool GenerateNonZeroSequence(std::uint64_t *sequence)
{
	if (sequence == nullptr)
		return false;
	for (int attempt = 0; attempt < 4; ++attempt)
	{
		if (!GenerateRandomBytes(
			reinterpret_cast<std::uint8_t *>(sequence),
			sizeof(*sequence)))
			return false;
		if (*sequence != 0)
			return true;
	}
	return false;
}

std::uint32_t MonotonicMilliseconds()
{
	const auto now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<std::uint32_t>(
		std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

std::uint64_t MonotonicMilliseconds64()
{
	const auto now = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<std::uint64_t>(
		std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

} // namespace

namespace remote
{

RDSKcpUdpSessionConfiguration::RDSKcpUdpSessionConfiguration()
	: maximumPendingWriteBytes(512U * 1024U)
	, maximumPendingReadBytes(KCP_RECEIVE_STAGING_BYTES)
	, helloIntervalMilliseconds(500)
	, pollIntervalMilliseconds(5)
	, bindingTimeoutMilliseconds(15000)
	, acknowledgementTimeoutMilliseconds(30000)
	, keepaliveIntervalMilliseconds(5000)
	, keyUpdateIntervalMilliseconds(30U * 60U * 1000U)
	, keyUpdateByteLimit(1024ULL * 1024ULL * 1024ULL)
{
}

RDSKcpUdpSessionMetrics::RDSKcpUdpSessionMetrics()
	: state(RDSKcpUdpSessionState::StoppedKcpUdpSessionState)
	, lastError(ERROR_SUCCESS)
	, elapsedMilliseconds(0)
	, sentDatagrams(0)
	, receivedDatagrams(0)
	, rejectedDatagrams(0)
	, sentBytes(0)
	, receivedBytes(0)
	, pendingWriteBytes(0)
	, pendingReadBytes(0)
	, kcp()
{
}

std::uint64_t RDSKcpUdpSessionMetrics::estimatedSendQueueMilliseconds() const
{
	const auto window = (std::min)(kcp.congestionWindow, kcp.remoteWindow);
	// Count both unsent segments and pending backlog beyond one active flight window.
	const std::uint64_t pendingOverflow =
		kcp.pendingSendSegments > static_cast<int>(window)
			? static_cast<std::uint64_t>(kcp.pendingSendSegments) - window
			: 0ULL;
	const std::uint64_t unsentSegments = (std::max)(
		static_cast<std::uint64_t>(kcp.queuedSendSegments),
		pendingOverflow);
	const std::uint64_t queuedBytes =
		unsentSegments * KCP_MAXIMUM_DATAGRAM_SIZE + pendingWriteBytes;
	if (queuedBytes == 0)
		return 0;
	if (kcp.estimatedBandwidthBytesPerSecond > 0)
	{
		// Avoid falsely treating 2-3 tiny interactive segments as congestion when the
		// cached delivery-rate sample came from low-rate mouse/cursor traffic.
		const std::uint64_t effectiveBw = (kcp.timeoutRetransmissions == 0 && kcp.queuedSendSegments < 8)
			? (std::max)(kcp.estimatedBandwidthBytesPerSecond, 128ULL * 1024ULL)
			: kcp.estimatedBandwidthBytesPerSecond;
		return (queuedBytes * 1000ULL) / effectiveBw;
	}
	const std::uint64_t unsent = unsentSegments
		+ (pendingWriteBytes + KCP_MAXIMUM_DATAGRAM_SIZE - 1) / KCP_MAXIMUM_DATAGRAM_SIZE;
	if (unsent == 0 || kcp.smoothedRttMilliseconds <= 0)
		return 0;
	if (window == 0)
		return 1000;
	return unsent * static_cast<std::uint64_t>(kcp.smoothedRttMilliseconds) / window;
}

class RDSKcpUdpSession::RDSKcpUdpSessionData
{
public:
	explicit RDSKcpUdpSessionData(
		const RDSKcpUdpSessionConfiguration &configuration);
	~RDSKcpUdpSessionData();

	int start(const RDSDataOffer &offer);
	int start(
		const RDSDataOffer &offer,
		RDSAeadKeyMaterial &&keyMaterial);
	void stop();
	RDSKcpUdpSessionState state() const;
	int lastError() const;
	int renewLease(const std::vector<std::uint8_t> &payload);
	int write(const std::uint8_t *data, std::size_t length);
	int read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead,
		std::uint32_t timeoutMilliseconds);
	std::size_t pendingWriteBytes() const;
	std::size_t pendingReadBytes() const;
	void setActivityCallback(std::function<void()> callback);
	void setTargetUnsentQueueMilliseconds(std::uint64_t milliseconds);
	RDSKcpUdpSessionMetrics metrics() const;

private:
	void run();
	int createSocket(RDSSocket *socketValue);
	int runChannel(RDSSocket *socketHolder);
	int sendPacket(SOCKET socketValue, const std::vector<std::uint8_t> &packet);
	int receivePackets(
		SOCKET socketValue,
		RDSKcpChannel *channel,
		bool *receivedAny,
		bool *hitBatchLimit);
	RDSKcpChannelResult pushWrites(RDSKcpChannel *channel, std::size_t *pushedBytes);
	RDSKcpChannelResult pullReads(RDSKcpChannel *channel);
	void notifyActivity();
	void setState(RDSKcpUdpSessionState stateValue, int errorCode);
	bool offerExpired() const;
	std::size_t unsentBackpressureBudgetLocked() const;
	std::int64_t estimatedRelayNowUnixLocked(std::int64_t nowMs) const;
	int startInternal(
		const RDSDataOffer &offer,
		RDSAeadKeyMaterial *keyMaterial);

	const RDSKcpUdpSessionConfiguration m_configuration;
	mutable std::mutex m_mutex;
	mutable std::mutex m_callbackMutex;
	std::function<void()> m_activityCallback;
	std::condition_variable m_condition;
	HANDLE m_wakeEvent;
	std::atomic<bool> m_stopRequested;
	std::atomic<RDSKcpUdpSessionState> m_state;
	std::atomic<int> m_lastError;
	std::atomic<std::uint64_t> m_startedMilliseconds;
	std::atomic<std::uint64_t> m_sentDatagrams;
	std::atomic<std::uint64_t> m_receivedDatagrams;
	std::atomic<std::uint64_t> m_rejectedDatagrams;
	std::atomic<std::uint64_t> m_sentBytes;
	std::atomic<std::uint64_t> m_receivedBytes;
	std::thread m_worker;
	RDSDataOffer m_offer;
	RDSAeadKeyMaterial m_keyMaterial;
	bool m_useAead;
	std::deque<std::vector<std::uint8_t>> m_pendingWrites;
	std::size_t m_pendingWriteBytes;
	std::deque<std::vector<std::uint8_t>> m_pendingReads;
	std::size_t m_pendingReadOffset;
	std::size_t m_pendingReadBytes;
	RDSKcpMetrics m_kcpMetrics;
	std::int64_t m_serverTimeBaseUnix;
	std::int64_t m_serverTimeBaseSteadyMs;
	std::atomic<std::int64_t> m_leaseDeadlineMs;
	std::atomic<std::uint64_t> m_targetUnsentQueueMs{KCP_TARGET_UNSENT_QUEUE_MS};
};

RDSKcpUdpSession::RDSKcpUdpSessionData::RDSKcpUdpSessionData(
	const RDSKcpUdpSessionConfiguration &configuration)
	: m_configuration(configuration)
	, m_wakeEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
	, m_stopRequested(false)
	, m_state(RDSKcpUdpSessionState::StoppedKcpUdpSessionState)
	, m_lastError(ERROR_SUCCESS)
	, m_startedMilliseconds(0)
	, m_sentDatagrams(0)
	, m_receivedDatagrams(0)
	, m_rejectedDatagrams(0)
	, m_sentBytes(0)
	, m_receivedBytes(0)
	, m_keyMaterial()
	, m_useAead(false)
	, m_pendingWriteBytes(0)
	, m_pendingReadOffset(0)
	, m_pendingReadBytes(0)
	, m_kcpMetrics()
	, m_serverTimeBaseUnix(0)
	, m_serverTimeBaseSteadyMs(0)
	, m_leaseDeadlineMs(0)
{
}

RDSKcpUdpSession::RDSKcpUdpSessionData::~RDSKcpUdpSessionData()
{
	stop();
	if (m_wakeEvent != nullptr)
	{
		CloseHandle(m_wakeEvent);
		m_wakeEvent = nullptr;
	}
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::start(const RDSDataOffer &offer)
{
	return startInternal(offer, nullptr);
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::start(
	const RDSDataOffer &offer,
	RDSAeadKeyMaterial &&keyMaterial)
{
	if (!keyMaterial.isConfigured())
		return ERROR_INVALID_PARAMETER;
	return startInternal(offer, &keyMaterial);
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::startInternal(
	const RDSDataOffer &offer,
	RDSAeadKeyMaterial *keyMaterial)
{
	if (m_configuration.maximumPendingWriteBytes == 0
		|| m_configuration.maximumPendingReadBytes == 0
		|| m_configuration.helloIntervalMilliseconds == 0
		|| m_configuration.pollIntervalMilliseconds == 0
		|| m_configuration.pollIntervalMilliseconds > 1000
		|| m_configuration.bindingTimeoutMilliseconds == 0
		|| m_configuration.acknowledgementTimeoutMilliseconds == 0
		|| m_configuration.keepaliveIntervalMilliseconds == 0)
		return ERROR_INVALID_PARAMETER;
	std::vector<std::uint8_t> encodedOffer;
	if (EncodeDataOffer(offer, &encodedOffer)
		!= RDSDataOfferResult::SuccessDataOfferResult)
		return ERROR_INVALID_PARAMETER;
	if (state() != RDSKcpUdpSessionState::StoppedKcpUdpSessionState
		&& state() != RDSKcpUdpSessionState::FailedKcpUdpSessionState)
		return ERROR_BUSY;
	if (m_worker.joinable())
		m_worker.join();

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_offer = offer;
		const std::int64_t nowMs = static_cast<std::int64_t>(MonotonicMilliseconds64());
		if (offer.serverTimeBaseUnix > 0)
		{
			m_serverTimeBaseUnix = offer.serverTimeBaseUnix;
			m_serverTimeBaseSteadyMs = offer.serverTimeBaseSteadyMs > 0
				? offer.serverTimeBaseSteadyMs
				: nowMs;
		}
		else
		{
			// Legacy relays without HELLO_CAPABILITY_SERVER_TIME: capture one local anchor at start
			// so subsequent lease renewals still rely purely on steady_clock.
			m_serverTimeBaseUnix = static_cast<std::int64_t>(std::time(nullptr));
			m_serverTimeBaseSteadyMs = nowMs;
		}
		const std::int64_t relayNow = estimatedRelayNowUnixLocked(nowMs);
		const std::int64_t remainingSeconds = offer.expiresAtUnix - relayNow;
		m_leaseDeadlineMs.store(remainingSeconds > 0
			? nowMs + remainingSeconds * 1000LL
			: nowMs);
		m_keyMaterial.clear();
		m_useAead = keyMaterial != nullptr;
		if (keyMaterial != nullptr)
			m_keyMaterial = std::move(*keyMaterial);
		m_pendingWrites.clear();
		m_pendingWriteBytes = 0;
		m_pendingReads.clear();
		m_pendingReadOffset = 0;
		m_pendingReadBytes = 0;
		m_kcpMetrics = RDSKcpMetrics();
	}
	m_stopRequested.store(false);
	m_startedMilliseconds.store(MonotonicMilliseconds64());
	m_sentDatagrams.store(0);
	m_receivedDatagrams.store(0);
	m_rejectedDatagrams.store(0);
	m_sentBytes.store(0);
	m_receivedBytes.store(0);
	setState(RDSKcpUdpSessionState::StartingKcpUdpSessionState, ERROR_SUCCESS);
	try
	{
		m_worker = std::thread(&RDSKcpUdpSessionData::run, this);
	}
	catch (const std::system_error &)
	{
		m_keyMaterial.clear();
		m_useAead = false;
		setState(
			RDSKcpUdpSessionState::FailedKcpUdpSessionState,
			ERROR_NOT_ENOUGH_MEMORY);
		return ERROR_NOT_ENOUGH_MEMORY;
	}
	return ERROR_SUCCESS;
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::stop()
{
	m_stopRequested.store(true);
	if (m_wakeEvent != nullptr)
		SetEvent(m_wakeEvent);
	m_condition.notify_all();
	if (m_worker.joinable() && m_worker.get_id() != std::this_thread::get_id())
		m_worker.join();
	m_keyMaterial.clear();
	m_useAead = false;
	setState(RDSKcpUdpSessionState::StoppedKcpUdpSessionState, ERROR_SUCCESS);
}

RDSKcpUdpSessionState RDSKcpUdpSession::RDSKcpUdpSessionData::state() const
{
	return m_state.load();
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::lastError() const
{
	return m_lastError.load();
}

std::size_t RDSKcpUdpSession::RDSKcpUdpSessionData::unsentBackpressureBudgetLocked() const
{
	// Keep enough unsent staging data queued so KCP never starves between worker ticks
	// while strictly preventing multi-second video bufferbloat (especially on legacy Win7
	// hosts without FrameCaptureIntervalInMs, where immediate transport backpressure forces
	// rdpencom to coalesce stale scroll regions instead of building a 6-7s backlog).
	const std::size_t hardCap = (std::min)(
		m_configuration.maximumPendingWriteBytes,
		KCP_MAXIMUM_UNSENT_BUDGET_BYTES);
	std::size_t budget = KCP_INITIAL_UNSENT_BUDGET_BYTES;
	if (m_kcpMetrics.estimatedBandwidthBytesPerSecond > 0)
	{
		// Respect targetMs directly instead of scaling upward with smoothedRtt (which includes
		// standing router queueing and would expand the staging buffer during congestion).
		const std::uint64_t targetMs = m_targetUnsentQueueMs.load(std::memory_order_relaxed);
		const std::uint64_t targetBytes =
			(m_kcpMetrics.estimatedBandwidthBytesPerSecond * targetMs) / 1000ULL;
		budget = static_cast<std::size_t>((std::min<std::uint64_t>)(
			hardCap,
			(std::max<std::uint64_t>)(KCP_MINIMUM_UNSENT_BUDGET_BYTES, targetBytes)));
	}
	else
	{
		const std::uint32_t window = (std::min)(
			m_kcpMetrics.congestionWindow,
			m_kcpMetrics.remoteWindow);
		if (window > 0)
		{
			const std::uint64_t windowBytes =
				static_cast<std::uint64_t>(window) * KCP_MAXIMUM_DATAGRAM_SIZE;
			budget = static_cast<std::size_t>((std::min<std::uint64_t>)(
				hardCap,
				(std::max<std::uint64_t>)(KCP_INITIAL_UNSENT_BUDGET_BYTES, windowBytes)));
		}
	}
	return (std::min)(budget, m_configuration.maximumPendingWriteBytes);
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::write(
	const std::uint8_t *data,
	std::size_t length)
{
	if (data == nullptr || length == 0
		|| length > m_configuration.maximumPendingWriteBytes)
		return ERROR_INVALID_PARAMETER;
	if (state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
		return WSAENOTCONN;

	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_pendingWriteBytes + length
		> m_configuration.maximumPendingWriteBytes)
		return WSAEWOULDBLOCK;
	const std::uint32_t activeWindow = (std::min)(
		m_kcpMetrics.congestionWindow,
		m_kcpMetrics.remoteWindow);
	const std::size_t pendingOverflowSegments =
		(activeWindow > 0 && m_kcpMetrics.pendingSendSegments > static_cast<int>(activeWindow))
			? static_cast<std::size_t>(m_kcpMetrics.pendingSendSegments) - activeWindow
			: 0U;
	const std::size_t kcpUnsentSegments = (std::max)(
		static_cast<std::size_t>((std::max)(0, m_kcpMetrics.queuedSendSegments)),
		pendingOverflowSegments);
	const std::size_t kcpUnsentBytes = kcpUnsentSegments * KCP_MAXIMUM_DATAGRAM_SIZE;
	const std::size_t totalUnsentBytes = m_pendingWriteBytes + kcpUnsentBytes;
	const std::size_t budget = unsentBackpressureBudgetLocked();
	if (totalUnsentBytes > 0 && (totalUnsentBytes >= budget || totalUnsentBytes + length > budget))
		return WSAEWOULDBLOCK;
	std::size_t offset = 0;
	while (offset < length)
	{
		const std::size_t chunkSize =
			(std::min)(KCP_WORKER_WRITE_CHUNK_SIZE, length - offset);
		m_pendingWrites.emplace_back(data + offset, data + offset + chunkSize);
		offset += chunkSize;
	}
	m_pendingWriteBytes += length;
	if (m_wakeEvent != nullptr)
		SetEvent(m_wakeEvent);
	m_condition.notify_all();
	return ERROR_SUCCESS;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead,
	std::uint32_t timeoutMilliseconds)
{
	if (bytesRead != nullptr)
		*bytesRead = 0;
	if (buffer == nullptr || capacity == 0 || bytesRead == nullptr)
		return ERROR_INVALID_PARAMETER;

	std::unique_lock<std::mutex> lock(m_mutex);
	const auto ready = [this]()
	{
		const RDSKcpUdpSessionState stateValue = state();
		return m_pendingReadBytes != 0
			|| stateValue == RDSKcpUdpSessionState::FailedKcpUdpSessionState
			|| stateValue == RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
	};
	if (!ready())
	{
		if (timeoutMilliseconds == 0)
			return WSAEWOULDBLOCK;
		if (!m_condition.wait_for(
			lock,
			std::chrono::milliseconds(timeoutMilliseconds),
			ready))
			return WSAETIMEDOUT;
	}
	if (m_pendingReadBytes == 0)
		return state() == RDSKcpUdpSessionState::FailedKcpUdpSessionState
			? lastError()
			: WSA_OPERATION_ABORTED;

	const bool wasReadBackpressured =
		m_pendingReadBytes > m_configuration.maximumPendingReadBytes / KCP_RECEIVE_PRESSURE_DIVISOR;
	std::size_t copied = 0;
	while (copied < capacity && !m_pendingReads.empty())
	{
		const std::vector<std::uint8_t> &front = m_pendingReads.front();
		const std::size_t available = front.size() - m_pendingReadOffset;
		const std::size_t amount = (std::min)(available, capacity - copied);
		std::copy_n(front.data() + m_pendingReadOffset, amount, buffer + copied);
		copied += amount;
		m_pendingReadOffset += amount;
		m_pendingReadBytes -= amount;
		if (m_pendingReadOffset == front.size())
		{
			m_pendingReads.pop_front();
			m_pendingReadOffset = 0;
		}
	}
	// Wake the KCP worker immediately whenever draining frees receive buffer space so
	// pullReads() empties KCP rcv_queue and reopens rmt_wnd in <1 ms instead of stalling.
	if (copied > 0 && wasReadBackpressured && m_wakeEvent != nullptr)
		SetEvent(m_wakeEvent);
	*bytesRead = copied;
	return ERROR_SUCCESS;
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::setTargetUnsentQueueMilliseconds(std::uint64_t milliseconds)
{
	const std::uint64_t clamped = (std::max<std::uint64_t>)(12ULL, (std::min<std::uint64_t>)(milliseconds, 120ULL));
	m_targetUnsentQueueMs.store(clamped, std::memory_order_relaxed);
	if (m_wakeEvent != nullptr)
		SetEvent(m_wakeEvent);
}

std::size_t RDSKcpUdpSession::RDSKcpUdpSessionData::pendingWriteBytes() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_pendingWriteBytes;
}

std::size_t RDSKcpUdpSession::RDSKcpUdpSessionData::pendingReadBytes() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_pendingReadBytes;
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::setActivityCallback(
	std::function<void()> callback)
{
	std::lock_guard<std::mutex> lock(m_callbackMutex);
	m_activityCallback = std::move(callback);
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::notifyActivity()
{
	std::lock_guard<std::mutex> lock(m_callbackMutex);
	if (m_activityCallback)
		m_activityCallback();
}

RDSKcpUdpSessionMetrics RDSKcpUdpSession::RDSKcpUdpSessionData::metrics() const
{
	RDSKcpUdpSessionMetrics snapshot;
	snapshot.state = state();
	snapshot.lastError = lastError();
	const std::uint64_t startedMilliseconds = m_startedMilliseconds.load();
	if (startedMilliseconds != 0)
		snapshot.elapsedMilliseconds = MonotonicMilliseconds64() - startedMilliseconds;
	snapshot.sentDatagrams = m_sentDatagrams.load();
	snapshot.receivedDatagrams = m_receivedDatagrams.load();
	snapshot.rejectedDatagrams = m_rejectedDatagrams.load();
	snapshot.sentBytes = m_sentBytes.load();
	snapshot.receivedBytes = m_receivedBytes.load();
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		snapshot.pendingWriteBytes = m_pendingWriteBytes;
		snapshot.pendingReadBytes = m_pendingReadBytes;
		snapshot.kcp = m_kcpMetrics;
	}
	return snapshot;
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::run()
{
	// Keep KCP pacing and input forwarding responsive even when the local RDP encoder/decoder is busy.
	(void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	const RDSScopedHighResolutionTimer highResolutionTimer;
	WSADATA winsockData = {};
	int result = WSAStartup(MAKEWORD(2, 2), &winsockData);
	if (result != ERROR_SUCCESS)
	{
		setState(RDSKcpUdpSessionState::FailedKcpUdpSessionState, result);
		return;
	}

	RDSSocket socketValue;
	result = createSocket(&socketValue);
	if (result == ERROR_SUCCESS)
	{
		setState(RDSKcpUdpSessionState::BindingKcpUdpSessionState, ERROR_SUCCESS);
		result = runChannel(&socketValue);
	}
	socketValue.reset(INVALID_SOCKET);
	WSACleanup();
	if (!m_stopRequested.load() && result != ERROR_SUCCESS)
		setState(RDSKcpUdpSessionState::FailedKcpUdpSessionState, result);
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::createSocket(
	RDSSocket *socketValue)
{
	if (socketValue == nullptr)
		return WSAEINVAL;
	std::string host;
	std::string port;
	if (!SplitEndpointAddress(m_offer.address, &host, &port))
		return WSAEINVAL;

	ADDRINFOA hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	hints.ai_protocol = IPPROTO_UDP;
	ADDRINFOA *rawAddressInfo = nullptr;
	int result = getaddrinfo(host.c_str(), port.c_str(), &hints, &rawAddressInfo);
	if (result != ERROR_SUCCESS)
		return result;
	std::unique_ptr<ADDRINFOA, RDSAddressInfoDeleter> addressInfo(rawAddressInfo);

	for (ADDRINFOA *current = addressInfo.get(); current != nullptr; current = current->ai_next)
	{
		const SOCKET candidate = socket(
			current->ai_family,
			current->ai_socktype,
			current->ai_protocol);
		if (candidate == INVALID_SOCKET)
		{
			result = WSAGetLastError();
			continue;
		}
		if (connect(
			candidate,
			current->ai_addr,
			static_cast<int>(current->ai_addrlen)) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closesocket(candidate);
			continue;
		}
		u_long nonBlocking = 1;
		if (ioctlsocket(candidate, FIONBIO, &nonBlocking) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closesocket(candidate);
			continue;
		}
		const int bufferSize = KCP_UDP_SOCKET_BUFFER_BYTES;
		setsockopt(
			candidate,
			SOL_SOCKET,
			SO_RCVBUF,
			reinterpret_cast<const char *>(&bufferSize),
			sizeof(bufferSize));
		setsockopt(
			candidate,
			SOL_SOCKET,
			SO_SNDBUF,
			reinterpret_cast<const char *>(&bufferSize),
			sizeof(bufferSize));
		BOOL connReset = FALSE;
		DWORD bytesReturned = 0;
		WSAIoctl(
			candidate,
			SIO_UDP_CONNRESET,
			&connReset,
			sizeof(connReset),
			nullptr,
			0,
			&bytesReturned,
			nullptr,
			nullptr);
		socketValue->reset(candidate);
		return ERROR_SUCCESS;
	}
	return result == ERROR_SUCCESS ? WSAEHOSTUNREACH : result;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::runChannel(RDSSocket *socketHolder)
{
	if (socketHolder == nullptr || socketHolder->get() == INVALID_SOCKET)
		return WSAEINVAL;
	std::uint64_t packetSequence = 0;
	std::uint64_t helloSequence = 0;
	RDSDataPlaneNonce nonce{};
	if (!GenerateNonZeroSequence(&packetSequence)
		|| !GenerateNonZeroSequence(&helloSequence)
		|| !GenerateRandomBytes(nonce.data(), nonce.size()))
		return ERROR_GEN_FAILURE;
	std::unique_ptr<RDSKcpChannel> channel;
	RDSKcpConfiguration channelConfiguration;
	channelConfiguration.keyUpdateIntervalMilliseconds = m_configuration.keyUpdateIntervalMilliseconds;
	channelConfiguration.keyUpdateByteLimit = m_configuration.keyUpdateByteLimit;
	if (m_useAead)
		channel = std::make_unique<RDSKcpChannel>(m_offer, packetSequence, m_keyMaterial, channelConfiguration);
	else
		channel = std::make_unique<RDSKcpChannel>(m_offer, packetSequence);
	m_keyMaterial.clear();
	if (!channel || channel->state() == RDSKcpChannelState::InvalidKcpChannelState)
		return WSAEINVAL;
	std::vector<std::uint8_t> hello;
	if (channel->buildHello(nonce, helloSequence, &hello)
		!= RDSKcpChannelResult::SuccessKcpChannelResult)
		return WSAEINVAL;

	RDSWsaEvent socketEvent(WSACreateEvent());
	if (socketEvent.get() == WSA_INVALID_EVENT)
		return WSAGetLastError();
	if (WSAEventSelect(socketHolder->get(), socketEvent.get(), FD_READ) == SOCKET_ERROR)
		return WSAGetLastError();
	RDSKernelHandle pacingTimer(CreateWaitableTimerExW(
		nullptr,
		nullptr,
		CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
		TIMER_ALL_ACCESS));

	auto nextHello = std::chrono::steady_clock::time_point::min();
	std::uint32_t bindingHelloAttempts = 0;
	auto nextFastProbe = std::chrono::steady_clock::time_point::min();
	auto nextSocketRecreate = std::chrono::steady_clock::time_point::min();
	const auto bindingDeadline = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(m_configuration.bindingTimeoutMilliseconds);
	auto progressAt = std::chrono::steady_clock::now();
	auto lastInboundAt = progressAt;
	std::uint64_t lastReceivedDatagrams = m_receivedDatagrams.load();
	std::uint64_t acknowledgedSegments = 0;
	std::uint64_t selectiveAcknowledgedSegments = 0;
	auto nextSilentNatRecreate = std::chrono::steady_clock::time_point::min();
	bool pendingReceiveDrain = false;
	bool hasTinyBatchDeadline = false;
	std::uint32_t tinyBatchDeadlineMs = 0;
	std::uint32_t lastDataFlushMs = 0;
	std::uint32_t receiveWindowRampSegments = 0U;
	std::chrono::steady_clock::time_point lastReceiveWindowRampAt{};
	while (!m_stopRequested.load())
	{
		if (offerExpired())
			return WSAETIMEDOUT;
		const auto now = std::chrono::steady_clock::now();
		if (channel->state() == RDSKcpChannelState::WaitingForReadyKcpChannelState && now >= bindingDeadline)
			return WSAETIMEDOUT;
		if (now >= nextHello)
		{
			const int result = sendPacket(socketHolder->get(), hello);
			if (result != ERROR_SUCCESS)
			{
				if (!IsTransientUdpNetworkError(result))
					return result;
				if (now >= nextSocketRecreate)
				{
					nextSocketRecreate = now + KCP_SOCKET_RECREATE_COOLDOWN;
					if (createSocket(socketHolder) == ERROR_SUCCESS)
						WSAEventSelect(socketHolder->get(), socketEvent.get(), FD_READ);
				}
			}
			std::uint32_t interval = m_configuration.keepaliveIntervalMilliseconds;
			if (channel->state() == RDSKcpChannelState::WaitingForReadyKcpChannelState)
			{
				// Probe aggressively at <=80 ms for the first ~0.8 s so cross-WAN peers whose
				// DATA_OFFERs arrive slightly staggered complete UDP route binding immediately
				// instead of idling for a full 500 ms interval.
				interval = bindingHelloAttempts < 10U
					? (std::min<std::uint32_t>)(m_configuration.helloIntervalMilliseconds, 80U)
					: m_configuration.helloIntervalMilliseconds;
				++bindingHelloAttempts;
			}
			else
			{
				bindingHelloAttempts = 0;
			}
			nextHello = now + std::chrono::milliseconds(interval);
		}

		DWORD waitMs = pendingReceiveDrain ? 0U : m_configuration.pollIntervalMilliseconds;
		if (!pendingReceiveDrain && channel->state() == RDSKcpChannelState::ActiveKcpChannelState)
		{
			const std::uint32_t nowMs = MonotonicMilliseconds();
			std::uint32_t nextUpdateMs = channel->nextUpdateTime(nowMs);
			if (hasTinyBatchDeadline && static_cast<std::int32_t>(tinyBatchDeadlineMs - nextUpdateMs) < 0)
				nextUpdateMs = tinyBatchDeadlineMs;
			const std::int32_t deltaMs = static_cast<std::int32_t>(nextUpdateMs - nowMs);
			if (deltaMs <= 0)
				waitMs = 1;
			else if (static_cast<DWORD>(deltaMs) < waitMs)
				waitMs = static_cast<DWORD>(deltaMs);
		}
		WSAEVENT waitHandles[3] = {socketEvent.get(), nullptr, nullptr};
		DWORD handleCount = 1U;
		if (m_wakeEvent != nullptr)
			waitHandles[handleCount++] = m_wakeEvent;
		DWORD waitTimeoutMs = waitMs;
		if (waitMs > 0 && pacingTimer.get() != nullptr)
		{
			LARGE_INTEGER dueTime{};
			dueTime.QuadPart = -static_cast<LONGLONG>(waitMs) * 10000LL;
			if (SetWaitableTimer(pacingTimer.get(), &dueTime, 0, nullptr, nullptr, FALSE))
			{
				waitHandles[handleCount++] = pacingTimer.get();
				waitTimeoutMs = waitMs + 25U;
			}
		}
		const DWORD waitResult = WSAWaitForMultipleEvents(
			handleCount,
			waitHandles,
			FALSE,
			waitTimeoutMs,
			FALSE);
		if (waitResult == WSA_WAIT_FAILED)
			return WSAGetLastError();
		if (m_wakeEvent != nullptr)
			ResetEvent(m_wakeEvent);
		bool receivedAny = false;
		bool hitReceiveBatchLimit = false;
		if (waitResult == WSA_WAIT_EVENT_0)
		{
			WSANETWORKEVENTS networkEvents = {};
			WSAEnumNetworkEvents(socketHolder->get(), socketEvent.get(), &networkEvents);
		}
		{
			const int result = receivePackets(
				socketHolder->get(),
				channel.get(),
				&receivedAny,
				&hitReceiveBatchLimit);
			if (result != ERROR_SUCCESS)
			{
				if (!IsTransientUdpNetworkError(result))
					return result;
				if (std::chrono::steady_clock::now() >= nextSocketRecreate)
				{
					nextSocketRecreate = std::chrono::steady_clock::now() + KCP_SOCKET_RECREATE_COOLDOWN;
					if (createSocket(socketHolder) == ERROR_SUCCESS)
					{
						WSAEventSelect(socketHolder->get(), socketEvent.get(), FD_READ);
						nextHello = std::chrono::steady_clock::time_point::min();
						bindingHelloAttempts = 0;
					}
				}
			}
		}
		pendingReceiveDrain = hitReceiveBatchLimit;

		const std::uint64_t currentReceived = m_receivedDatagrams.load();
		if (currentReceived != lastReceivedDatagrams)
		{
			lastReceivedDatagrams = currentReceived;
			lastInboundAt = std::chrono::steady_clock::now();
		}

		if (channel->state() != RDSKcpChannelState::ActiveKcpChannelState)
			continue;
		const auto activeNow = std::chrono::steady_clock::now();
		if (state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
		{
			setState(RDSKcpUdpSessionState::ActiveKcpUdpSessionState, ERROR_SUCCESS);
			progressAt = activeNow;
			lastInboundAt = activeNow;
			nextHello = activeNow + std::chrono::milliseconds(m_configuration.keepaliveIntervalMilliseconds);
		}

		std::size_t pushedBytes = 0;
		RDSKcpChannelResult channelResult = pushWrites(channel.get(), &pushedBytes);
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult
			&& channelResult != RDSKcpChannelResult::QueueFullKcpChannelResult)
			return WSAEPROTONOSUPPORT;
		// Advertise the receive window after moving available bytes into the bounded application queue.
		channelResult = pullReads(channel.get());
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult
			&& channelResult != RDSKcpChannelResult::NoDataKcpChannelResult)
			return WSAEPROTONOSUPPORT;
		{
			std::size_t queuedReadBytes = 0;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				queuedReadBytes = m_pendingReadBytes;
			}
			// Keep the full flight window while the viewer drains smoothly. Apply backpressure
			// early when decoding falls behind, and ramp the receive window back up progressively
			// (8 -> 16 -> 32 -> 64 -> 128 -> unlimited) instead of snapping open to 192 segments at once.
			if (queuedReadBytes <= m_configuration.maximumPendingReadBytes / KCP_RECEIVE_PRESSURE_DIVISOR)
			{
				if (receiveWindowRampSegments == 0U)
				{
					channel->setAdvertisedReceiveWindowLimit(std::nullopt);
				}
				else
				{
					const int kcpRecvQueued = channel->metrics().receiveQueueSegments;
					if (kcpRecvQueued == 0
						&& (activeNow - lastReceiveWindowRampAt) >= std::chrono::milliseconds(20))
					{
						if (receiveWindowRampSegments >= 512U)
							receiveWindowRampSegments = 0U;
						else
							receiveWindowRampSegments = (std::min)(
								std::uint32_t{512U}, receiveWindowRampSegments * 2U);
						lastReceiveWindowRampAt = activeNow;
					}
					channel->setAdvertisedReceiveWindowLimit(
						receiveWindowRampSegments == 0U
							? std::nullopt
							: std::optional<std::uint32_t>(receiveWindowRampSegments));
				}
			}
			else
			{
				const std::size_t freeBytes = queuedReadBytes < m_configuration.maximumPendingReadBytes
					? (m_configuration.maximumPendingReadBytes - queuedReadBytes)
					: 0U;
				const std::uint32_t freeSegments = freeBytes == 0U
					? 0U
					: static_cast<std::uint32_t>((std::max<std::size_t>)(
						1U, (freeBytes + KCP_SEGMENT_PAYLOAD_MSS - 1U) / KCP_SEGMENT_PAYLOAD_MSS));
				receiveWindowRampSegments = (std::max)(std::uint32_t{16U}, freeSegments);
				lastReceiveWindowRampAt = activeNow;
				channel->setAdvertisedReceiveWindowLimit(freeSegments);
			}
		}
		const std::uint32_t kcpNowMs = MonotonicMilliseconds();
		bool flushNow = false;
		if (pushedBytes > 0)
		{
			// Coalesce rapid high-polling-rate mouse moves (<= 96 bytes) for up to 2 ms when
			// an active flight is already in progress, slashing 500-1000 Hz mouse UDP overhead
			// while keeping first moves, clicks, and video frames at 0 ms flush latency.
			const bool deferTinyMouseMove = pushedBytes <= 96U
				&& channel->metrics().pendingSendSegments > 1
				&& static_cast<std::int32_t>(kcpNowMs - lastDataFlushMs) < 2;
			if (deferTinyMouseMove)
			{
				if (!hasTinyBatchDeadline)
				{
					hasTinyBatchDeadline = true;
					tinyBatchDeadlineMs = lastDataFlushMs + 2U;
				}
			}
			else
			{
				flushNow = true;
			}
		}
		const bool flushTriggeredByTinyBatch = !flushNow && hasTinyBatchDeadline
			&& static_cast<std::int32_t>(kcpNowMs - tinyBatchDeadlineMs) >= 0;
		if (flushTriggeredByTinyBatch)
			flushNow = true;
		if (!flushNow && !hasTinyBatchDeadline && channel->shouldFlushNow(kcpNowMs))
			flushNow = true;
		channelResult = flushNow
			? channel->flush(kcpNowMs)
			: channel->update(kcpNowMs);
		if (flushNow)
		{
			hasTinyBatchDeadline = false;
			if (pushedBytes > 0 || flushTriggeredByTinyBatch)
				lastDataFlushMs = kcpNowMs;
		}
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult)
			return channelResult == RDSKcpChannelResult::QueueFullKcpChannelResult
				? WSAENOBUFS
				: WSAEPROTONOSUPPORT;

		std::vector<std::uint8_t> packet;
		while (channel->takeOutputPacket(&packet))
		{
			const int result = sendPacket(socketHolder->get(), packet);
			if (result != ERROR_SUCCESS)
			{
				if (!IsTransientUdpNetworkError(result))
					return result;
				if (activeNow >= nextSocketRecreate)
				{
					nextSocketRecreate = activeNow + KCP_SOCKET_RECREATE_COOLDOWN;
					if (createSocket(socketHolder) == ERROR_SUCCESS)
					{
						WSAEventSelect(socketHolder->get(), socketEvent.get(), FD_READ);
						nextHello = std::chrono::steady_clock::time_point::min();
						bindingHelloAttempts = 0;
					}
				}
				break;
			}
		}
		const RDSKcpMetrics metrics = channel->metrics();
		bool writeHeadroomOpened = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			const bool drainedSegments = metrics.queuedSendSegments < m_kcpMetrics.queuedSendSegments
				|| metrics.pendingSendSegments < m_kcpMetrics.pendingSendSegments;
			m_kcpMetrics = metrics;
			const std::size_t kcpUnsentBytes =
				static_cast<std::size_t>((std::max)(0, m_kcpMetrics.queuedSendSegments))
				* KCP_MAXIMUM_DATAGRAM_SIZE;
			writeHeadroomOpened = (drainedSegments || pushedBytes > 0)
				&& (m_pendingWriteBytes + kcpUnsentBytes < unsentBackpressureBudgetLocked());
		}
		if (writeHeadroomOpened)
			notifyActivity();
		// Trigger an early NAT-rebind probe if outgoing segments see no inbound reply for 2s.
		if (metrics.pendingSendSegments > 0
			&& activeNow - lastInboundAt >= KCP_FAST_REBIND_PROBE_IDLE
			&& activeNow >= nextFastProbe)
		{
			nextFastProbe = activeNow + KCP_FAST_REBIND_PROBE_COOLDOWN;
			nextHello = std::chrono::steady_clock::time_point::min();
		}
		// If same-socket HELLO probes still get zero inbound replies for 10s, the local NAT mapping
		// may have silently blackholed the port (send() rarely returns an error for UDP). Rebind on
		// a fresh ephemeral socket so kturn's authenticated rebind challenge/proof can restore traffic.
		if (metrics.pendingSendSegments > 0
			&& activeNow - lastInboundAt >= KCP_SILENT_NAT_RECREATE_IDLE
			&& activeNow >= nextSilentNatRecreate
			&& activeNow >= nextSocketRecreate)
		{
			nextSilentNatRecreate = activeNow + KCP_SILENT_NAT_RECREATE_COOLDOWN;
			nextSocketRecreate = activeNow + KCP_SOCKET_RECREATE_COOLDOWN;
			if (createSocket(socketHolder) == ERROR_SUCCESS)
			{
				WSAEventSelect(socketHolder->get(), socketEvent.get(), FD_READ);
				nextHello = std::chrono::steady_clock::time_point::min();
				bindingHelloAttempts = 0;
			}
		}
		// Inbound traffic cannot keep a stalled sender alive without ACK/SACK delivery progress.
		if (metrics.pendingSendSegments == 0
			|| metrics.acknowledgedSegments != acknowledgedSegments
			|| metrics.selectiveAcknowledgedSegments != selectiveAcknowledgedSegments)
		{
			progressAt = activeNow;
			acknowledgedSegments = metrics.acknowledgedSegments;
			selectiveAcknowledgedSegments = metrics.selectiveAcknowledgedSegments;
		}
		else if (activeNow - progressAt >= std::chrono::milliseconds(m_configuration.acknowledgementTimeoutMilliseconds))
		{
			return WSAETIMEDOUT;
		}
	}
	return ERROR_SUCCESS;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::sendPacket(
	SOCKET socketValue,
	const std::vector<std::uint8_t> &packet)
{
	const int sent = send(
		socketValue,
		reinterpret_cast<const char *>(packet.data()),
		static_cast<int>(packet.size()),
		0);
	if (sent == static_cast<int>(packet.size()))
	{
		m_sentDatagrams.fetch_add(1);
		m_sentBytes.fetch_add(packet.size());
		return ERROR_SUCCESS;
	}
	if (sent != SOCKET_ERROR)
		return WSAEMSGSIZE;
	const int errorCode = WSAGetLastError();
	return errorCode == WSAEWOULDBLOCK || errorCode == WSAENOBUFS
		|| errorCode == WSAECONNRESET || errorCode == WSAENETRESET
		? ERROR_SUCCESS
		: errorCode;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::receivePackets(
	SOCKET socketValue,
	RDSKcpChannel *channel,
	bool *receivedAny,
	bool *hitBatchLimit)
{
	if (receivedAny != nullptr)
		*receivedAny = false;
	if (hitBatchLimit != nullptr)
		*hitBatchLimit = false;
	std::array<std::uint8_t, UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE + 1U> buffer{};
	for (std::size_t packetIndex = 0; packetIndex < KCP_MAXIMUM_RECEIVE_BATCH; ++packetIndex)
	{
		const int received = recv(
			socketValue,
			reinterpret_cast<char *>(buffer.data()),
			static_cast<int>(buffer.size()),
			0);
		if (received == SOCKET_ERROR)
		{
			const int errorCode = WSAGetLastError();
			if (errorCode == WSAEWOULDBLOCK)
				return ERROR_SUCCESS;
			if (errorCode == WSAECONNRESET || errorCode == WSAENETRESET || errorCode == WSAEMSGSIZE)
			{
				m_rejectedDatagrams.fetch_add(1);
				continue;
			}
			return errorCode;
		}
		if (received <= 0)
			continue;
		if (received > static_cast<int>(UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE))
		{
			m_rejectedDatagrams.fetch_add(1);
			continue;
		}
		m_receivedDatagrams.fetch_add(1);
		m_receivedBytes.fetch_add(static_cast<std::uint64_t>(received));
		std::vector<std::uint8_t> packet(
			buffer.begin(),
			buffer.begin() + received);
		RDSUdpEnvelope envelope;
		if (DecodeUdpEnvelope(packet, &envelope) == RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
			&& envelope.type == RDSUdpPacketType::RebindChallengeUdpPacketType)
		{
			std::vector<std::uint8_t> proof;
			if (BuildDataRebindProof(m_offer, envelope, &proof)
				== RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
			{
				const int result = sendPacket(socketValue, proof);
				if (result != ERROR_SUCCESS)
					return result;
			}
			else
			{
				m_rejectedDatagrams.fetch_add(1);
			}
			continue;
		}
		if (channel->inputPacket(packet, MonotonicMilliseconds())
			!= RDSKcpChannelResult::SuccessKcpChannelResult)
		{
			m_rejectedDatagrams.fetch_add(1);
		}
		else if (receivedAny != nullptr)
		{
			*receivedAny = true;
		}
	}
	if (hitBatchLimit != nullptr)
		*hitBatchLimit = true;
	return ERROR_SUCCESS;
}

RDSKcpChannelResult RDSKcpUdpSession::RDSKcpUdpSessionData::pushWrites(
	RDSKcpChannel *channel,
	std::size_t *pushedBytes)
{
	if (pushedBytes != nullptr)
		*pushedBytes = 0;
	std::size_t drainedBytes = 0;
	RDSKcpChannelResult finalResult = RDSKcpChannelResult::SuccessKcpChannelResult;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		while (!m_pendingWrites.empty())
		{
			const std::vector<std::uint8_t> &front = m_pendingWrites.front();
			const RDSKcpChannelResult result = channel->write(front.data(), front.size());
			if (result == RDSKcpChannelResult::QueueFullKcpChannelResult
				|| result != RDSKcpChannelResult::SuccessKcpChannelResult)
			{
				finalResult = result;
				break;
			}
			drainedBytes += front.size();
			m_pendingWriteBytes -= front.size();
			m_pendingWrites.pop_front();
		}
		if (drainedBytes > 0)
		{
			// Atomically reflect newly queued KCP segments before releasing m_mutex so
			// concurrent write() calls cannot observe a stale queuedSendSegments==0 window.
			m_kcpMetrics = channel->metrics();
		}
	}
	if (drainedBytes > 0 && pushedBytes != nullptr)
		*pushedBytes = drainedBytes;
	return finalResult;
}

RDSKcpChannelResult RDSKcpUdpSession::RDSKcpUdpSessionData::pullReads(
	RDSKcpChannel *channel)
{
	std::array<std::uint8_t, KCP_WORKER_READ_CHUNK_SIZE> buffer = {};
	for (;;)
	{
		std::size_t capacity = 0;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			capacity = m_configuration.maximumPendingReadBytes - m_pendingReadBytes;
		}
		if (capacity == 0)
			return RDSKcpChannelResult::SuccessKcpChannelResult;

		const std::size_t batchLimit = (std::min)(capacity, buffer.size());
		std::size_t batchBytes = 0;
		bool exhausted = false;
		while (batchBytes < batchLimit)
		{
			std::size_t bytesRead = 0;
			const RDSKcpChannelResult result = channel->read(
				buffer.data() + batchBytes, batchLimit - batchBytes, &bytesRead);
			if (result == RDSKcpChannelResult::NoDataKcpChannelResult)
			{
				exhausted = true;
				break;
			}
			if (result != RDSKcpChannelResult::SuccessKcpChannelResult)
				return result;
			batchBytes += bytesRead;
		}
		if (batchBytes != 0)
		{
			std::vector<std::uint8_t> chunk(buffer.data(), buffer.data() + batchBytes);
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_pendingReadBytes += chunk.size();
				m_pendingReads.push_back(std::move(chunk));
			}
			m_condition.notify_all();
			notifyActivity();
		}
		if (exhausted)
			return RDSKcpChannelResult::NoDataKcpChannelResult;
	}
}

void RDSKcpUdpSession::RDSKcpUdpSessionData::setState(
	RDSKcpUdpSessionState stateValue,
	int errorCode)
{
	m_lastError.store(errorCode);
	m_state.store(stateValue);
	m_condition.notify_all();
	notifyActivity();
}

bool RDSKcpUdpSession::RDSKcpUdpSessionData::offerExpired() const
{
	return static_cast<std::int64_t>(MonotonicMilliseconds64()) >= m_leaseDeadlineMs.load();
}

std::int64_t RDSKcpUdpSession::RDSKcpUdpSessionData::estimatedRelayNowUnixLocked(
	std::int64_t nowMs) const
{
	const std::int64_t elapsedMs = nowMs - m_serverTimeBaseSteadyMs;
	return m_serverTimeBaseUnix + (elapsedMs / 1000LL);
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::renewLease(const std::vector<std::uint8_t> &payload)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (payload.size() != 32 || !std::equal(payload.begin(), payload.begin() + 16, m_offer.routeId.begin()))
		return ERROR_INVALID_DATA;
	std::uint64_t generation = 0;
	std::uint64_t expiresAt = 0;
	for (std::size_t index = 0; index < 8; ++index)
	{
		generation = (generation << 8U) | payload[16U + index];
		expiresAt = (expiresAt << 8U) | payload[24U + index];
	}
	const std::int64_t nowMs = static_cast<std::int64_t>(MonotonicMilliseconds64());
	const std::int64_t relayNow = estimatedRelayNowUnixLocked(nowMs);
	if (generation != m_offer.generation
		|| expiresAt > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())
		|| static_cast<std::int64_t>(expiresAt) <= relayNow)
	{
		return ERROR_INVALID_DATA;
	}
	if (state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState || offerExpired())
		return ERROR_INVALID_STATE;
	const std::int64_t remainingSeconds = static_cast<std::int64_t>(expiresAt) - relayNow;
	const std::int64_t newDeadlineMs = nowMs + remainingSeconds * 1000LL;
	if (newDeadlineMs > m_leaseDeadlineMs.load())
		m_leaseDeadlineMs.store(newDeadlineMs);
	return ERROR_SUCCESS;
}

RDSKcpUdpSession::RDSKcpUdpSession(
	const RDSKcpUdpSessionConfiguration &configuration)
	: m_data(std::make_unique<RDSKcpUdpSessionData>(configuration))
{
}

RDSKcpUdpSession::~RDSKcpUdpSession() = default;

int RDSKcpUdpSession::start(const RDSDataOffer &offer)
{
	return m_data->start(offer);
}

int RDSKcpUdpSession::start(
	const RDSDataOffer &offer,
	RDSAeadKeyMaterial &&keyMaterial)
{
	return m_data->start(offer, std::move(keyMaterial));
}

void RDSKcpUdpSession::stop()
{
	m_data->stop();
}

RDSKcpUdpSessionState RDSKcpUdpSession::state() const
{
	return m_data->state();
}

int RDSKcpUdpSession::lastError() const
{
	return m_data->lastError();
}

int RDSKcpUdpSession::renewLease(const std::vector<std::uint8_t> &payload)
{
	return m_data->renewLease(payload);
}

int RDSKcpUdpSession::write(const std::uint8_t *data, std::size_t length)
{
	return m_data->write(data, length);
}

int RDSKcpUdpSession::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead,
	std::uint32_t timeoutMilliseconds)
{
	return m_data->read(buffer, capacity, bytesRead, timeoutMilliseconds);
}

std::size_t RDSKcpUdpSession::pendingWriteBytes() const
{
	return m_data->pendingWriteBytes();
}

std::size_t RDSKcpUdpSession::pendingReadBytes() const
{
	return m_data->pendingReadBytes();
}

void RDSKcpUdpSession::setActivityCallback(std::function<void()> callback)
{
	m_data->setActivityCallback(std::move(callback));
}

void RDSKcpUdpSession::setTargetUnsentQueueMilliseconds(std::uint64_t milliseconds)
{
	m_data->setTargetUnsentQueueMilliseconds(milliseconds);
}

RDSKcpUdpSessionMetrics RDSKcpUdpSession::metrics() const
{
	return m_data->metrics();
}

RDSConnectionCounters RDSKcpUdpSession::connectionCounters() const
{
	RDSConnectionCounters counters;
	const auto values = metrics();
	if (values.state != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
		return counters;
	counters.transport = RDSConnectionTransport::KcpConnectionTransport;
	counters.rttMilliseconds = values.kcp.smoothedRttMilliseconds > 0 ? values.kcp.smoothedRttMilliseconds : -1;
	const std::uint64_t sendQueueMs = values.estimatedSendQueueMilliseconds();
	counters.sendQueueMilliseconds = static_cast<int>((std::min<std::uint64_t>)(sendQueueMs, 60000ULL));
	counters.pendingReceiveBytes = values.pendingReadBytes;
	counters.kcpReceiveQueueBytes = static_cast<std::size_t>((std::max)(0, values.kcp.receiveQueueSegments))
		* KCP_SEGMENT_PAYLOAD_MSS;
	counters.hasByteCounters = true;
	counters.uploadBytes = values.sentBytes;
	counters.downloadBytes = values.receivedBytes;
	counters.lossNumerator = values.kcp.missingDatagrams;
	counters.lossDenominator = values.kcp.settledDatagrams;
	return counters;
}

} // namespace remote
