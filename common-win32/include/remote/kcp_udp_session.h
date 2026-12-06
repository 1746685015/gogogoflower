/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Expose a bounded Win32 UDP/KCP session for a single Relay offer.
 */

#ifndef REMOTE_KCP_UDP_SESSION_H_
#define REMOTE_KCP_UDP_SESSION_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "remote/aead_codec.h"
#include "remote/connection_counters.h"
#include "remote/data_offer.h"
#include "remote/kcp_adapter.h"

namespace remote
{

enum class RDSKcpUdpSessionState
{
	StoppedKcpUdpSessionState = 0,
	StartingKcpUdpSessionState,
	BindingKcpUdpSessionState,
	ActiveKcpUdpSessionState,
	FailedKcpUdpSessionState
};

struct RDSKcpUdpSessionConfiguration
{
	RDSKcpUdpSessionConfiguration();

	std::size_t maximumPendingWriteBytes;
	std::size_t maximumPendingReadBytes;
	std::uint32_t helloIntervalMilliseconds;
	std::uint32_t pollIntervalMilliseconds;
	std::uint32_t bindingTimeoutMilliseconds;
	std::uint32_t acknowledgementTimeoutMilliseconds;
	std::uint32_t keepaliveIntervalMilliseconds;
	std::uint32_t keyUpdateIntervalMilliseconds;
	std::uint64_t keyUpdateByteLimit;
};

struct RDSKcpUdpSessionMetrics
{
	RDSKcpUdpSessionMetrics();
	std::uint64_t estimatedSendQueueMilliseconds() const;

	RDSKcpUdpSessionState state;
	int lastError;
	std::uint64_t elapsedMilliseconds;
	std::uint64_t sentDatagrams;
	std::uint64_t receivedDatagrams;
	std::uint64_t rejectedDatagrams;
	std::uint64_t sentBytes;
	std::uint64_t receivedBytes;
	std::size_t pendingWriteBytes;
	std::size_t pendingReadBytes;
	RDSKcpMetrics kcp;
};

class RDSKcpUdpSession final
{
public:
	explicit RDSKcpUdpSession(
		const RDSKcpUdpSessionConfiguration &configuration =
			RDSKcpUdpSessionConfiguration());
	~RDSKcpUdpSession();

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
	RDSConnectionCounters connectionCounters() const;

private:
	class RDSKcpUdpSessionData;

	RDSKcpUdpSession(const RDSKcpUdpSession &) = delete;
	RDSKcpUdpSession &operator=(const RDSKcpUdpSession &) = delete;

	std::unique_ptr<RDSKcpUdpSessionData> m_data;
};

} // namespace remote

#endif // REMOTE_KCP_UDP_SESSION_H_
