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

constexpr std::size_t KCP_WORKER_READ_CHUNK_SIZE = 16U * 1024U;
constexpr std::size_t KCP_WORKER_WRITE_CHUNK_SIZE = 64U * 1024U;
constexpr std::size_t KCP_MAXIMUM_RECEIVE_BATCH = 64;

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
	: maximumPendingWriteBytes(1024U * 1024U)
	, maximumPendingReadBytes(1024U * 1024U)
	, helloIntervalMilliseconds(500)
	, pollIntervalMilliseconds(10)
	, bindingTimeoutMilliseconds(15000)
	, acknowledgementTimeoutMilliseconds(15000)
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
	// In-flight data is normal. Count only data still waiting to enter the network.
	const std::uint64_t unsent = kcp.queuedSendSegments
		+ (pendingWriteBytes + KCP_MAXIMUM_DATAGRAM_SIZE - 1) / KCP_MAXIMUM_DATAGRAM_SIZE;
	if (unsent == 0 || kcp.smoothedRttMilliseconds <= 0)
		return 0;
	const auto window = (std::min)(kcp.congestionWindow, kcp.remoteWindow);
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
	RDSKcpUdpSessionMetrics metrics() const;

private:
	void run();
	int createSocket(RDSSocket *socketValue);
	int runChannel(SOCKET socketValue);
	int sendPacket(SOCKET socketValue, const std::vector<std::uint8_t> &packet);
	int receivePackets(SOCKET socketValue, RDSKcpChannel *channel);
	RDSKcpChannelResult pushWrites(RDSKcpChannel *channel);
	RDSKcpChannelResult pullReads(RDSKcpChannel *channel);
	void setState(RDSKcpUdpSessionState stateValue, int errorCode);
	bool offerExpired() const;
	int startInternal(
		const RDSDataOffer &offer,
		RDSAeadKeyMaterial *keyMaterial);

	const RDSKcpUdpSessionConfiguration m_configuration;
	mutable std::mutex m_mutex;
	std::condition_variable m_condition;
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
	std::atomic<std::int64_t> m_leaseExpiresAt;
};

RDSKcpUdpSession::RDSKcpUdpSessionData::RDSKcpUdpSessionData(
	const RDSKcpUdpSessionConfiguration &configuration)
	: m_configuration(configuration)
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
	, m_leaseExpiresAt(0)
{
}

