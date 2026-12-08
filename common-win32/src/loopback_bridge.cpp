/*
 * File: loopback_bridge.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Pump a single process-owned loopback connection with bounded asynchronous buffers.
 * SPDX-License-Identifier: MIT
 */

#include "remote/loopback_bridge.h"
#include "remote/rdp_transport_stream.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
#ifndef SIO_TCP_SET_ACK_FREQUENCY
#define SIO_TCP_SET_ACK_FREQUENCY _WSAIOW(IOC_VENDOR, 23)
#endif

constexpr long SERVER_BRIDGE_BUFFER_BYTES = 32 * 1024;
constexpr long CLIENT_BRIDGE_BUFFER_BYTES = 32 * 1024;
constexpr std::size_t SERVER_WRITE_PIPELINE_DEPTH = 2;
constexpr std::size_t CLIENT_BRIDGE_PIPELINE_DEPTH = 4;
constexpr int SERVER_BRIDGE_SOCKET_BUFFER_BYTES = 32 * 1024;
constexpr int CLIENT_BRIDGE_SOCKET_BUFFER_BYTES = 128 * 1024;
constexpr DWORD BRIDGE_WAIT_FALLBACK_MS = 4;

class RDSWsaEventGuard final
{
public:
	explicit RDSWsaEventGuard(WSAEVENT handle)
		: m_handle(handle)
	{
	}
	~RDSWsaEventGuard()
	{
		if (m_handle != WSA_INVALID_EVENT)
			WSACloseEvent(m_handle);
	}
	WSAEVENT get() const { return m_handle; }

private:
	RDSWsaEventGuard(const RDSWsaEventGuard &) = delete;
	RDSWsaEventGuard &operator=(const RDSWsaEventGuard &) = delete;

	WSAEVENT m_handle;
};

struct RDSBridgeSignals
{
	RDSBridgeSignals()
		: wakeEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr))
	{
	}
	~RDSBridgeSignals()
	{
		if (wakeEvent != nullptr)
			CloseHandle(wakeEvent);
	}
	void signalWake() const
	{
		if (wakeEvent != nullptr)
			SetEvent(wakeEvent);
	}

	std::mutex mutex;
	std::deque<IRDPSRAPITransportStreamBuffer *> completedReads;
	std::deque<IRDPSRAPITransportStreamBuffer *> freeWrites;
	HANDLE wakeEvent = nullptr;
	std::atomic<HRESULT> result{S_OK};
};

class RDSBridgeEvents final
	: public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
		IRDPSRAPITransportStreamEvents>
{
public:
	explicit RDSBridgeEvents(const std::shared_ptr<RDSBridgeSignals> &signals)
		: m_signals(signals)
	{
	}
	virtual ~RDSBridgeEvents() override = default;
	virtual void STDMETHODCALLTYPE OnWriteCompleted(IRDPSRAPITransportStreamBuffer *buffer) override
	{
		if (buffer != nullptr)
		{
			std::lock_guard<std::mutex> lock(m_signals->mutex);
			m_signals->freeWrites.push_back(buffer);
		}
		m_signals->signalWake();
	}
	virtual void STDMETHODCALLTYPE OnReadCompleted(IRDPSRAPITransportStreamBuffer *buffer) override
	{
		if (buffer != nullptr)
		{
			std::lock_guard<std::mutex> lock(m_signals->mutex);
			m_signals->completedReads.push_back(buffer);
		}
		m_signals->signalWake();
	}
	virtual void STDMETHODCALLTYPE OnStreamClosed(HRESULT reason) override
	{
		m_signals->result.store(FAILED(reason) ? reason : HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
		m_signals->signalWake();
	}

private:
	std::shared_ptr<RDSBridgeSignals> m_signals;
};

bool OwnedTcpPort(USHORT port, USHORT remotePort, DWORD localAddress)
{
	DWORD size = 0;
	if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != ERROR_INSUFFICIENT_BUFFER
		|| size == 0 || size > 16U * 1024U * 1024U)
	{
		return false;
	}
	std::vector<std::uint8_t> storage(size);
	if (GetExtendedTcpTable(storage.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR)
		return false;
	const auto *table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID *>(storage.data());
	for (DWORD index = 0; index < table->dwNumEntries; ++index)
	{
		const auto &entry = table->table[index];
		const bool addressMatches = entry.dwLocalAddr == localAddress
			|| (remotePort == 0 && entry.dwLocalAddr == INADDR_ANY);
		const bool peerMatches = remotePort == 0 ? entry.dwState == MIB_TCP_STATE_LISTEN
			: entry.dwRemotePort == remotePort && entry.dwRemoteAddr == htonl(INADDR_LOOPBACK);
		if (entry.dwLocalPort == port && addressMatches && peerMatches && entry.dwOwningPid == GetCurrentProcessId())
		{
			return true;
		}
	}
	return false;
}

HRESULT NonblockingSocket(SOCKET socketValue)
{
	u_long enabled = 1;
	return ioctlsocket(socketValue, FIONBIO, &enabled) == 0 ? S_OK : HRESULT_FROM_WIN32(WSAGetLastError());
}
}

