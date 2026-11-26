/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Adapt the upstream KCP control block to a bounded, single-owner
 *          byte stream and an explicit datagram output queue.
 */

#include "remote/kcp_adapter.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <thread>
#include <utility>

#include "ikcp.h"

namespace
{

// These wire-format limits are fixed by the pinned upstream KCP source.
constexpr int KCP_PROTOCOL_HEADER_SIZE = 24;
constexpr int KCP_MAXIMUM_FRAGMENTS_PER_SEND = 127;

constexpr IUINT32 KCP_INITIAL_WINDOW_SEGMENTS = 10;
constexpr IUINT32 KCP_INITIAL_SLOW_START_THRESHOLD = 32;
constexpr IINT32 KCP_MAXIMUM_ACK_ALLOWANCE_MS = 100;
constexpr IINT32 KCP_MAXIMUM_RETRANSMISSION_TIMEOUT_MS = 60000;

int InitializeDesktopWindow(ikcpcb *control)
{
	control->cwnd = (std::min)(control->snd_wnd, KCP_INITIAL_WINDOW_SEGMENTS);
	control->incr = control->cwnd * control->mss;
	control->ssthresh = (std::min)(control->snd_wnd, KCP_INITIAL_SLOW_START_THRESHOLD);
	return 0;
}

void GrowWindowOnDelivery(ikcpcb *control, IUINT32, IUINT32 deliveredBytes, IUINT32 priorInFlight)
{
	// KCP can pack many acknowledgements into one datagram. Give credit for the
	// payload delivered, including when a receiver aggregates an entire flight.
	const IUINT32 limit = (std::min)(control->snd_wnd, control->rmt_wnd);
	if (deliveredBytes == 0 || control->cwnd >= limit
		|| (control->nsnd_que == 0 && priorInFlight < control->cwnd))
	{
		return;
	}
	const std::uint64_t segmentBytes = control->mss;
	const std::uint64_t threshold = segmentBytes * (std::min)(control->ssthresh, limit);
	std::uint64_t windowBytes = (std::max)(segmentBytes * control->cwnd, std::uint64_t{control->incr});
	std::uint64_t credit = deliveredBytes;
	if (windowBytes < threshold)
	{
		const std::uint64_t growth = (std::min)(threshold - windowBytes, credit);
		windowBytes += growth;
		credit -= growth;
	}
	// Congestion avoidance grows by about one segment per acknowledged window.
	windowBytes += credit * segmentBytes / windowBytes;
	windowBytes = (std::min)(windowBytes, segmentBytes * limit);
	control->incr = static_cast<IUINT32>(windowBytes);
	control->cwnd = static_cast<IUINT32>(windowBytes / segmentBytes);
}

void AllowForAckScheduling(ikcpcb *control, IINT32)
{
	// A burst of ACKs with equal timestamps drives KCP's RTT variance almost to
	// zero. Allow for both endpoints' scheduled flushes and a delayed flight.
	// Fast retransmit can still repair a gap as soon as later packets are ACKed.
	const auto flushMargin = static_cast<IINT32>(control->interval) * 4;
	const auto margin = (std::min)(KCP_MAXIMUM_ACK_ALLOWANCE_MS, (std::max)(flushMargin, control->rx_srtt));
	const auto floor = (std::min)(std::int64_t{KCP_MAXIMUM_RETRANSMISSION_TIMEOUT_MS},
		std::int64_t{control->rx_srtt} + margin);
	control->rx_rto = (std::max)(control->rx_rto, static_cast<IINT32>(floor));
}

const IKCPOPS DESKTOP_CONGESTION_CONTROL = []()
{
	IKCPOPS operations{};
	operations.name = "desktop-byte-counting";
	operations.init = &InitializeDesktopWindow;
	operations.on_ack = &GrowWindowOnDelivery;
	operations.on_rtt = &AllowForAckScheduling;
	// The unset loss and timeout hooks use upstream KCP's multiplicative decrease.
	return operations;
}();

struct RDSKcpControlBlockDeleter
{
	void operator()(ikcpcb *controlBlock) const
	{
		if (controlBlock != nullptr)
			ikcp_release(controlBlock);
	}
};

using RDSKcpControlBlock = std::unique_ptr<ikcpcb, RDSKcpControlBlockDeleter>;

bool IsConfigurationValid(const remote::RDSKcpConfiguration &configuration)
{
	if (configuration.maximumWriteSize == 0
		|| configuration.maximumOutputDatagrams == 0
		|| configuration.maximumOutputBytes
			< static_cast<std::size_t>(configuration.mtu))
		return false;
	if (configuration.maximumPendingSegments <= 0
		|| configuration.mtu <= KCP_PROTOCOL_HEADER_SIZE
		|| configuration.mtu
			> static_cast<int>(remote::KCP_MAXIMUM_DATAGRAM_SIZE))
		return false;
	if (configuration.sendWindow <= 0
		|| configuration.receiveWindow <= 0
		|| configuration.updateIntervalMilliseconds <= 0
		|| configuration.fastResend < 0)
		return false;
	return configuration.maximumWriteSize
		<= static_cast<std::size_t>(
			(configuration.mtu - KCP_PROTOCOL_HEADER_SIZE)
			* KCP_MAXIMUM_FRAGMENTS_PER_SEND);
}

} // namespace

