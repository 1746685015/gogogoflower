/*
 * File: rdp_transport_stream_tests.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify the RDP transport stream buffer and callback contract.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <vector>

#include "remote/rdp_transport_stream.h"

namespace
{
class RDSStreamEvents final
	: public Microsoft::WRL::RuntimeClass<
		Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
		IRDPSRAPITransportStreamEvents>
{
public:
	RDSStreamEvents();
	virtual ~RDSStreamEvents() override;

	virtual void STDMETHODCALLTYPE OnWriteCompleted(
		IRDPSRAPITransportStreamBuffer *buffer) override;
	virtual void STDMETHODCALLTYPE OnReadCompleted(
		IRDPSRAPITransportStreamBuffer *buffer) override;
	virtual void STDMETHODCALLTYPE OnStreamClosed(HRESULT result) override;

	std::vector<std::uint8_t> receivedData() const;
	int readCount() const;
	int closeCount() const;
	bool waitForRead(int count, std::chrono::milliseconds timeout);
	bool waitForClose(std::chrono::milliseconds timeout);
	bool callbacksOnSameThread() const;

private:
	mutable std::mutex m_mutex;
	std::condition_variable m_stateChanged;
	std::vector<std::uint8_t> m_receivedData;
	int m_readCount;
	int m_closeCount;
	DWORD m_readThreadId;
	DWORD m_closeThreadId;
};

RDSStreamEvents::RDSStreamEvents()
	: m_mutex()
	, m_stateChanged()
	, m_receivedData()
	, m_readCount(0)
	, m_closeCount(0)
	, m_readThreadId(0)
	, m_closeThreadId(0)
{
}

RDSStreamEvents::~RDSStreamEvents() = default;

void RDSStreamEvents::OnWriteCompleted(IRDPSRAPITransportStreamBuffer *buffer)
{
	UNREFERENCED_PARAMETER(buffer);
}

void RDSStreamEvents::OnReadCompleted(IRDPSRAPITransportStreamBuffer *buffer)
{
	BYTE *storage = nullptr;
	long payloadOffset = 0;
	long payloadSize = 0;
	if (buffer == nullptr
		|| FAILED(buffer->get_Storage(&storage))
		|| FAILED(buffer->get_PayloadOffset(&payloadOffset))
		|| FAILED(buffer->get_PayloadSize(&payloadSize)))
		return;

	std::lock_guard<std::mutex> lock(m_mutex);
	m_receivedData.assign(
		storage + payloadOffset,
		storage + payloadOffset + payloadSize);
	++m_readCount;
	m_readThreadId = GetCurrentThreadId();
	m_stateChanged.notify_all();
}

void RDSStreamEvents::OnStreamClosed(HRESULT result)
{
	UNREFERENCED_PARAMETER(result);
	std::lock_guard<std::mutex> lock(m_mutex);
	++m_closeCount;
	m_closeThreadId = GetCurrentThreadId();
	m_stateChanged.notify_all();
}

std::vector<std::uint8_t> RDSStreamEvents::receivedData() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_receivedData;
}

int RDSStreamEvents::readCount() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_readCount;
}

int RDSStreamEvents::closeCount() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_closeCount;
}

bool RDSStreamEvents::waitForRead(int count, std::chrono::milliseconds timeout)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	return m_stateChanged.wait_for(lock, timeout, [this, count]() { return m_readCount >= count; });
}

bool RDSStreamEvents::waitForClose(std::chrono::milliseconds timeout)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	return m_stateChanged.wait_for(lock, timeout, [this]() { return m_closeCount > 0; });
}

bool RDSStreamEvents::callbacksOnSameThread() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_readThreadId != 0 && m_readThreadId == m_closeThreadId;
}

bool TestPendingRead()
{
	Microsoft::WRL::ComPtr<remote::RDSRdpTransportStream> stream =
		Microsoft::WRL::Make<remote::RDSRdpTransportStream>(
			nullptr,
			remote::RDSRelaySessionId());
	Microsoft::WRL::ComPtr<RDSStreamEvents> events =
		Microsoft::WRL::Make<RDSStreamEvents>();
	if (!stream || !events || FAILED(stream->Open(events.Get())))
		return false;

	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> buffer;
	if (stream->AllocBuffer(8, buffer.GetAddressOf()) != S_OK || !buffer)
		return false;
	const bool readQueued = stream->ReadBuffer(buffer.Get()) == S_OK;
	stream->onRelayData({1, 2, 3, 4});
	const bool completed = events->waitForRead(1, std::chrono::seconds(2))
		&& events->readCount() == 1
		&& events->receivedData() == std::vector<std::uint8_t>({1, 2, 3, 4})
		&& stream->bytesReceived() == 4;
	stream->FreeBuffer(buffer.Get());
	stream->Close();
	return readQueued && completed && events->closeCount() == 0;
}

bool TestBufferedRead()
{
	Microsoft::WRL::ComPtr<remote::RDSRdpTransportStream> stream =
		Microsoft::WRL::Make<remote::RDSRdpTransportStream>(
			nullptr,
			remote::RDSRelaySessionId());
	Microsoft::WRL::ComPtr<RDSStreamEvents> events =
		Microsoft::WRL::Make<RDSStreamEvents>();
	if (!stream || !events || FAILED(stream->Open(events.Get())))
		return false;

	stream->onRelayData({1, 2});
	stream->onRelayData({3, 4, 5, 6});
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> buffer;
	if (FAILED(stream->AllocBuffer(3, buffer.GetAddressOf())) || !buffer)
		return false;
	const bool completed = stream->ReadBuffer(buffer.Get()) == S_OK
		&& events->waitForRead(1, std::chrono::seconds(2))
		&& events->receivedData() == std::vector<std::uint8_t>({1, 2, 3})
		&& stream->ReadBuffer(buffer.Get()) == S_OK
		&& events->waitForRead(2, std::chrono::seconds(2))
		&& events->receivedData() == std::vector<std::uint8_t>({4, 5, 6})
		&& stream->bytesReceived() == 6;
	stream->FreeBuffer(buffer.Get());
	return completed;
}

bool TestValidation()
{
	Microsoft::WRL::ComPtr<remote::RDSRdpTransportStream> stream =
		Microsoft::WRL::Make<remote::RDSRdpTransportStream>(
			nullptr,
			remote::RDSRelaySessionId());
	IRDPSRAPITransportStreamBuffer *buffer = nullptr;
	return stream
		&& stream->AllocBuffer(0, &buffer) == E_INVALIDARG
		&& stream->AllocBuffer(1024 * 1024 + 1, &buffer) == E_INVALIDARG
		&& stream->AllocBuffer(8, nullptr) == E_POINTER
		&& stream->ReadBuffer(nullptr) == E_POINTER
		&& stream->Open(nullptr) == E_POINTER;
}

bool TestQueueLimits()
{
	auto stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(nullptr, remote::RDSRelaySessionId());
	auto events = Microsoft::WRL::Make<RDSStreamEvents>();
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> buffer;
	if (!stream || !events || FAILED(stream->Open(events.Get()))
		|| FAILED(stream->AllocBuffer(8, buffer.GetAddressOf())))
	{
		return false;
	}
	for (int index = 0; index < 32; ++index)
	{
		if (FAILED(stream->ReadBuffer(buffer.Get())))
			return false;
	}
	if (stream->ReadBuffer(buffer.Get()) != HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW))
		return false;
	stream->Close();
	if (FAILED(stream->Open(events.Get())))
		return false;
	stream->onRelayData(std::vector<std::uint8_t>(2 * 1024 * 1024, 42));
	stream->onRelayData({1});
	if (!events->waitForClose(std::chrono::seconds(2)) || events->closeCount() != 1
		|| stream->ReadBuffer(buffer.Get()) != HRESULT_FROM_WIN32(ERROR_INVALID_STATE))
	{
		return false;
	}
	// Closed streams discard late relay data and can be explicitly opened with fresh queues.
	stream->onRelayData({2});
	if (FAILED(stream->Open(events.Get())) || FAILED(stream->ReadBuffer(buffer.Get())))
		return false;
	stream->onRelayData({3});
	const bool completed = events->waitForRead(1, std::chrono::seconds(2))
		&& events->receivedData() == std::vector<std::uint8_t>({3}) && events->closeCount() == 1
		&& events->callbacksOnSameThread();
	stream->shutdown();
	return completed && stream->Open(events.Get()) == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
}

bool TestAbortThenShutdownDoesNotFireLateClose()
{
	auto stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(nullptr, remote::RDSRelaySessionId());
	auto events = Microsoft::WRL::Make<RDSStreamEvents>();
	if (!stream || !events || FAILED(stream->Open(events.Get())))
		return false;
	stream->abort(HRESULT_FROM_WIN32(ERROR_CONNECTION_ABORTED));
	stream->shutdown();
	return stream->Open(events.Get()) == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
}
}

int main()
{
	if (!TestPendingRead())
	{
		std::cerr << "Pending RDP transport read test failed.\n";
		return 1;
	}
	if (!TestBufferedRead())
	{
		std::cerr << "Buffered RDP transport read test failed.\n";
		return 2;
	}
	if (!TestValidation())
	{
		std::cerr << "RDP transport validation test failed.\n";
		return 3;
	}
	if (!TestQueueLimits())
	{
		std::cerr << "RDP transport queue limit test failed.\n";
		return 4;
	}
	if (!TestAbortThenShutdownDoesNotFireLateClose())
	{
		std::cerr << "RDP transport abort+shutdown test failed.\n";
		return 5;
	}
	std::cout << "RDP transport stream tests passed.\n";
	return 0;
}