namespace remote
{
class RDSLoopbackBridge::RDSLoopbackBridgeData
{
public:
	RDSLoopbackBridgeData();
	~RDSLoopbackBridgeData();
	HRESULT start(IRDPSRAPITransportStream *stream, const std::wstring &address, std::uint16_t port, bool listener);
	void stop();
	void run(bool listener, SOCKADDR_IN address);
	HRESULT acceptPeer();
	HRESULT connectPeer(const SOCKADDR_IN &address);
	HRESULT pump(bool listener);
	void recordSendBlocked()
	{
		const std::uint64_t rawNow = GetTickCount64();
		const std::uint64_t nowMs = rawNow == 0ULL ? 1ULL : rawNow;
		const std::uint64_t since = m_sendBlockedSinceMs.load(std::memory_order_relaxed);
		if (since == 0ULL)
		{
			m_sendBlockedSinceMs.store(nowMs, std::memory_order_release);
			return;
		}
		if (nowMs > since)
			updatePeakSendBlock(nowMs - since);
	}
	void clearSendBlocked()
	{
		if (m_sendBlockedSinceMs.load(std::memory_order_relaxed) == 0ULL)
			return;
		const std::uint64_t since = m_sendBlockedSinceMs.exchange(0ULL, std::memory_order_acq_rel);
		if (since != 0ULL)
		{
			const std::uint64_t nowMs = GetTickCount64();
			if (nowMs > since)
				updatePeakSendBlock(nowMs - since);
		}
	}
	void updatePeakSendBlock(std::uint64_t durationMs)
	{
		std::uint64_t peak = m_peakSendBlockMs.load(std::memory_order_relaxed);
		while (durationMs > peak
			&& !m_peakSendBlockMs.compare_exchange_weak(peak, durationMs, std::memory_order_relaxed))
		{
		}
	}
	void recordWriteStalled()
	{
		const std::uint64_t rawNow = GetTickCount64();
		const std::uint64_t nowMs = rawNow == 0ULL ? 1ULL : rawNow;
		if (m_writeStalledSinceMs.load(std::memory_order_relaxed) == 0ULL)
			m_writeStalledSinceMs.store(nowMs, std::memory_order_release);
	}
	void clearWriteStalled()
	{
		if (m_writeStalledSinceMs.load(std::memory_order_relaxed) != 0ULL)
			m_writeStalledSinceMs.store(0ULL, std::memory_order_release);
	}