namespace remote
{

RDSKcpConfiguration::RDSKcpConfiguration()
	: maximumWriteSize(64U * 1024U)
	, maximumOutputDatagrams(512)
	, maximumOutputBytes(2U * 1024U * 1024U)
	, maximumPendingSegments(512)
	, mtu(static_cast<int>(KCP_MAXIMUM_DATAGRAM_SIZE))
	, sendWindow(128)
	, receiveWindow(128)
	, updateIntervalMilliseconds(10)
	, fastResend(2)
	, noDelay(true)
	, disableCongestionControl(false)
	, keyUpdateIntervalMilliseconds(30U * 60U * 1000U)
	, keyUpdateByteLimit(1024ULL * 1024ULL * 1024ULL)
{
}

RDSKcpMetrics::RDSKcpMetrics()
	: acknowledgedSegments(0)
	, timeoutRetransmissions(0)
	, congestionWindow(0)
	, remoteWindow(0)
	, smoothedRttMilliseconds(0)
	, retransmissionTimeoutMilliseconds(0)
	, pendingSendSegments(0)
	, queuedSendSegments(0)
	, transmitKeyEpoch(0)
	, receiveKeyEpoch(0)
{
}

class RDSKcpAdapter::RDSKcpAdapterData
{
public:
	RDSKcpAdapterData(
		std::uint32_t conversationId,
		const RDSKcpConfiguration &configuration);

	bool isReady() const;
	bool isOwnerThread() const;
	RDSKcpAdapterResult write(const std::uint8_t *data, std::size_t length);
	RDSKcpAdapterResult read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead);
	RDSKcpAdapterResult inputDatagram(
		const std::uint8_t *data,
		std::size_t length,
		std::optional<std::uint32_t> arrivalMilliseconds);
	RDSKcpAdapterResult update(std::uint32_t currentMilliseconds);
	std::uint32_t nextUpdateTime(std::uint32_t currentMilliseconds) const;
	bool takeOutputDatagram(std::vector<std::uint8_t> *datagram);
	std::size_t pendingOutputDatagramCount() const;
	std::size_t pendingOutputByteCount() const;
	int pendingSendSegmentCount() const;
	RDSKcpMetrics metrics() const;

	static int Output(
		const char *buffer,
		int length,
		ikcpcb *controlBlock,
		void *context);

	const std::uint32_t m_conversationId;
	const RDSKcpConfiguration m_configuration;
	const std::thread::id m_ownerThread;
	RDSKcpControlBlock m_controlBlock;
	std::deque<std::vector<std::uint8_t>> m_outputDatagrams;
	std::size_t m_outputBytes;
	bool m_outputOverflow;
	std::uint64_t m_acknowledgedSegments;
	std::vector<std::uint8_t> m_readBuffer;
	std::size_t m_readOffset;
};

RDSKcpAdapter::RDSKcpAdapterData::RDSKcpAdapterData(
	std::uint32_t conversationId,
	const RDSKcpConfiguration &configuration)
	: m_conversationId(conversationId)
	, m_configuration(configuration)
	, m_ownerThread(std::this_thread::get_id())
	, m_controlBlock(nullptr)
	, m_outputBytes(0)
	, m_outputOverflow(false)
	, m_acknowledgedSegments(0)
	, m_readOffset(0)
{
	if (conversationId == 0 || !IsConfigurationValid(configuration))
		return;

	m_controlBlock.reset(ikcp_create(conversationId, this));
	if (m_controlBlock == nullptr)
		return;

	if (ikcp_setmtu(m_controlBlock.get(), configuration.mtu) != 0
		|| ikcp_wndsize(
			m_controlBlock.get(),
			configuration.sendWindow,
			configuration.receiveWindow) != 0
		|| ikcp_nodelay(
			m_controlBlock.get(),
			configuration.noDelay ? 1 : 0,
			configuration.updateIntervalMilliseconds,
			configuration.fastResend,
			configuration.disableCongestionControl ? 1 : 0) != 0)
	{
		m_controlBlock.reset();
		return;
	}

	m_controlBlock->stream = 1;
	if (!configuration.disableCongestionControl)
		ikcp_setcc(m_controlBlock.get(), &DESKTOP_CONGESTION_CONTROL);
	ikcp_setoutput(m_controlBlock.get(), Output);
}