RDSKcpUdpSession::RDSKcpUdpSessionData::~RDSKcpUdpSessionData()
{
	stop();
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
		m_leaseExpiresAt.store(offer.expiresAtUnix);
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
	std::size_t offset = 0;
	while (offset < length)
	{
		const std::size_t chunkSize =
			(std::min)(KCP_WORKER_WRITE_CHUNK_SIZE, length - offset);
		m_pendingWrites.emplace_back(data + offset, data + offset + chunkSize);
		offset += chunkSize;
	}
	m_pendingWriteBytes += length;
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
	*bytesRead = copied;
	return ERROR_SUCCESS;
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
		result = runChannel(socketValue.get());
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
		socketValue->reset(candidate);
		return ERROR_SUCCESS;
	}
	return result == ERROR_SUCCESS ? WSAEHOSTUNREACH : result;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::runChannel(SOCKET socketValue)
{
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

	auto nextHello = std::chrono::steady_clock::time_point::min();
	const auto bindingDeadline = std::chrono::steady_clock::now()
		+ std::chrono::milliseconds(m_configuration.bindingTimeoutMilliseconds);
	auto progressAt = std::chrono::steady_clock::now();
	std::uint64_t acknowledgedSegments = 0;
	while (!m_stopRequested.load())
	{
		if (offerExpired())
			return WSAETIMEDOUT;
		const auto now = std::chrono::steady_clock::now();
		if (channel->state() == RDSKcpChannelState::WaitingForReadyKcpChannelState && now >= bindingDeadline)
			return WSAETIMEDOUT;
		if (now >= nextHello)
		{
			const int result = sendPacket(socketValue, hello);
			if (result != ERROR_SUCCESS)
				return result;
			const auto interval = channel->state() == RDSKcpChannelState::WaitingForReadyKcpChannelState
				? m_configuration.helloIntervalMilliseconds : m_configuration.keepaliveIntervalMilliseconds;
			nextHello = now + std::chrono::milliseconds(interval);
		}

		fd_set readSet;
		FD_ZERO(&readSet);
		FD_SET(socketValue, &readSet);
		timeval timeout = {};
		timeout.tv_sec = static_cast<long>(m_configuration.pollIntervalMilliseconds / 1000U);
		timeout.tv_usec = static_cast<long>(
			(m_configuration.pollIntervalMilliseconds % 1000U) * 1000U);
		const int selection = select(0, &readSet, nullptr, nullptr, &timeout);
		if (selection == SOCKET_ERROR)
			return WSAGetLastError();
		if (selection > 0 && FD_ISSET(socketValue, &readSet))
		{
			const int result = receivePackets(socketValue, channel.get());
			if (result != ERROR_SUCCESS)
				return result;
		}

		if (channel->state() != RDSKcpChannelState::ActiveKcpChannelState)
			continue;
		if (state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
		{
			setState(RDSKcpUdpSessionState::ActiveKcpUdpSessionState, ERROR_SUCCESS);
			progressAt = now;
			nextHello = now + std::chrono::milliseconds(m_configuration.keepaliveIntervalMilliseconds);
		}

		RDSKcpChannelResult channelResult = pushWrites(channel.get());
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult
			&& channelResult != RDSKcpChannelResult::QueueFullKcpChannelResult)
			return WSAEPROTONOSUPPORT;
		// Advertise the receive window after moving available bytes into the bounded application queue.
		channelResult = pullReads(channel.get());
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult
			&& channelResult != RDSKcpChannelResult::NoDataKcpChannelResult)
			return WSAEPROTONOSUPPORT;
		channelResult = channel->update(MonotonicMilliseconds());
		if (channelResult != RDSKcpChannelResult::SuccessKcpChannelResult)
			return channelResult == RDSKcpChannelResult::QueueFullKcpChannelResult
				? WSAENOBUFS
				: WSAEPROTONOSUPPORT;

		std::vector<std::uint8_t> packet;
		while (channel->takeOutputPacket(&packet))
		{
			const int result = sendPacket(socketValue, packet);
			if (result != ERROR_SUCCESS)
				return result;
		}
		const RDSKcpMetrics metrics = channel->metrics();
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_kcpMetrics = metrics;
		}
		// Inbound traffic cannot keep a stalled sender alive without ACK progress.
		if (metrics.pendingSendSegments == 0 || metrics.acknowledgedSegments != acknowledgedSegments)
		{
			progressAt = now;
			acknowledgedSegments = metrics.acknowledgedSegments;
		}
		else if (now - progressAt >= std::chrono::milliseconds(m_configuration.acknowledgementTimeoutMilliseconds))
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
		? ERROR_SUCCESS
		: errorCode;
}

int RDSKcpUdpSession::RDSKcpUdpSessionData::receivePackets(
	SOCKET socketValue,
	RDSKcpChannel *channel)
{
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
			return errorCode == WSAEWOULDBLOCK ? ERROR_SUCCESS : errorCode;
		}
		if (received <= 0)
			return WSAECONNRESET;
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
	}
	return ERROR_SUCCESS;
}

RDSKcpChannelResult RDSKcpUdpSession::RDSKcpUdpSessionData::pushWrites(
	RDSKcpChannel *channel)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	while (!m_pendingWrites.empty())
	{
		const std::vector<std::uint8_t> &front = m_pendingWrites.front();
		const RDSKcpChannelResult result = channel->write(front.data(), front.size());
		if (result == RDSKcpChannelResult::QueueFullKcpChannelResult)
			return result;
		if (result != RDSKcpChannelResult::SuccessKcpChannelResult)
			return result;
		m_pendingWriteBytes -= front.size();
		m_pendingWrites.pop_front();
	}
	return RDSKcpChannelResult::SuccessKcpChannelResult;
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
}

bool RDSKcpUdpSession::RDSKcpUdpSessionData::offerExpired() const
{
	return static_cast<std::int64_t>(std::time(nullptr)) >= m_leaseExpiresAt.load();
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
	if (generation != m_offer.generation
		|| expiresAt > static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)())
		|| expiresAt <= static_cast<std::uint64_t>(std::time(nullptr)))
	{
		return ERROR_INVALID_DATA;
	}
	if (state() != RDSKcpUdpSessionState::ActiveKcpUdpSessionState || offerExpired())
		return ERROR_INVALID_STATE;
	const auto expiration = static_cast<std::int64_t>(expiresAt);
	if (expiration > m_leaseExpiresAt.load())
		m_leaseExpiresAt.store(expiration);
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
	counters.hasByteCounters = true;
	counters.uploadBytes = values.sentBytes;
	counters.downloadBytes = values.receivedBytes;
	counters.lossNumerator = values.kcp.missingDatagrams;
	counters.lossDenominator = values.kcp.settledDatagrams;
	return counters;
}

} // namespace remote
