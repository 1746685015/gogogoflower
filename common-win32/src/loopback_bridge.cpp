/*
 * File: loopback_bridge.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Pump a single process-owned loopback connection with bounded asynchronous buffers.
 * SPDX-License-Identifier: MIT
 */

#include "remote/loopback_bridge.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
constexpr long BRIDGE_BUFFER_BYTES = 64 * 1024;

struct RDSBridgeSignals
{
	std::mutex mutex;
	bool readCompleted = false;
	bool writeCompleted = true;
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
	virtual void STDMETHODCALLTYPE OnWriteCompleted(IRDPSRAPITransportStreamBuffer *) override
	{
		std::lock_guard<std::mutex> lock(m_signals->mutex);
		m_signals->writeCompleted = true;
	}
	virtual void STDMETHODCALLTYPE OnReadCompleted(IRDPSRAPITransportStreamBuffer *) override
	{
		std::lock_guard<std::mutex> lock(m_signals->mutex);
		m_signals->readCompleted = true;
	}
	virtual void STDMETHODCALLTYPE OnStreamClosed(HRESULT reason) override
	{
		m_signals->result.store(FAILED(reason) ? reason : HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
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
	HRESULT pump();

	Microsoft::WRL::ComPtr<IRDPSRAPITransportStream> m_stream;
	std::shared_ptr<RDSBridgeSignals> m_signals;
	Microsoft::WRL::ComPtr<RDSBridgeEvents> m_events;
	std::thread m_worker;
	std::atomic<bool> m_stopping;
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
	m_signals = std::make_shared<RDSBridgeSignals>();
	WSADATA data = {};
	const int startup = WSAStartup(MAKEWORD(2, 2), &data);
	if (startup != 0)
		return HRESULT_FROM_WIN32(startup);
	m_winsock = true;
	SOCKET socketValue = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (socketValue == INVALID_SOCKET)
		return HRESULT_FROM_WIN32(WSAGetLastError());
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
	if (m_worker.joinable())
		m_worker.join();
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

HRESULT RDSLoopbackBridge::RDSLoopbackBridgeData::pump()
{
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> readBuffer;
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> writeBuffer;
	HRESULT result = m_stream->AllocBuffer(BRIDGE_BUFFER_BYTES, readBuffer.GetAddressOf());
	if (SUCCEEDED(result))
		result = m_stream->AllocBuffer(BRIDGE_BUFFER_BYTES, writeBuffer.GetAddressOf());
	if (FAILED(result))
		return result;
	BYTE *readStorage = nullptr;
	BYTE *writeStorage = nullptr;
	readBuffer->get_Storage(&readStorage);
	writeBuffer->get_Storage(&writeStorage);
	if (readStorage == nullptr || writeStorage == nullptr)
		return E_POINTER;
	result = m_stream->ReadBuffer(readBuffer.Get());
	if (FAILED(result))
		return result;
	long sent = 0;
	while (!m_stopping.load() && SUCCEEDED(m_signals->result.load()))
	{
		bool madeProgress = false;
		bool readCompleted = false;
		bool writeCompleted = false;
		{
			std::lock_guard<std::mutex> lock(m_signals->mutex);
			readCompleted = m_signals->readCompleted;
			writeCompleted = m_signals->writeCompleted;
		}
		if (readCompleted)
		{
			long length = 0;
			long offset = 0;
			readBuffer->get_PayloadSize(&length);
			readBuffer->get_PayloadOffset(&offset);
			if (offset < 0 || length <= 0 || offset > BRIDGE_BUFFER_BYTES - length)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			const int count = send(m_peer, reinterpret_cast<const char *>(readStorage + offset + sent), length - sent, 0);
			if (count > 0)
			{
				madeProgress = true;
				sent += count;
				if (sent == length)
				{
					sent = 0;
					{
						std::lock_guard<std::mutex> lock(m_signals->mutex);
						m_signals->readCompleted = false;
					}
					readBuffer->put_PayloadSize(0);
					result = m_stream->ReadBuffer(readBuffer.Get());
					if (FAILED(result))
						return result;
				}
			}
			else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK)
			{
				return HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
			}
		}
		if (writeCompleted)
		{
			const int count = recv(m_peer, reinterpret_cast<char *>(writeStorage), BRIDGE_BUFFER_BYTES, 0);
			if (count > 0)
			{
				madeProgress = true;
				writeBuffer->put_PayloadOffset(0);
				writeBuffer->put_PayloadSize(count);
				{
					std::lock_guard<std::mutex> lock(m_signals->mutex);
					m_signals->writeCompleted = false;
				}
				result = m_stream->WriteBuffer(writeBuffer.Get());
				if (FAILED(result))
					return result;
			}
			else if (count == 0 || WSAGetLastError() != WSAEWOULDBLOCK)
			{
				return HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED);
			}
		}
		if (!madeProgress)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return m_signals->result.load();
}

void RDSLoopbackBridge::RDSLoopbackBridgeData::run(bool listener, SOCKADDR_IN address)
{
	HRESULT result = listener ? acceptPeer() : connectPeer(address);
	if (SUCCEEDED(result) && !m_stopping.load())
	{
		const BOOL noDelay = TRUE;
		if (setsockopt(m_peer, IPPROTO_TCP, TCP_NODELAY,
			reinterpret_cast<const char *>(&noDelay), sizeof(noDelay)) == SOCKET_ERROR)
			result = HRESULT_FROM_WIN32(WSAGetLastError());
		else
			result = pump();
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
}