bool RDSKcpAdapter::RDSKcpAdapterData::isReady() const
{
	return m_controlBlock != nullptr;
}

bool RDSKcpAdapter::RDSKcpAdapterData::isOwnerThread() const
{
	return std::this_thread::get_id() == m_ownerThread;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::write(
	const std::uint8_t *data,
	std::size_t length)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if ((data == nullptr && length != 0)
		|| length > m_configuration.maximumWriteSize
		|| length > static_cast<std::size_t>(std::numeric_limits<int>::max()))
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;
	if (length == 0)
		return RDSKcpAdapterResult::SuccessKcpAdapterResult;

	const int maximumSegmentData = static_cast<int>(m_controlBlock->mss);
	const std::size_t addedSegments =
		(length + static_cast<std::size_t>(maximumSegmentData) - 1U)
		/ static_cast<std::size_t>(maximumSegmentData);
	if (static_cast<std::size_t>(ikcp_waitsnd(m_controlBlock.get()))
			+ addedSegments
		> static_cast<std::size_t>(m_configuration.maximumPendingSegments))
		return RDSKcpAdapterResult::SendQueueFullKcpAdapterResult;

	const int result = ikcp_send(
		m_controlBlock.get(),
		reinterpret_cast<const char *>(data),
		static_cast<int>(length));
	return result == static_cast<int>(length)
		? RDSKcpAdapterResult::SuccessKcpAdapterResult
		: RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	if (bytesRead != nullptr)
		*bytesRead = 0;
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if (buffer == nullptr || bytesRead == nullptr || capacity == 0)
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;

	if (m_readOffset == m_readBuffer.size())
	{
		const int nextSize = ikcp_peeksize(m_controlBlock.get());
		if (nextSize < 0)
			return RDSKcpAdapterResult::NoDataKcpAdapterResult;
		if (nextSize == 0 || nextSize > m_configuration.mtu)
			return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;

		m_readBuffer.resize(static_cast<std::size_t>(nextSize));
		const int received = ikcp_recv(
			m_controlBlock.get(),
			reinterpret_cast<char *>(m_readBuffer.data()),
			nextSize);
		if (received != nextSize)
			return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
		m_readOffset = 0;
	}

	const std::size_t available = m_readBuffer.size() - m_readOffset;
	const std::size_t copied = (std::min)(available, capacity);
	std::copy_n(m_readBuffer.data() + m_readOffset, copied, buffer);
	m_readOffset += copied;
	*bytesRead = copied;
	if (m_readOffset == m_readBuffer.size())
	{
		m_readBuffer.clear();
		m_readOffset = 0;
	}
	return RDSKcpAdapterResult::SuccessKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::inputDatagram(
	const std::uint8_t *data,
	std::size_t length,
	std::optional<std::uint32_t> arrivalMilliseconds)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if (data == nullptr || length == 0
		|| length > static_cast<std::size_t>(m_configuration.mtu)
		|| length > static_cast<std::size_t>(std::numeric_limits<long>::max()))
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;

	// Receive can wake the worker between ticks. Timestamp this ACK before
	// running its RTT estimator, without flushing a retransmission ahead of it.
	if (arrivalMilliseconds)
		m_controlBlock->current = *arrivalMilliseconds;
	const std::uint32_t oldUnacknowledgedSequence = m_controlBlock->snd_una;
	const int result = ikcp_input(
		m_controlBlock.get(),
		reinterpret_cast<const char *>(data),
		static_cast<long>(length));
	m_acknowledgedSegments += static_cast<std::uint32_t>(m_controlBlock->snd_una - oldUnacknowledgedSequence);
	return result == 0
		? RDSKcpAdapterResult::SuccessKcpAdapterResult
		: RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::update(
	std::uint32_t currentMilliseconds)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;

	m_outputOverflow = false;
	ikcp_update(m_controlBlock.get(), currentMilliseconds);
	if (m_controlBlock->state == static_cast<IUINT32>(-1))
		return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
	return m_outputOverflow
		? RDSKcpAdapterResult::OutputQueueFullKcpAdapterResult
		: RDSKcpAdapterResult::SuccessKcpAdapterResult;
}

std::uint32_t RDSKcpAdapter::RDSKcpAdapterData::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	if (!isOwnerThread() || !isReady())
		return currentMilliseconds;
	return ikcp_check(m_controlBlock.get(), currentMilliseconds);
}

