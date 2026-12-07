/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Expose a single-owner KCP byte-stream adapter without leaking the
 *          third-party KCP API into application or UI code.
 */

#ifndef REMOTE_KCP_ADAPTER_H_
#define REMOTE_KCP_ADAPTER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "remote/udp_envelope.h"

namespace remote
{

constexpr std::size_t KCP_AEAD_TAG_SIZE = 16;
constexpr std::size_t KCP_MAXIMUM_DATAGRAM_SIZE =
	UDP_ENVELOPE_MAXIMUM_PAYLOAD_SIZE - KCP_AEAD_TAG_SIZE;

struct RDSKcpConfiguration
{
	RDSKcpConfiguration();

	std::size_t maximumWriteSize;
	std::size_t maximumOutputDatagrams;
	std::size_t maximumOutputBytes;
	int maximumPendingSegments;
	int mtu;
	int sendWindow;
	int receiveWindow;
	int updateIntervalMilliseconds;
	int fastResend;
	bool noDelay;
	bool disableCongestionControl;
	std::uint32_t keyUpdateIntervalMilliseconds;
	std::uint64_t keyUpdateByteLimit;
};

struct RDSKcpMetrics
{
	RDSKcpMetrics();

	std::uint64_t acknowledgedSegments;
	std::uint64_t selectiveAcknowledgedSegments = 0;
	std::uint64_t settledDatagrams = 0;
	std::uint64_t missingDatagrams = 0;
	std::uint32_t timeoutRetransmissions;
	std::uint32_t congestionWindow;
	std::uint32_t remoteWindow;
	int smoothedRttMilliseconds;
	int retransmissionTimeoutMilliseconds;
	int pendingSendSegments;
	int queuedSendSegments;
	int receiveQueueSegments = 0;
	std::uint64_t estimatedBandwidthBytesPerSecond = 0;
	std::uint16_t transmitKeyEpoch;
	std::uint16_t receiveKeyEpoch;
};

enum class RDSKcpAdapterResult
{
	SuccessKcpAdapterResult = 0,
	NoDataKcpAdapterResult,
	InvalidArgumentKcpAdapterResult,
	NotReadyKcpAdapterResult,
	WrongThreadKcpAdapterResult,
	SendQueueFullKcpAdapterResult,
	OutputQueueFullKcpAdapterResult,
	ProtocolErrorKcpAdapterResult
};

class RDSKcpAdapter final
{
public:
	RDSKcpAdapter(
		std::uint32_t conversationId,
		const RDSKcpConfiguration &configuration = RDSKcpConfiguration());
	~RDSKcpAdapter();

	bool isReady() const;
	std::uint32_t conversationId() const;

	RDSKcpAdapterResult write(const std::uint8_t *data, std::size_t length);
	RDSKcpAdapterResult read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead);
	RDSKcpAdapterResult inputDatagram(
		const std::uint8_t *data,
		std::size_t length,
		std::optional<std::uint32_t> arrivalMilliseconds = std::nullopt);
	RDSKcpAdapterResult update(std::uint32_t currentMilliseconds);
	RDSKcpAdapterResult flush(std::uint32_t currentMilliseconds);
	std::uint32_t nextUpdateTime(std::uint32_t currentMilliseconds) const;
	bool shouldFlushNow(std::uint32_t currentMilliseconds) const;
	void setAdvertisedReceiveWindowLimit(std::optional<std::uint32_t> maximumFreeSegments);

	bool takeOutputDatagram(std::vector<std::uint8_t> *datagram);
	std::size_t pendingOutputDatagramCount() const;
	std::size_t pendingOutputByteCount() const;
	int pendingSendSegmentCount() const;
	RDSKcpMetrics metrics() const;

private:
	class RDSKcpAdapterData;

	RDSKcpAdapter(const RDSKcpAdapter &) = delete;
	RDSKcpAdapter &operator=(const RDSKcpAdapter &) = delete;

	std::unique_ptr<RDSKcpAdapterData> m_data;
};

} // namespace remote

#endif // REMOTE_KCP_ADAPTER_H_