	Microsoft::WRL::ComPtr<IRDPSRAPITransportStream> m_stream;
	std::shared_ptr<RDSBridgeSignals> m_signals;
	Microsoft::WRL::ComPtr<RDSBridgeEvents> m_events;
	std::thread m_worker;
	std::atomic<bool> m_stopping;
	std::atomic<std::uint64_t> m_sendBlockedSinceMs{0};
	std::atomic<std::uint64_t> m_peakSendBlockMs{0};
	std::atomic<std::uint64_t> m_writeStalledSinceMs{0};
	SOCKET m_listener;
	SOCKET m_peer;
	std::uint16_t m_port;
	bool m_winsock;
};

RDSLoopbackBridge::RDSLoopbackBridgeData::RDSLoopbackBridgeData()
	: m_stream()
	, m_signals(std::make_shared<RDSBridgeSignals>())
	, m_events()
	, m_worker()
	, m_stopping(false)
	, m_listener(INVALID_SOCKET)
	, m_peer(INVALID_SOCKET)
	, m_port(0)
	, m_winsock(false)
{
}

RDSLoopbackBridge::RDSLoopbackBridgeData::~RDSLoopbackBridgeData()
{
	stop();
}

HRESULT RDSLoopbackBridge::RDSLoopbackBridgeData::start(
	IRDPSRAPITransportStream *stream,
	const std::wstring &host,
	std::uint16_t port,
	bool listener)
{
	if (stream == nullptr || (!listener && port == 0) || m_worker.joinable())
		return E_INVALIDARG;
	m_sendBlockedSinceMs.store(0ULL, std::memory_order_release);
	m_peakSendBlockMs.store(0ULL, std::memory_order_release);
	m_writeStalledSinceMs.store(0ULL, std::memory_order_release);
	m_signals = std::make_shared<RDSBridgeSignals>();
	WSADATA data = {};
	const int startup = WSAStartup(MAKEWORD(2, 2), &data);
	if (startup != 0)
		return HRESULT_FROM_WIN32(startup);
	m_winsock = true;
	SOCKET socketValue = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (socketValue == INVALID_SOCKET)
		return HRESULT_FROM_WIN32(WSAGetLastError());
	// Server side (!listener, connecting to host RDPSession) keeps tight 8 KB TCP buffers
	// for immediate backpressure back into rdpencom; Client side (listener, feeding
	// RDPSRAPIViewer) uses 32 KB so inbound RDP frames drain out of KCP cleanly without bloat.
	const int initialSocketBufferBytes = listener
		? CLIENT_BRIDGE_SOCKET_BUFFER_BYTES : SERVER_BRIDGE_SOCKET_BUFFER_BYTES;
	(void)setsockopt(socketValue, SOL_SOCKET, SO_SNDBUF,
		reinterpret_cast<const char *>(&initialSocketBufferBytes), sizeof(initialSocketBufferBytes));
	(void)setsockopt(socketValue, SOL_SOCKET, SO_RCVBUF,
		reinterpret_cast<const char *>(&initialSocketBufferBytes), sizeof(initialSocketBufferBytes));
	m_listener = socketValue;
	SOCKADDR_IN address = {};
	address.sin_family = AF_INET;
	if (InetPtonW(AF_INET, host.c_str(), &address.sin_addr) != 1)
		return E_INVALIDARG;
	address.sin_port = htons(port);
	if (listener)
	{
		const BOOL exclusive = TRUE;
		if (setsockopt(socketValue, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
			reinterpret_cast<const char *>(&exclusive), sizeof(exclusive)) != 0
			|| bind(socketValue, reinterpret_cast<const SOCKADDR *>(&address), sizeof(address)) != 0
			|| ::listen(socketValue, 1) != 0)
		{
			return HRESULT_FROM_WIN32(WSAGetLastError());
		}
		int size = sizeof(address);
		if (getsockname(socketValue, reinterpret_cast<SOCKADDR *>(&address), &size) != 0)
			return HRESULT_FROM_WIN32(WSAGetLastError());
		m_port = ntohs(address.sin_port);
	}
	else
	{
		if (!OwnedTcpPort(address.sin_port, 0, address.sin_addr.s_addr))
			return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
		m_peer = socketValue;
		m_listener = INVALID_SOCKET;
		m_port = port;
	}
	HRESULT result = NonblockingSocket(socketValue);
	if (FAILED(result))
		return result;
	m_stream = stream;
	m_events = Microsoft::WRL::Make<RDSBridgeEvents>(m_signals);
	if (!m_events)
		return E_OUTOFMEMORY;
	result = m_stream->Open(m_events.Get());
	if (FAILED(result))
		return result;
	m_stopping.store(false);
	try
	{
		m_worker = std::thread(&RDSLoopbackBridgeData::run, this, listener, address);
	}
	catch (const std::system_error &)
	{
		return E_OUTOFMEMORY;
	}
	return S_OK;
}

void RDSLoopbackBridge::RDSLoopbackBridgeData::stop()
{
	m_stopping.store(true);
	if (m_signals)
		m_signals->signalWake();
	if (m_worker.joinable())
		m_worker.join();
	m_sendBlockedSinceMs.store(0ULL, std::memory_order_release);
	m_writeStalledSinceMs.store(0ULL, std::memory_order_release);
	if (m_stream)
		m_stream->Close();
	m_stream.Reset();
	m_events.Reset();
	if (m_listener != INVALID_SOCKET)
		closesocket(m_listener);
	if (m_peer != INVALID_SOCKET)
		closesocket(m_peer);
	m_listener = INVALID_SOCKET;
	m_peer = INVALID_SOCKET;
	m_port = 0;
	if (m_winsock)
		WSACleanup();
	m_winsock = false;
}

HRESULT RDSLoopbackBridge::RDSLoopbackBridgeData::acceptPeer()
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	unsigned int rejected = 0;
	while (!m_stopping.load() && std::chrono::steady_clock::now() < deadline)
	{
		SOCKADDR_IN source = {};
		int size = sizeof(source);
		const SOCKET candidate = accept(m_listener, reinterpret_cast<SOCKADDR *>(&source), &size);
		if (candidate != INVALID_SOCKET)
		{
			if (source.sin_addr.s_addr == htonl(INADDR_LOOPBACK)
				&& OwnedTcpPort(source.sin_port, htons(m_port), source.sin_addr.s_addr))
			{
				m_peer = candidate;
				closesocket(m_listener);
				m_listener = INVALID_SOCKET;
				return NonblockingSocket(candidate);
			}
			closesocket(candidate);
			if (++rejected >= 16)
				return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
		}
		else if (WSAGetLastError() != WSAEWOULDBLOCK)
		{
			return HRESULT_FROM_WIN32(WSAGetLastError());
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

HRESULT RDSLoopbackBridge::RDSLoopbackBridgeData::connectPeer(const SOCKADDR_IN &address)
{
	if (!OwnedTcpPort(address.sin_port, 0, address.sin_addr.s_addr))
		return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
	if (::connect(m_peer, reinterpret_cast<const SOCKADDR *>(&address), sizeof(address)) != 0
		&& WSAGetLastError() != WSAEWOULDBLOCK)
	{
		return HRESULT_FROM_WIN32(WSAGetLastError());
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!m_stopping.load() && std::chrono::steady_clock::now() < deadline)
	{
		fd_set writable;
		fd_set errors;
		FD_ZERO(&writable);
		FD_ZERO(&errors);
		FD_SET(m_peer, &writable);
		FD_SET(m_peer, &errors);
		timeval timeout = {};
		const int selected = select(0, nullptr, &writable, &errors, &timeout);
		if (selected == SOCKET_ERROR)
			return HRESULT_FROM_WIN32(WSAGetLastError());
		if (selected > 0)
		{
			int error = 0;
			int size = sizeof(error);
			if (getsockopt(m_peer, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size) != 0)
				return HRESULT_FROM_WIN32(WSAGetLastError());
			if (error != 0)
				return HRESULT_FROM_WIN32(error);
			return OwnedTcpPort(address.sin_port, 0, address.sin_addr.s_addr)
				? S_OK : HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return HRESULT_FROM_WIN32(m_stopping.load() ? ERROR_OPERATION_ABORTED : ERROR_TIMEOUT);
}

HRESULT RDSLoopbackBridge::RDSLoopbackBridgeData::pump(bool listener)
{
	const long bufferBytes = listener ? CLIENT_BRIDGE_BUFFER_BYTES : SERVER_BRIDGE_BUFFER_BYTES;
	const std::size_t readDepth = CLIENT_BRIDGE_PIPELINE_DEPTH;
	const std::size_t writeDepth = listener ? CLIENT_BRIDGE_PIPELINE_DEPTH : SERVER_WRITE_PIPELINE_DEPTH;
	std::vector<Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer>> readBuffers(readDepth);
	std::vector<Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer>> writeBuffers(writeDepth);
	for (std::size_t index = 0; index < readDepth; ++index)
	{
		const HRESULT result = m_stream->AllocBuffer(bufferBytes, readBuffers[index].GetAddressOf());
		if (FAILED(result))
			return result;
		BYTE *readStorage = nullptr;
		readBuffers[index]->get_Storage(&readStorage);
		if (readStorage == nullptr)
			return E_POINTER;
	}
	for (std::size_t index = 0; index < writeDepth; ++index)
	{
		const HRESULT result = m_stream->AllocBuffer(bufferBytes, writeBuffers[index].GetAddressOf());
		if (FAILED(result))
			return result;
		BYTE *writeStorage = nullptr;
		writeBuffers[index]->get_Storage(&writeStorage);
		if (writeStorage == nullptr)
			return E_POINTER;
	}
	{
		std::lock_guard<std::mutex> lock(m_signals->mutex);
		m_signals->completedReads.clear();
		m_signals->freeWrites.clear();
		for (auto &buffer : writeBuffers)
			m_signals->freeWrites.push_back(buffer.Get());
	}
	for (auto &buffer : readBuffers)
	{
		const HRESULT result = m_stream->ReadBuffer(buffer.Get());
		if (FAILED(result))
			return result;
	}
	RDSWsaEventGuard socketEvent(WSACreateEvent());
	if (socketEvent.get() == WSA_INVALID_EVENT)
		return HRESULT_FROM_WIN32(WSAGetLastError());
	if (WSAEventSelect(m_peer, socketEvent.get(), FD_READ | FD_WRITE | FD_CLOSE) == SOCKET_ERROR)
		return HRESULT_FROM_WIN32(WSAGetLastError());

	IRDPSRAPITransportStreamBuffer *activeRead = nullptr;
	long sent = 0;
	while (!m_stopping.load() && SUCCEEDED(m_signals->result.load()))
	{
		bool madeProgress = false;
		bool socketWriteBlocked = false;
		bool socketReadBlocked = false;

		// Interleave one step per direction per loop so small mouse/keyboard writes
		// are never starved behind a burst of inbound desktop frames.
		if (activeRead == nullptr)
		{
			std::lock_guard<std::mutex> lock(m_signals->mutex);
			if (!m_signals->completedReads.empty())
			{
				activeRead = m_signals->completedReads.front();
				m_signals->completedReads.pop_front();
				sent = 0;
			}
		}
		if (activeRead != nullptr)
		{
			BYTE *readStorage = nullptr;
			long length = 0;
			long offset = 0;
			activeRead->get_Storage(&readStorage);
			activeRead->get_PayloadSize(&length);
			activeRead->get_PayloadOffset(&offset);
			if (readStorage == nullptr || offset < 0 || length <= 0 || offset > bufferBytes - length)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			const int count = send(
				m_peer,
				reinterpret_cast<const char *>(readStorage + offset + sent),
				length - sent,
				0);
			if (count > 0)
			{
				clearSendBlocked();
				madeProgress = true;
				sent += count;
				if (sent == length)
				{
					IRDPSRAPITransportStreamBuffer *completed = activeRead;
					activeRead = nullptr;
					sent = 0;
					completed->put_PayloadSize(0);
					const HRESULT result = m_stream->ReadBuffer(completed);
					if (FAILED(result))
						return result;
				}
			}
			else if (count == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
			{
				recordSendBlocked();
				socketWriteBlocked = true;
			}
			else
			{
				return HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
			}
		}

		IRDPSRAPITransportStreamBuffer *writeBuffer = nullptr;
		{
			std::lock_guard<std::mutex> lock(m_signals->mutex);
			if (!m_signals->freeWrites.empty())
			{
				writeBuffer = m_signals->freeWrites.front();
				m_signals->freeWrites.pop_front();
			}
		}
		if (writeBuffer != nullptr)
		{
			if (!listener)
				clearWriteStalled();
			BYTE *writeStorage = nullptr;
			writeBuffer->get_Storage(&writeStorage);
			if (writeStorage == nullptr)
				return E_POINTER;
			const int count = recv(m_peer, reinterpret_cast<char *>(writeStorage), bufferBytes, 0);
			if (count > 0)
			{
				madeProgress = true;
				writeBuffer->put_Flags(RDS_TRANSPORT_BUFFER_FLAG_EXACT_OFFSET);
				writeBuffer->put_PayloadOffset(0);
				writeBuffer->put_PayloadSize(count);
				const HRESULT result = m_stream->WriteBuffer(writeBuffer);
				if (FAILED(result))
					return result;
			}
			else if (count == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
			{
				{
					std::lock_guard<std::mutex> lock(m_signals->mutex);
					m_signals->freeWrites.push_front(writeBuffer);
				}
				socketReadBlocked = true;
			}
			else
			{
				return HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
			}
		}
		else if (!listener)
		{
			recordWriteStalled();
		}

		if (!madeProgress)
		{
			if (m_signals->wakeEvent != nullptr)
				ResetEvent(m_signals->wakeEvent);
			bool hasCompletedRead = false;
			bool hasFreeWrite = false;
			{
				std::lock_guard<std::mutex> lock(m_signals->mutex);
				hasCompletedRead = !m_signals->completedReads.empty();
				hasFreeWrite = !m_signals->freeWrites.empty();
			}
			if (m_stopping.load() || FAILED(m_signals->result.load())
				|| (!socketWriteBlocked && (activeRead != nullptr || hasCompletedRead))
				|| (!socketReadBlocked && hasFreeWrite))
			{
				continue;
			}
			WSAEVENT waitHandles[2] = {};
			DWORD handleCount = 0;
			const bool waitSocket = socketWriteBlocked || socketReadBlocked;
			if (waitSocket)
				waitHandles[handleCount++] = socketEvent.get();
			if (m_signals->wakeEvent != nullptr)
				waitHandles[handleCount++] = m_signals->wakeEvent;
			if (handleCount == 0)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
				continue;
			}
			const DWORD waitResult = WSAWaitForMultipleEvents(
				handleCount,
				waitHandles,
				FALSE,
				BRIDGE_WAIT_FALLBACK_MS,
				FALSE);
			if (waitResult == WSA_WAIT_FAILED)
				return HRESULT_FROM_WIN32(WSAGetLastError());
			if (waitSocket && waitResult == WSA_WAIT_EVENT_0)
			{
				WSANETWORKEVENTS networkEvents = {};
				if (WSAEnumNetworkEvents(m_peer, socketEvent.get(), &networkEvents) == SOCKET_ERROR)
					return HRESULT_FROM_WIN32(WSAGetLastError());
			}
		}
	}
	return m_signals->result.load();
}

void RDSLoopbackBridge::RDSLoopbackBridgeData::run(bool listener, SOCKADDR_IN address)
{
	// Keep the local RDP<->KCP pump thread responsive when host CPU is saturated by browser video.
	(void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	HRESULT result = listener ? acceptPeer() : connectPeer(address);
	if (SUCCEEDED(result) && !m_stopping.load())
	{
		const BOOL noDelay = TRUE;
		if (setsockopt(m_peer, IPPROTO_TCP, TCP_NODELAY,
			reinterpret_cast<const char *>(&noDelay), sizeof(noDelay)) == SOCKET_ERROR)
		{
			result = HRESULT_FROM_WIN32(WSAGetLastError());
		}
		else
		{
			const int socketBufferBytes = listener
				? CLIENT_BRIDGE_SOCKET_BUFFER_BYTES : SERVER_BRIDGE_SOCKET_BUFFER_BYTES;
			(void)setsockopt(m_peer, SOL_SOCKET, SO_SNDBUF,
				reinterpret_cast<const char *>(&socketBufferBytes), sizeof(socketBufferBytes));
			(void)setsockopt(m_peer, SOL_SOCKET, SO_RCVBUF,
				reinterpret_cast<const char *>(&socketBufferBytes), sizeof(socketBufferBytes));
			int ackFrequency = 1;
			DWORD returnedBytes = 0;
			(void)WSAIoctl(
				m_peer,
				SIO_TCP_SET_ACK_FREQUENCY,
				&ackFrequency,
				sizeof(ackFrequency),
				nullptr,
				0,
				&returnedBytes,
				nullptr,
				nullptr);
			result = pump(listener);
			clearSendBlocked();
			clearWriteStalled();
		}
	}
	if (!m_stopping.load())
		m_signals->result.store(result);
}

bool LoadRdpBackendPolicy(RDSRdpBackendPolicy *policy)
{
	if (policy == nullptr)
		return false;
	wchar_t value[16] = {};
	const DWORD length = GetEnvironmentVariableW(L"RDS_RDP_BACKEND", value, static_cast<DWORD>(std::size(value)));
	if (length >= std::size(value))
		return false;
	const std::wstring text(value);
	if (text.empty() || text == L"auto")
		*policy = RDSRdpBackendPolicy::AutomaticRdpBackendPolicy;
	else if (text == L"direct")
		*policy = RDSRdpBackendPolicy::DirectOnlyRdpBackendPolicy;
	else if (text == L"loopback")
		*policy = RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy;
	else
		return false;
	return true;
}

bool LoadLoopbackBackend(bool *loopback)
{
	RDSRdpBackendPolicy policy = RDSRdpBackendPolicy::LegacyRdpBackendPolicy;
	if (loopback == nullptr || !LoadRdpBackendPolicy(&policy))
		return false;
	*loopback = policy == RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy;
	return true;
}

RDSLoopbackBridge::RDSLoopbackBridge()
	: m_data(std::make_unique<RDSLoopbackBridgeData>())
{
}

RDSLoopbackBridge::~RDSLoopbackBridge() = default;

HRESULT RDSLoopbackBridge::listen(IRDPSRAPITransportStream *stream)
{
	const HRESULT result = m_data->start(stream, L"127.0.0.1", 0, true);
	if (FAILED(result))
		m_data->stop();
	return result;
}

HRESULT RDSLoopbackBridge::connect(IRDPSRAPITransportStream *stream, std::uint16_t port)
{
	return connect(stream, L"127.0.0.1", port);
}

HRESULT RDSLoopbackBridge::connect(
	IRDPSRAPITransportStream *stream,
	const std::wstring &address,
	std::uint16_t port)
{
	const HRESULT result = m_data->start(stream, address, port, false);
	if (FAILED(result))
		m_data->stop();
	return result;
}

void RDSLoopbackBridge::stop()
{
	m_data->stop();
}

std::uint16_t RDSLoopbackBridge::port() const
{
	return m_data->m_port;
}

HRESULT RDSLoopbackBridge::result() const
{
	return m_data->m_signals->result.load();
}

std::uint64_t RDSLoopbackBridge::currentSendBlockedMilliseconds() const
{
	const std::uint64_t since = m_data->m_sendBlockedSinceMs.load(std::memory_order_acquire);
	if (since == 0ULL)
		return 0ULL;
	const std::uint64_t nowMs = GetTickCount64();
	return nowMs > since ? (nowMs - since) : 0ULL;
}

std::uint64_t RDSLoopbackBridge::peakSendBlockedMilliseconds() const
{
	const std::uint64_t current = currentSendBlockedMilliseconds();
	const std::uint64_t peak = m_data->m_peakSendBlockMs.load(std::memory_order_relaxed);
	return current > peak ? current : peak;
}

std::uint64_t RDSLoopbackBridge::currentWriteStalledMilliseconds() const
{
	const std::uint64_t since = m_data->m_writeStalledSinceMs.load(std::memory_order_acquire);
	if (since == 0ULL)
		return 0ULL;
	const std::uint64_t nowMs = GetTickCount64();
	return nowMs > since ? (nowMs - since) : 0ULL;
}
}