bool RDSKcpAdapter::RDSKcpAdapterData::takeOutputDatagram(
	std::vector<std::uint8_t> *datagram)
{
	if (!isOwnerThread() || datagram == nullptr || m_outputDatagrams.empty())
		return false;

	*datagram = std::move(m_outputDatagrams.front());
	m_outputBytes -= datagram->size();
	m_outputDatagrams.pop_front();
	return true;
}

std::size_t RDSKcpAdapter::RDSKcpAdapterData::pendingOutputDatagramCount() const
{
	return isOwnerThread() ? m_outputDatagrams.size() : 0;
}

std::size_t RDSKcpAdapter::RDSKcpAdapterData::pendingOutputByteCount() const
{
	return isOwnerThread() ? m_outputBytes : 0;
}

int RDSKcpAdapter::RDSKcpAdapterData::pendingSendSegmentCount() const
{
	return isOwnerThread() && isReady() ? ikcp_waitsnd(m_controlBlock.get()) : 0;
}

RDSKcpMetrics RDSKcpAdapter::RDSKcpAdapterData::metrics() const
{
	RDSKcpMetrics snapshot;
	if (!isOwnerThread() || !isReady())
		return snapshot;
	snapshot.acknowledgedSegments = m_acknowledgedSegments;
	snapshot.timeoutRetransmissions = m_controlBlock->xmit;
	snapshot.congestionWindow = m_controlBlock->cwnd;
	snapshot.remoteWindow = m_controlBlock->rmt_wnd;
	snapshot.smoothedRttMilliseconds = m_controlBlock->rx_srtt;
	snapshot.retransmissionTimeoutMilliseconds = m_controlBlock->rx_rto;
	snapshot.pendingSendSegments = ikcp_waitsnd(m_controlBlock.get());
	snapshot.queuedSendSegments = static_cast<int>(m_controlBlock->nsnd_que);
	return snapshot;
}

int RDSKcpAdapter::RDSKcpAdapterData::Output(
	const char *buffer,
	int length,
	ikcpcb *controlBlock,
	void *context)
{
	(void)controlBlock;
	RDSKcpAdapterData *data = static_cast<RDSKcpAdapterData *>(context);
	if (data == nullptr || buffer == nullptr || length <= 0
		|| length > data->m_configuration.mtu)
		return -1;

	const std::size_t outputLength = static_cast<std::size_t>(length);
	if (data->m_outputDatagrams.size()
			>= data->m_configuration.maximumOutputDatagrams
		|| data->m_outputBytes + outputLength
			> data->m_configuration.maximumOutputBytes)
	{
		data->m_outputOverflow = true;
		return -1;
	}

	const std::uint8_t *first = reinterpret_cast<const std::uint8_t *>(buffer);
	data->m_outputDatagrams.emplace_back(first, first + outputLength);
	data->m_outputBytes += outputLength;
	return 0;
}

RDSKcpAdapter::RDSKcpAdapter(
	std::uint32_t conversationId,
	const RDSKcpConfiguration &configuration)
	: m_data(std::make_unique<RDSKcpAdapterData>(conversationId, configuration))
{
}

RDSKcpAdapter::~RDSKcpAdapter() = default;

bool RDSKcpAdapter::isReady() const
{
	return m_data->isReady();
}

std::uint32_t RDSKcpAdapter::conversationId() const
{
	return m_data->m_conversationId;
}

RDSKcpAdapterResult RDSKcpAdapter::write(
	const std::uint8_t *data,
	std::size_t length)
{
	return m_data->write(data, length);
}

RDSKcpAdapterResult RDSKcpAdapter::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	return m_data->read(buffer, capacity, bytesRead);
}

RDSKcpAdapterResult RDSKcpAdapter::inputDatagram(
	const std::uint8_t *data,
	std::size_t length,
	std::optional<std::uint32_t> arrivalMilliseconds)
{
	return m_data->inputDatagram(data, length, arrivalMilliseconds);
}

RDSKcpAdapterResult RDSKcpAdapter::update(std::uint32_t currentMilliseconds)
{
	return m_data->update(currentMilliseconds);
}

std::uint32_t RDSKcpAdapter::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_data->nextUpdateTime(currentMilliseconds);
}

bool RDSKcpAdapter::takeOutputDatagram(std::vector<std::uint8_t> *datagram)
{
	return m_data->takeOutputDatagram(datagram);
}

std::size_t RDSKcpAdapter::pendingOutputDatagramCount() const
{
	return m_data->pendingOutputDatagramCount();
}

std::size_t RDSKcpAdapter::pendingOutputByteCount() const
{
	return m_data->pendingOutputByteCount();
}

int RDSKcpAdapter::pendingSendSegmentCount() const
{
	return m_data->pendingSendSegmentCount();
}

RDSKcpMetrics RDSKcpAdapter::metrics() const
{
	return m_data->metrics();
}

} // namespace remote
