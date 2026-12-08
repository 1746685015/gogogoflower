/*
 * File: rdp_transport_stream.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Adapt Relay tunnel frames to the Windows RDP transport stream API.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RDP_TRANSPORT_STREAM_H_
#define REMOTE_RDP_TRANSPORT_STREAM_H_

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "remote/relay_connection.h"

namespace remote
{
class RDSKcpUdpSession;

constexpr long RDS_TRANSPORT_BUFFER_FLAG_EXACT_OFFSET = 0x45584143L;

class RDSRdpTransportStream final
	: public Microsoft::WRL::RuntimeClass<
		Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
		IRDPSRAPITransportStream>
	, public IRDSRelayDataObserver
{
public:
	RDSRdpTransportStream(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId);
	explicit RDSRdpTransportStream(RDSKcpUdpSession *kcpSession);
	virtual ~RDSRdpTransportStream() override;

	virtual HRESULT STDMETHODCALLTYPE AllocBuffer(
		long maximumPayload,
		IRDPSRAPITransportStreamBuffer **buffer) override;
	virtual HRESULT STDMETHODCALLTYPE FreeBuffer(
		IRDPSRAPITransportStreamBuffer *buffer) override;
	virtual HRESULT STDMETHODCALLTYPE WriteBuffer(
		IRDPSRAPITransportStreamBuffer *buffer) override;
	virtual HRESULT STDMETHODCALLTYPE ReadBuffer(
		IRDPSRAPITransportStreamBuffer *buffer) override;
	virtual HRESULT STDMETHODCALLTYPE Open(
		IRDPSRAPITransportStreamEvents *callbacks) override;
	virtual HRESULT STDMETHODCALLTYPE Close() override;

	virtual void onRelayData(const std::vector<std::uint8_t> &data) override;
	std::uint64_t bytesSent() const;
	std::uint64_t bytesReceived() const;
	std::size_t pendingWriteBytes() const;
	void abort(HRESULT result);
	void shutdown();
	void detachConnection();
	void detachKcpSession();

private:
	struct RDSWriteRequest
	{
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> buffer;
		Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamEvents> callbacks;
		RDSRelayConnection *connection = nullptr;
		RDSKcpUdpSession *kcpSession = nullptr;
		std::uint64_t streamGeneration = 0;
		std::size_t acceptedBytes = 0;
		std::vector<std::uint8_t> data;
	};

	RDSRdpTransportStream(const RDSRdpTransportStream &) = delete;
	RDSRdpTransportStream &operator=(const RDSRdpTransportStream &) = delete;

	HRESULT completeRead(
		IRDPSRAPITransportStreamBuffer *buffer,
		IRDPSRAPITransportStreamEvents *callbacks);
	HRESULT resolvePayloadStart(
		const BYTE *storage,
		long storageSize,
		long payloadOffset,
		long payloadSize,
		long *payloadStart);
	void runWorker();
	void queueIncomingData(std::vector<std::uint8_t> data);
	void clearBuffersLocked();
	void scheduleReadLocked();
	void closeWithResult(HRESULT result);

	mutable std::mutex m_mutex;
	std::condition_variable m_workAvailable;
	RDSRelayConnection *m_connection;
	RDSKcpUdpSession *m_kcpSession;
	RDSRelaySessionId m_sessionId;
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamEvents> m_callbacks;
	std::deque<std::vector<std::uint8_t>> m_incomingData;
	std::size_t m_incomingDataOffset;
	std::size_t m_incomingDataBytes;
	std::deque<Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer>> m_pendingReads;
	std::deque<Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer>> m_readyReads;
	std::deque<RDSWriteRequest> m_pendingWrites;
	std::size_t m_pendingWriteBytes;
	std::uint64_t m_streamGeneration = 0;
	std::thread m_worker;
	bool m_open;
	bool m_acceptingData;
	bool m_shutdown;
	HRESULT m_pendingCloseResult;
	std::atomic<std::uint64_t> m_bytesSent;
	std::atomic<std::uint64_t> m_bytesReceived;
	std::atomic<std::uint64_t> m_kcpActivityEpoch;
};
}

#endif // REMOTE_RDP_TRANSPORT_STREAM_H_
