/*
 * File: rdp_transport_stream.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement the Relay-backed Windows RDP transport stream.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_transport_stream.h"

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "remote/relay_protocol.h"
#include "remote/kcp_udp_session.h"

namespace
{
constexpr long MAXIMUM_BUFFER_BYTES = 1024 * 1024;
constexpr std::size_t MAXIMUM_QUEUED_BYTES = 2 * 1024 * 1024;
constexpr std::size_t MAXIMUM_QUEUED_REQUESTS = 32;
// Direct COM RDP sharing (Win10/11) can split one full-screen bitmap/AVC frame into 40-100+
// small WriteBuffer calls; under multi-viewer load or high-loss KCP backpressure, keep
// outbound write headroom bounded yet large enough to avoid spurious ERROR_BUFFER_OVERFLOW
// drops while capture pacing drains pendingWriteBytes().
constexpr std::size_t MAXIMUM_QUEUED_WRITE_BYTES = 8 * 1024 * 1024;
constexpr std::size_t MAXIMUM_QUEUED_WRITE_REQUESTS = 256;
constexpr std::size_t KCP_WRITE_CHUNK_BYTES = 16 * 1024;
constexpr auto KCP_RETRY_INTERVAL = std::chrono::milliseconds(1);
constexpr auto KCP_WRITE_TIMEOUT = std::chrono::seconds(60);
constexpr auto KCP_READ_POLL_INTERVAL = std::chrono::milliseconds(2);
constexpr long MAXIMUM_DIRECT_TPKT_PREFIX_SCAN = 64;

bool IsTpktPacket(const BYTE *storage, long start, long payloadSize)
{
	if (storage == nullptr || start < 0 || payloadSize < 4)
		return false;
	const long encodedSize = (static_cast<long>(storage[start + 2]) << 8)
		| static_cast<long>(storage[start + 3]);
	return storage[start] == 3 && storage[start + 1] == 0
		&& encodedSize == payloadSize;
}

class RDSRdpTransportBuffer final
	: public Microsoft::WRL::RuntimeClass<
		Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
		IRDPSRAPITransportStreamBuffer>
{
public:
	explicit RDSRdpTransportBuffer(long maximumPayload);
	virtual ~RDSRdpTransportBuffer() override;

	virtual HRESULT STDMETHODCALLTYPE get_Storage(BYTE **storage) override;
	virtual HRESULT STDMETHODCALLTYPE get_StorageSize(long *maximumStorage) override;
	virtual HRESULT STDMETHODCALLTYPE get_PayloadSize(long *payloadSize) override;
	virtual HRESULT STDMETHODCALLTYPE put_PayloadSize(long payloadSize) override;
	virtual HRESULT STDMETHODCALLTYPE get_PayloadOffset(long *payloadOffset) override;
	virtual HRESULT STDMETHODCALLTYPE put_PayloadOffset(long payloadOffset) override;
	virtual HRESULT STDMETHODCALLTYPE get_Flags(long *flags) override;
	virtual HRESULT STDMETHODCALLTYPE put_Flags(long flags) override;
	virtual HRESULT STDMETHODCALLTYPE get_Context(IUnknown **context) override;
	virtual HRESULT STDMETHODCALLTYPE put_Context(IUnknown *context) override;

private:
	bool isValidPayload(long offset, long size) const;

	mutable std::mutex m_mutex;
	std::vector<BYTE> m_storage;
	long m_payloadSize;
	long m_payloadOffset;
	long m_flags;
	Microsoft::WRL::ComPtr<IUnknown> m_context;
};

RDSRdpTransportBuffer::RDSRdpTransportBuffer(long maximumPayload)
	: m_mutex()
	, m_storage(static_cast<std::size_t>(maximumPayload), 0)
	, m_payloadSize(0)
	, m_payloadOffset(0)
	, m_flags(0)
	, m_context()
{
}

RDSRdpTransportBuffer::~RDSRdpTransportBuffer() = default;

HRESULT RDSRdpTransportBuffer::get_Storage(BYTE **storage)
{
	if (storage == nullptr)
		return E_POINTER;
	*storage = m_storage.data();
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::get_StorageSize(long *maximumStorage)
{
	if (maximumStorage == nullptr)
		return E_POINTER;
	*maximumStorage = static_cast<long>(m_storage.size());
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::get_PayloadSize(long *payloadSize)
{
	if (payloadSize == nullptr)
		return E_POINTER;
	std::lock_guard<std::mutex> lock(m_mutex);
	*payloadSize = m_payloadSize;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::put_PayloadSize(long payloadSize)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (!isValidPayload(m_payloadOffset, payloadSize))
		return E_INVALIDARG;
	m_payloadSize = payloadSize;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::get_PayloadOffset(long *payloadOffset)
{
	if (payloadOffset == nullptr)
		return E_POINTER;
	std::lock_guard<std::mutex> lock(m_mutex);
	*payloadOffset = m_payloadOffset;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::put_PayloadOffset(long payloadOffset)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (!isValidPayload(payloadOffset, m_payloadSize))
		return E_INVALIDARG;
	m_payloadOffset = payloadOffset;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::get_Flags(long *flags)
{
	if (flags == nullptr)
		return E_POINTER;
	std::lock_guard<std::mutex> lock(m_mutex);
	*flags = m_flags;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::put_Flags(long flags)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_flags = flags;
	return S_OK;
}

HRESULT RDSRdpTransportBuffer::get_Context(IUnknown **context)
{
	if (context == nullptr)
		return E_POINTER;
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_context.CopyTo(context);
}

HRESULT RDSRdpTransportBuffer::put_Context(IUnknown *context)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_context = context;
	return S_OK;
}

bool RDSRdpTransportBuffer::isValidPayload(long offset, long size) const
{
	if (offset < 0 || size < 0)
		return false;
	const std::size_t payloadEnd = static_cast<std::size_t>(offset)
		+ static_cast<std::size_t>(size);
	return payloadEnd <= m_storage.size();
}

HRESULT ReadBufferView(
	IRDPSRAPITransportStreamBuffer *buffer,
	BYTE **storage,
	long *storageSize,
	long *payloadOffset,
	long *payloadSize)
{
	if (buffer == nullptr || storage == nullptr || storageSize == nullptr
		|| payloadOffset == nullptr || payloadSize == nullptr)
		return E_POINTER;

	HRESULT result = buffer->get_Storage(storage);
	if (SUCCEEDED(result))
		result = buffer->get_StorageSize(storageSize);
	if (SUCCEEDED(result))
		result = buffer->get_PayloadOffset(payloadOffset);
	if (SUCCEEDED(result))
		result = buffer->get_PayloadSize(payloadSize);
	if (FAILED(result))
		return result;
	if (*storage == nullptr || *storageSize < 0 || *payloadOffset < 0 || *payloadSize < 0)
		return E_INVALIDARG;
	if (*payloadOffset > *storageSize || *payloadSize > *storageSize - *payloadOffset)
		return E_INVALIDARG;
	return S_OK;
}
}

namespace remote
{
RDSRdpTransportStream::RDSRdpTransportStream(
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId)
	: m_mutex()
	, m_workAvailable()
	, m_connection(connection)
	, m_kcpSession(nullptr)
	, m_sessionId(sessionId)
	, m_callbacks()
	, m_incomingData()
	, m_incomingDataOffset(0)
	, m_incomingDataBytes(0)
	, m_pendingReads()
	, m_readyReads()
	, m_pendingWrites()
	, m_pendingWriteBytes(0)
	, m_worker()
	, m_open(false)
	, m_acceptingData(true)
	, m_shutdown(false)
	, m_pendingCloseResult(S_OK)
	, m_bytesSent(0)
	, m_bytesReceived(0)
	, m_kcpActivityEpoch(0)
{
	if (m_connection != nullptr)
		m_connection->setDataObserver(m_sessionId, this);
}

RDSRdpTransportStream::RDSRdpTransportStream(RDSKcpUdpSession *kcpSession)
	: m_mutex()
	, m_workAvailable()
	, m_connection(nullptr)
	, m_kcpSession(kcpSession)
	, m_sessionId()
	, m_callbacks()
	, m_incomingData()
	, m_incomingDataOffset(0)
	, m_incomingDataBytes(0)
	, m_pendingReads()
	, m_readyReads()
	, m_pendingWrites()
	, m_pendingWriteBytes(0)
	, m_worker()
	, m_open(false)
	, m_acceptingData(true)
	, m_shutdown(false)
	, m_pendingCloseResult(S_OK)
	, m_bytesSent(0)
	, m_bytesReceived(0)
	, m_kcpActivityEpoch(0)
{
	if (m_kcpSession != nullptr)
	{
		m_kcpSession->setActivityCallback(
			[this]()
			{
				{
					std::lock_guard<std::mutex> lock(m_mutex);
					m_kcpActivityEpoch.fetch_add(1, std::memory_order_release);
				}
				m_workAvailable.notify_one();
			});
	}
}

RDSRdpTransportStream::~RDSRdpTransportStream()
{
	shutdown();
}

void RDSRdpTransportStream::shutdown()
{
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamEvents> releasedCallbacks;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_shutdown = true;
		m_open = false;
		m_acceptingData = false;
		m_pendingCloseResult = S_OK;
		releasedCallbacks = std::move(m_callbacks);
		clearBuffersLocked();
	}
	releasedCallbacks.Reset();
	m_workAvailable.notify_all();
	if (m_worker.joinable())
		m_worker.join();
	detachConnection();
	detachKcpSession();
}

HRESULT RDSRdpTransportStream::AllocBuffer(
	long maximumPayload,
	IRDPSRAPITransportStreamBuffer **buffer)
{
	if (buffer == nullptr)
		return E_POINTER;
	*buffer = nullptr;
	if (maximumPayload <= 0 || maximumPayload > MAXIMUM_BUFFER_BYTES)
		return E_INVALIDARG;

	Microsoft::WRL::ComPtr<RDSRdpTransportBuffer> transportBuffer =
		Microsoft::WRL::Make<RDSRdpTransportBuffer>(maximumPayload);
	if (!transportBuffer)
		return E_OUTOFMEMORY;
	return transportBuffer.CopyTo(buffer);
}

HRESULT RDSRdpTransportStream::FreeBuffer(IRDPSRAPITransportStreamBuffer *buffer)
{
	if (buffer == nullptr)
		return E_POINTER;
	// The RDP stack owns the COM reference and releases it after returning the buffer.
	return S_OK;
}

HRESULT RDSRdpTransportStream::WriteBuffer(IRDPSRAPITransportStreamBuffer *buffer)
{
	BYTE *storage = nullptr;
	long storageSize = 0;
	long payloadOffset = 0;
	long payloadSize = 0;
	HRESULT result = ReadBufferView(
		buffer,
		&storage,
		&storageSize,
		&payloadOffset,
		&payloadSize);
	if (FAILED(result))
		return result;
	if (payloadSize == 0 || payloadSize > MAXIMUM_BUFFER_BYTES)
		return E_INVALIDARG;

	RDSWriteRequest request;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_open || (m_connection == nullptr && m_kcpSession == nullptr)
			|| !m_callbacks)
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		request.buffer = buffer;
		request.callbacks = m_callbacks;
		request.connection = m_connection;
		request.kcpSession = m_kcpSession;
		request.streamGeneration = m_streamGeneration;
	}
	try
	{
		long bufferFlags = 0;
		const bool exactOffset = SUCCEEDED(buffer->get_Flags(&bufferFlags))
			&& bufferFlags == RDS_TRANSPORT_BUFFER_FLAG_EXACT_OFFSET;
		long payloadStart = payloadOffset;
		if (!exactOffset)
		{
			result = resolvePayloadStart(
				storage,
				storageSize,
				payloadOffset,
				payloadSize,
				&payloadStart);
			if (FAILED(result))
				return result;
		}
		request.data.assign(
			storage + payloadStart,
			storage + payloadStart + payloadSize);
	}
	catch (const std::bad_alloc &)
	{
		return E_OUTOFMEMORY;
	}

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_open || request.streamGeneration != m_streamGeneration)
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		if (m_pendingWrites.size() >= MAXIMUM_QUEUED_WRITE_REQUESTS
			|| request.data.size() > MAXIMUM_QUEUED_WRITE_BYTES - m_pendingWriteBytes)
		{
			return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		}
		m_pendingWriteBytes += request.data.size();
		m_pendingWrites.push_back(std::move(request));
	}
	m_workAvailable.notify_one();
	return S_OK;
}

HRESULT RDSRdpTransportStream::ReadBuffer(IRDPSRAPITransportStreamBuffer *buffer)
{
	if (buffer == nullptr)
		return E_POINTER;

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_open || !m_callbacks)
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
		if (m_pendingReads.size() + m_readyReads.size() >= MAXIMUM_QUEUED_REQUESTS)
			return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
		m_pendingReads.emplace_back(buffer);
		scheduleReadLocked();
	}
	m_workAvailable.notify_one();
	return S_OK;
}

HRESULT RDSRdpTransportStream::Open(IRDPSRAPITransportStreamEvents *callbacks)
{
	if (callbacks == nullptr)
		return E_POINTER;
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_shutdown || FAILED(m_pendingCloseResult))
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_open)
		return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
	if (!m_worker.joinable())
	{
		try
		{
			m_worker = std::thread(&RDSRdpTransportStream::runWorker, this);
		}
		catch (const std::system_error &)
		{
			return E_OUTOFMEMORY;
		}
	}
	m_callbacks = callbacks;
	++m_streamGeneration;
	m_open = true;
	m_acceptingData = true;
	return S_OK;
}

HRESULT RDSRdpTransportStream::Close()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_open = false;
	m_acceptingData = false;
	m_pendingCloseResult = S_OK;
	m_callbacks.Reset();
	clearBuffersLocked();
	m_workAvailable.notify_all();
	return S_OK;
}

void RDSRdpTransportStream::onRelayData(const std::vector<std::uint8_t> &data)
{
	queueIncomingData(data);
}

void RDSRdpTransportStream::queueIncomingData(std::vector<std::uint8_t> data)
{
	if (data.empty())
		return;

	bool overflow = false;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_acceptingData)
			return;
		overflow = data.size() > MAXIMUM_QUEUED_BYTES - m_incomingDataBytes;
		if (!overflow)
		{
			const std::size_t length = data.size();
			m_incomingData.push_back(std::move(data));
			m_incomingDataBytes += length;
			scheduleReadLocked();
		}
	}
	if (overflow)
		closeWithResult(HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW));
	m_workAvailable.notify_one();
}

std::uint64_t RDSRdpTransportStream::bytesSent() const
{
	return m_bytesSent.load();
}

std::uint64_t RDSRdpTransportStream::bytesReceived() const
{
	return m_bytesReceived.load();
}

std::size_t RDSRdpTransportStream::pendingWriteBytes() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_pendingWriteBytes;
}

void RDSRdpTransportStream::abort(HRESULT result)
{
	closeWithResult(FAILED(result) ? result : E_ABORT);
}

void RDSRdpTransportStream::detachConnection()
{
	RDSRelayConnection *connection = nullptr;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		connection = m_connection;
		m_connection = nullptr;
	}
	if (connection != nullptr)
		connection->clearDataObserver(m_sessionId, this);
}

void RDSRdpTransportStream::detachKcpSession()
{
	RDSKcpUdpSession *kcpSession = nullptr;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		kcpSession = m_kcpSession;
		m_kcpSession = nullptr;
	}
	if (kcpSession != nullptr)
		kcpSession->setActivityCallback(nullptr);
}

HRESULT RDSRdpTransportStream::completeRead(
	IRDPSRAPITransportStreamBuffer *buffer,
	IRDPSRAPITransportStreamEvents *callbacks)
{
	if (buffer == nullptr || callbacks == nullptr)
		return E_POINTER;

	BYTE *storage = nullptr;
	long storageSize = 0;
	long payloadOffset = 0;
	long payloadSize = 0;
	HRESULT result = ReadBufferView(
		buffer,
		&storage,
		&storageSize,
		&payloadOffset,
		&payloadSize);
	if (FAILED(result))
		return result;
	if (storageSize == 0)
		return E_INVALIDARG;

	std::size_t copied = 0;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_open || m_incomingData.empty())
			return S_FALSE;
		const std::size_t capacity = static_cast<std::size_t>(storageSize);
		while (copied < capacity && !m_incomingData.empty())
		{
			const std::vector<std::uint8_t> &front = m_incomingData.front();
			const std::size_t available = front.size() - m_incomingDataOffset;
			const std::size_t length = (std::min)(available, capacity - copied);
			std::copy_n(front.data() + m_incomingDataOffset, length, storage + copied);
			copied += length;
			m_incomingDataOffset += length;
			if (m_incomingDataOffset == front.size())
			{
				m_incomingData.pop_front();
				m_incomingDataOffset = 0;
			}
		}
		m_incomingDataBytes -= copied;
	}

	result = buffer->put_PayloadOffset(0);
	if (SUCCEEDED(result))
		result = buffer->put_PayloadSize(static_cast<long>(copied));
	if (FAILED(result))
		return result;
	m_bytesReceived.fetch_add(static_cast<std::uint64_t>(copied));
	callbacks->OnReadCompleted(buffer);
	return S_OK;
}

HRESULT RDSRdpTransportStream::resolvePayloadStart(
	const BYTE *storage,
	long storageSize,
	long payloadOffset,
	long payloadSize,
	long *payloadStart)
{
	if (storage == nullptr || payloadStart == nullptr)
		return E_POINTER;
	if (storageSize < 0 || payloadOffset < 0 || payloadSize < 0)
		return E_INVALIDARG;
	if (payloadOffset > storageSize || payloadSize > storageSize - payloadOffset)
		return E_INVALIDARG;

	if (payloadOffset > 0 || IsTpktPacket(storage, payloadOffset, payloadSize))
	{
		*payloadStart = payloadOffset;
		return S_OK;
	}

	// Only accommodate Direct COM buffers with a small zero-filled leading header
	// when PayloadOffset was left at 0; never scan past non-zero bytes into stale
	// memory left behind by previous writes.
	const long maxCandidate = (std::min)(
		storageSize - payloadSize,
		MAXIMUM_DIRECT_TPKT_PREFIX_SCAN);
	for (long candidate = 1; candidate <= maxCandidate; ++candidate)
	{
		if (storage[candidate - 1] != 0)
			break;
		if (IsTpktPacket(storage, candidate, payloadSize))
		{
			*payloadStart = candidate;
			return S_OK;
		}
	}

	*payloadStart = payloadOffset;
	return S_OK;
}

void RDSRdpTransportStream::runWorker()
{
	// Match loopback_bridge and kcp_udp_session priority so host video decoders cannot starve RDP<->KCP I/O.
	(void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	RDSWriteRequest deferredWrite;
	auto nextWriteAttempt = std::chrono::steady_clock::time_point::min();
	auto writeDeadline = std::chrono::steady_clock::time_point::min();
	std::uint64_t deferredWriteActivityEpoch = 0;
	bool preferWrite = false;
	while (true)
	{
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> readBuffer;
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamEvents> readCallbacks;
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamEvents> closeCallbacks;
		HRESULT closeResult = S_OK;
		RDSWriteRequest writeRequest;
		bool hasWriteRequest = false;
		RDSKcpUdpSession *readSession = nullptr;
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> readHintBuffer;
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			const auto kcpReadReady = [this]()
			{
				if (!m_open || m_kcpSession == nullptr || m_pendingReads.empty()
					|| !m_incomingData.empty())
				{
					return false;
				}
				const RDSKcpUdpSessionState state = m_kcpSession->state();
				return m_kcpSession->pendingReadBytes() != 0
					|| state == RDSKcpUdpSessionState::FailedKcpUdpSessionState
					|| state == RDSKcpUdpSessionState::StoppedKcpUdpSessionState;
			};
			const auto writeReady = [&]()
			{
				if (deferredWrite.buffer)
				{
					return !m_open || deferredWrite.streamGeneration != m_streamGeneration
						|| m_kcpActivityEpoch.load(std::memory_order_acquire) != deferredWriteActivityEpoch
						|| std::chrono::steady_clock::now() >= nextWriteAttempt;
				}
				return !m_pendingWrites.empty();
			};
			const auto workReady = [&]()
			{
				return m_shutdown || FAILED(m_pendingCloseResult)
					|| !m_readyReads.empty() || writeReady() || kcpReadReady();
			};
			if (m_kcpSession != nullptr)
			{
				auto pollAt = std::chrono::steady_clock::now() + KCP_READ_POLL_INTERVAL;
				if (deferredWrite.buffer)
					pollAt = (std::min)(pollAt, nextWriteAttempt);
				m_workAvailable.wait_until(lock, pollAt, workReady);
			}
			else
			{
				m_workAvailable.wait(lock, workReady);
			}
			if (FAILED(m_pendingCloseResult))
			{
				deferredWrite = RDSWriteRequest{};
				closeResult = m_pendingCloseResult;
				m_pendingCloseResult = S_OK;
				closeCallbacks = std::move(m_callbacks);
			}
			else if (m_shutdown)
				return;
			else if (!m_open || (deferredWrite.buffer && deferredWrite.streamGeneration != m_streamGeneration))
				deferredWrite = RDSWriteRequest{};
			else if (writeReady() && (preferWrite || (m_readyReads.empty() && !kcpReadReady())))
			{
				if (deferredWrite.buffer)
				{
					writeRequest = std::move(deferredWrite);
				}
				else
				{
					writeRequest = std::move(m_pendingWrites.front());
					m_pendingWrites.pop_front();
					writeDeadline = std::chrono::steady_clock::now() + KCP_WRITE_TIMEOUT;
				}
				hasWriteRequest = true;
				preferWrite = false;
			}
			else if (!m_readyReads.empty() && m_callbacks)
			{
				readBuffer = m_readyReads.front();
				m_readyReads.pop_front();
				readCallbacks = m_callbacks;
				preferWrite = true;
			}
			else if (kcpReadReady())
			{
				readSession = m_kcpSession;
				if (!m_pendingReads.empty())
					readHintBuffer = m_pendingReads.front();
			}
		}

		if (closeCallbacks)
		{
			closeCallbacks->OnStreamClosed(closeResult);
			continue;
		}
		if (readBuffer && readCallbacks)
		{
			const HRESULT result = completeRead(readBuffer.Get(), readCallbacks.Get());
			if (FAILED(result))
				closeWithResult(result);
			std::lock_guard<std::mutex> lock(m_mutex);
			scheduleReadLocked();
			continue;
		}
		if (readSession != nullptr)
		{
			std::array<std::uint8_t, RELAY_DEFAULT_MAXIMUM_PAYLOAD> data{};
			std::size_t readCapacity = data.size();
			long hintSize = 0;
			if (readHintBuffer && SUCCEEDED(readHintBuffer->get_StorageSize(&hintSize)) && hintSize > 0)
				readCapacity = (std::min)(readCapacity, static_cast<std::size_t>(hintSize));
			std::size_t bytesRead = 0;
			const int readResult = readSession->read(
				data.data(),
				readCapacity,
				&bytesRead,
				0);
			if (readResult == ERROR_SUCCESS && bytesRead != 0)
			{
				queueIncomingData(std::vector<std::uint8_t>(
					data.begin(),
					data.begin() + bytesRead));
			}
			else if (readResult != WSAEWOULDBLOCK
				&& readResult != WSAETIMEDOUT)
			{
				closeWithResult(HRESULT_FROM_WIN32(readResult));
			}
			continue;
		}
		if (!hasWriteRequest
			|| (writeRequest.connection == nullptr
				&& writeRequest.kcpSession == nullptr))
			continue;

		std::size_t sent = 0;
		HRESULT result = S_OK;
		if (writeRequest.kcpSession != nullptr)
		{
			const std::uint64_t activityBeforeWrite = m_kcpActivityEpoch.load(std::memory_order_acquire);
			const std::size_t chunkSize = (std::min)(
				KCP_WRITE_CHUNK_BYTES, writeRequest.data.size() - writeRequest.acceptedBytes);
			// Recheck backpressure between chunks even when RDP submits one large graphics update.
			const int sendResult = writeRequest.kcpSession->write(
				writeRequest.data.data() + writeRequest.acceptedBytes, chunkSize);
			if (sendResult == WSAEWOULDBLOCK || sendResult == WSAENOTCONN)
			{
				const auto now = std::chrono::steady_clock::now();
				if (now < writeDeadline)
				{
					// Preserve the oldest write until it is accepted, but keep serving inbound buffers.
					deferredWrite = std::move(writeRequest);
					deferredWriteActivityEpoch = activityBeforeWrite;
					nextWriteAttempt = (std::min)(now + KCP_RETRY_INTERVAL, writeDeadline);
					continue;
				}
				result = HRESULT_FROM_WIN32(WSAETIMEDOUT);
			}
			else if (sendResult != ERROR_SUCCESS)
				result = HRESULT_FROM_WIN32(sendResult);
			else
			{
				writeRequest.acceptedBytes += chunkSize;
				if (writeRequest.acceptedBytes < writeRequest.data.size())
				{
					const auto now = std::chrono::steady_clock::now();
					deferredWrite = std::move(writeRequest);
					deferredWriteActivityEpoch = activityBeforeWrite;
					nextWriteAttempt = now;
					writeDeadline = now + KCP_WRITE_TIMEOUT;
					continue;
				}
			}
		}
		while (writeRequest.connection != nullptr
			&& sent < writeRequest.data.size())
		{
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				if (!m_open)
					break;
			}
			const std::size_t chunkSize = (std::min<std::size_t>)(
				writeRequest.data.size() - sent,
				RELAY_DEFAULT_MAXIMUM_PAYLOAD);
			const std::vector<std::uint8_t> chunk(
				writeRequest.data.begin() + sent,
				writeRequest.data.begin() + sent + chunkSize);
			const int sendResult = writeRequest.connection->sendTunnelData(
				m_sessionId,
				chunk);
			if (sendResult != ERROR_SUCCESS)
			{
				result = HRESULT_FROM_WIN32(sendResult);
				break;
			}
			sent += chunkSize;
		}
		if (FAILED(result))
		{
			closeWithResult(result);
			continue;
		}

		bool notifyCompletion = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_open && writeRequest.streamGeneration == m_streamGeneration)
			{
				m_pendingWriteBytes -= writeRequest.data.size();
				notifyCompletion = true;
			}
		}
		if (notifyCompletion && writeRequest.callbacks)
		{
			m_bytesSent.fetch_add(
				static_cast<std::uint64_t>(writeRequest.data.size()));
			writeRequest.callbacks->OnWriteCompleted(writeRequest.buffer.Get());
		}
	}
}

void RDSRdpTransportStream::scheduleReadLocked()
{
	if (!m_open || !m_callbacks || m_incomingData.empty()
		|| m_pendingReads.empty() || !m_readyReads.empty())
		return;
	m_readyReads.push_back(m_pendingReads.front());
	m_pendingReads.pop_front();
}

void RDSRdpTransportStream::clearBuffersLocked()
{
	m_pendingReads.clear();
	m_readyReads.clear();
	m_pendingWrites.clear();
	m_pendingWriteBytes = 0;
	m_incomingData.clear();
	m_incomingDataOffset = 0;
	m_incomingDataBytes = 0;
}

void RDSRdpTransportStream::closeWithResult(HRESULT result)
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_acceptingData)
			return;
		m_open = false;
		m_acceptingData = false;
		if (m_callbacks)
			m_pendingCloseResult = result;
		clearBuffersLocked();
	}
	m_workAvailable.notify_all();
}
}
