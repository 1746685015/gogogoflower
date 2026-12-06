/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement a bounded KCP channel over the opaque Relay envelope.
 */

#include "remote/kcp_channel.h"

#include <deque>
#include <limits>
#include <utility>

#include "remote/rotating_aead_codec.h"

namespace
{

remote::RDSKcpChannelResult MapAdapterResult(
	remote::RDSKcpAdapterResult result)
{
	switch (result)
	{
	case remote::RDSKcpAdapterResult::SuccessKcpAdapterResult:
		return remote::RDSKcpChannelResult::SuccessKcpChannelResult;
	case remote::RDSKcpAdapterResult::NoDataKcpAdapterResult:
		return remote::RDSKcpChannelResult::NoDataKcpChannelResult;
	case remote::RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult:
	case remote::RDSKcpAdapterResult::NotReadyKcpAdapterResult:
		return remote::RDSKcpChannelResult::InvalidArgumentKcpChannelResult;
	case remote::RDSKcpAdapterResult::WrongThreadKcpAdapterResult:
		return remote::RDSKcpChannelResult::WrongThreadKcpChannelResult;
	case remote::RDSKcpAdapterResult::SendQueueFullKcpAdapterResult:
	case remote::RDSKcpAdapterResult::OutputQueueFullKcpAdapterResult:
		return remote::RDSKcpChannelResult::QueueFullKcpChannelResult;
	case remote::RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult:
	default:
		return remote::RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	}
}

remote::RDSKcpChannelResult MapAeadResult(remote::RDSAeadResult result)
{
	switch (result)
	{
	case remote::RDSAeadResult::SuccessAeadResult:
		return remote::RDSKcpChannelResult::SuccessKcpChannelResult;
	case remote::RDSAeadResult::WrongKeyEpochAeadResult:
		return remote::RDSKcpChannelResult::WrongKeyEpochKcpChannelResult;
	case remote::RDSAeadResult::NonceReuseRejectedAeadResult:
		return remote::RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	case remote::RDSAeadResult::ReplayRejectedAeadResult:
		return remote::RDSKcpChannelResult::ReplayRejectedKcpChannelResult;
	case remote::RDSAeadResult::AuthenticationFailedAeadResult:
		return remote::RDSKcpChannelResult::AuthenticationFailedKcpChannelResult;
	case remote::RDSAeadResult::InvalidArgumentAeadResult:
	case remote::RDSAeadResult::NotInitializedAeadResult:
	case remote::RDSAeadResult::CryptoProviderErrorAeadResult:
	default:
		return remote::RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	}
}

} // namespace

namespace remote
{

class RDSKcpChannel::RDSKcpChannelData
{
public:
	RDSKcpChannelData(
		const RDSDataOffer &offer,
		std::uint64_t initialPacketSequence,
		const RDSKcpConfiguration &configuration,
		const RDSAeadKeyMaterial *keyMaterial);

	RDSKcpChannelState state() const;
	RDSKcpChannelResult buildHello(
		const RDSDataPlaneNonce &nonce,
		std::uint64_t sequence,
		std::vector<std::uint8_t> *packet) const;
	RDSKcpChannelResult inputPacket(const std::vector<std::uint8_t> &packet,
		std::optional<std::uint32_t> arrivalMilliseconds);
	RDSKcpChannelResult write(const std::uint8_t *data, std::size_t length);
	RDSKcpChannelResult read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead);
	RDSKcpChannelResult update(std::uint32_t currentMilliseconds);
	RDSKcpChannelResult flush(std::uint32_t currentMilliseconds);
	std::uint32_t nextUpdateTime(std::uint32_t currentMilliseconds) const;
	bool shouldFlushNow(std::uint32_t currentMilliseconds) const;
	void setAdvertisedReceiveWindowLimit(std::optional<std::uint32_t> maximumFreeSegments);
	bool takeOutputPacket(std::vector<std::uint8_t> *packet);
	std::size_t pendingOutputPacketCount() const;
	RDSKcpMetrics metrics() const;

private:
	bool matchesRoute(const RDSUdpEnvelope &envelope) const;
	void observeSequence(std::uint64_t sequence);
	RDSKcpChannelResult collectOutput();
	RDSKcpChannelResult queuePacket(RDSUdpPacketType type, std::vector<std::uint8_t> payload);
	RDSKcpChannelResult updateKeys(std::uint32_t now);
	RDSKcpChannelResult receiveKeyUpdate(const RDSUdpEnvelope &envelope);

	RDSDataOffer m_offer;
	RDSKcpConfiguration m_configuration;
	RDSKcpAdapter m_adapter;
	std::unique_ptr<RDSRotatingAeadCodec> m_aeadCodec;
	RDSKcpChannelState m_state;
	std::uint64_t m_nextPacketSequence;
	std::deque<std::vector<std::uint8_t>> m_outputPackets;
	std::size_t m_outputBytes;
	std::uint32_t m_now;
	std::uint32_t m_lastRotation;
	std::uint32_t m_updateStarted;
	std::uint32_t m_updateLastSent;
	std::uint16_t m_pendingEpoch;
	std::uint64_t m_epochBytes;
	std::uint64_t m_epochPackets;
	bool m_clockInitialized;
	std::uint64_t m_firstReceivedSequence = 0;
	std::uint64_t m_highestReceivedSequence = 0;
	std::uint64_t m_recentSequenceMask = 0;
	std::uint64_t m_settledDatagrams = 0;
	std::uint64_t m_missingDatagrams = 0;
};

RDSKcpChannel::RDSKcpChannelData::RDSKcpChannelData(
	const RDSDataOffer &offer,
	std::uint64_t initialPacketSequence,
	const RDSKcpConfiguration &configuration,
	const RDSAeadKeyMaterial *keyMaterial)
	: m_offer(offer)
	, m_configuration(configuration)
	, m_adapter(offer.conversationId, configuration)
	, m_aeadCodec()
	, m_state(RDSKcpChannelState::InvalidKcpChannelState)
	, m_nextPacketSequence(initialPacketSequence)
	, m_outputPackets()
	, m_outputBytes(0)
	, m_now(0)
	, m_lastRotation(0)
	, m_updateStarted(0)
	, m_updateLastSent(0)
	, m_pendingEpoch(0)
	, m_epochBytes(0)
	, m_epochPackets(0)
	, m_clockInitialized(false)
{
	if (offer.keyRotation && (keyMaterial == nullptr || configuration.keyUpdateIntervalMilliseconds == 0
		|| configuration.keyUpdateIntervalMilliseconds > 0x7FFFFFFFU || configuration.keyUpdateByteLimit == 0))
	{
		return;
	}
	if (keyMaterial != nullptr)
	{
		m_aeadCodec = std::make_unique<RDSRotatingAeadCodec>();
		if (!m_aeadCodec
			|| m_aeadCodec->init(*keyMaterial, offer.routeId, offer.generation) != RDSAeadResult::SuccessAeadResult)
			return;
	}
	std::vector<std::uint8_t> encodedOffer;
	if (initialPacketSequence != 0
		&& EncodeDataOffer(offer, &encodedOffer)
			== RDSDataOfferResult::SuccessDataOfferResult
		&& m_adapter.isReady())
		m_state = RDSKcpChannelState::WaitingForReadyKcpChannelState;
}

RDSKcpChannelState RDSKcpChannel::RDSKcpChannelData::state() const
{
	return m_state;
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::buildHello(
	const RDSDataPlaneNonce &nonce,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet) const
{
	if (m_state != RDSKcpChannelState::WaitingForReadyKcpChannelState)
		return RDSKcpChannelResult::NotActiveKcpChannelResult;
	const RDSDataPlaneAuthResult result =
		BuildDataHello(m_offer, nonce, sequence, packet);
	return result == RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult
		? RDSKcpChannelResult::SuccessKcpChannelResult
		: RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
}

bool RDSKcpChannel::RDSKcpChannelData::matchesRoute(
	const RDSUdpEnvelope &envelope) const
{
	return envelope.routeId == m_offer.routeId
		&& envelope.generation == m_offer.generation;
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::inputPacket(
	const std::vector<std::uint8_t> &packet, std::optional<std::uint32_t> arrivalMilliseconds)
{
	if (m_state == RDSKcpChannelState::InvalidKcpChannelState
		|| m_state == RDSKcpChannelState::FailedKcpChannelState)
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;

	RDSUdpEnvelope envelope;
	if (DecodeUdpEnvelope(packet, &envelope)
		!= RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		|| !matchesRoute(envelope))
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	if (envelope.type == RDSUdpPacketType::DataReadyUdpPacketType)
	{
		const RDSDataPlaneAuthResult result = VerifyDataReady(m_offer, envelope);
		if (result != RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
			return result == RDSDataPlaneAuthResult::AuthenticationFailedDataPlaneAuthResult
				? RDSKcpChannelResult::AuthenticationFailedKcpChannelResult
				: RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
		m_state = RDSKcpChannelState::ActiveKcpChannelState;
		return RDSKcpChannelResult::SuccessKcpChannelResult;
	}
	const bool keyMessage = envelope.type == RDSUdpPacketType::KeyUpdateUdpPacketType
		|| envelope.type == RDSUdpPacketType::KeyUpdateAckUdpPacketType;
	if ((envelope.type != RDSUdpPacketType::DataUdpPacketType && !(keyMessage && m_offer.keyRotation))
		|| m_state != RDSKcpChannelState::ActiveKcpChannelState
		|| envelope.sequence == 0
		|| envelope.payload.empty()
		|| envelope.payload.size() > KCP_MAXIMUM_DATAGRAM_SIZE + AEAD_TAG_SIZE)
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	if (m_aeadCodec)
	{
		const RDSAeadResult result = m_aeadCodec->decrypt(&envelope, m_now);
		if (result != RDSAeadResult::SuccessAeadResult)
			return MapAeadResult(result);
		observeSequence(envelope.sequence);
	}
	else if (envelope.flags != 0)
	{
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	}
	if (keyMessage)
		return receiveKeyUpdate(envelope);
	return MapAdapterResult(
		m_adapter.inputDatagram(envelope.payload.data(), envelope.payload.size(), arrivalMilliseconds));
}

void RDSKcpChannel::RDSKcpChannelData::observeSequence(std::uint64_t sequence)
{
	constexpr std::uint64_t WINDOW_SIZE = 64;
	if (m_firstReceivedSequence == 0)
	{
		m_firstReceivedSequence = sequence;
		m_highestReceivedSequence = sequence;
		m_recentSequenceMask = 1;
		return;
	}
	if (sequence <= m_highestReceivedSequence)
	{
		const auto distance = m_highestReceivedSequence - sequence;
		if (distance < WINDOW_SIZE)
			m_recentSequenceMask |= std::uint64_t{1} << distance;
		return;
	}
	// Count only sequences that have aged out of the reorder window.
	const auto oldestTracked = (std::max)(m_firstReceivedSequence,
		m_highestReceivedSequence >= WINDOW_SIZE ? m_highestReceivedSequence - WINDOW_SIZE + 1 : 0);
	const auto settledThrough = sequence >= WINDOW_SIZE ? sequence - WINDOW_SIZE : 0;
	if (settledThrough >= oldestTracked)
	{
		const auto count = settledThrough - oldestTracked + 1;
		std::uint64_t received = 0;
		const auto stop = (std::min)(settledThrough, m_highestReceivedSequence);
		for (auto candidate = oldestTracked; candidate <= stop; ++candidate)
			received += (m_recentSequenceMask >> (m_highestReceivedSequence - candidate)) & 1U;
		m_settledDatagrams += count;
		m_missingDatagrams += count - received;
	}
	const auto distance = sequence - m_highestReceivedSequence;
	m_recentSequenceMask = distance < WINDOW_SIZE ? (m_recentSequenceMask << distance) | 1U : 1U;
	m_highestReceivedSequence = sequence;
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::write(
	const std::uint8_t *data,
	std::size_t length)
{
	if (m_state != RDSKcpChannelState::ActiveKcpChannelState)
		return RDSKcpChannelResult::NotActiveKcpChannelResult;
	return MapAdapterResult(m_adapter.write(data, length));
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	if (m_state != RDSKcpChannelState::ActiveKcpChannelState)
		return RDSKcpChannelResult::NotActiveKcpChannelResult;
	return MapAdapterResult(m_adapter.read(buffer, capacity, bytesRead));
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::update(
	std::uint32_t currentMilliseconds)
{
	if (m_state != RDSKcpChannelState::ActiveKcpChannelState)
		return RDSKcpChannelResult::NotActiveKcpChannelResult;
	m_now = currentMilliseconds;
	if (!m_clockInitialized)
	{
		m_clockInitialized = true;
		m_lastRotation = currentMilliseconds;
	}
	if (m_aeadCodec)
		m_aeadCodec->retirePreviousKey(currentMilliseconds);
	if (m_offer.keyRotation)
	{
		const auto keyResult = updateKeys(currentMilliseconds);
		if (keyResult != RDSKcpChannelResult::SuccessKcpChannelResult)
			return keyResult;
	}
	const RDSKcpChannelResult updateResult =
		MapAdapterResult(m_adapter.update(currentMilliseconds));
	if (updateResult != RDSKcpChannelResult::SuccessKcpChannelResult)
		return updateResult;
	return collectOutput();
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::flush(
	std::uint32_t currentMilliseconds)
{
	if (m_state != RDSKcpChannelState::ActiveKcpChannelState)
		return RDSKcpChannelResult::NotActiveKcpChannelResult;
	m_now = currentMilliseconds;
	if (!m_clockInitialized)
	{
		m_clockInitialized = true;
		m_lastRotation = currentMilliseconds;
	}
	if (m_aeadCodec)
		m_aeadCodec->retirePreviousKey(currentMilliseconds);
	if (m_offer.keyRotation)
	{
		const auto keyResult = updateKeys(currentMilliseconds);
		if (keyResult != RDSKcpChannelResult::SuccessKcpChannelResult)
			return keyResult;
	}
	const RDSKcpChannelResult flushResult =
		MapAdapterResult(m_adapter.flush(currentMilliseconds));
	if (flushResult != RDSKcpChannelResult::SuccessKcpChannelResult)
		return flushResult;
	return collectOutput();
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::collectOutput()
{
	std::vector<std::uint8_t> datagram;
	while (m_adapter.takeOutputDatagram(&datagram))
	{
		const auto result = queuePacket(RDSUdpPacketType::DataUdpPacketType, std::move(datagram));
		if (result != RDSKcpChannelResult::SuccessKcpChannelResult)
			return result;
		datagram.clear();
	}
	return RDSKcpChannelResult::SuccessKcpChannelResult;
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::queuePacket(
	RDSUdpPacketType type, std::vector<std::uint8_t> payload)
{
	if (m_nextPacketSequence == 0 || m_outputPackets.size() >= m_configuration.maximumOutputDatagrams
		|| (m_offer.keyRotation && m_epochPackets >= (1U << 24U)))
	{
		m_state = RDSKcpChannelState::FailedKcpChannelState;
		return RDSKcpChannelResult::QueueFullKcpChannelResult;
	}
	RDSUdpEnvelope envelope;
	envelope.type = type;
	envelope.routeId = m_offer.routeId;
	envelope.generation = m_offer.generation;
	envelope.sequence = m_nextPacketSequence++;
	envelope.payload = std::move(payload);
	if (m_aeadCodec)
	{
		const auto result = m_aeadCodec->encrypt(&envelope);
		if (result != RDSAeadResult::SuccessAeadResult)
		{
			m_state = RDSKcpChannelState::FailedKcpChannelState;
			return MapAeadResult(result);
		}
	}
	std::vector<std::uint8_t> packet;
	if (EncodeUdpEnvelope(envelope, &packet) != RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		|| m_outputBytes + packet.size() > m_configuration.maximumOutputBytes)
	{
		m_state = RDSKcpChannelState::FailedKcpChannelState;
		return RDSKcpChannelResult::QueueFullKcpChannelResult;
	}
	m_epochBytes += packet.size();
	++m_epochPackets;
	m_outputBytes += packet.size();
	m_outputPackets.push_back(std::move(packet));
	return RDSKcpChannelResult::SuccessKcpChannelResult;
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::updateKeys(std::uint32_t now)
{
	if (m_pendingEpoch == 0 && (now - m_lastRotation >= m_configuration.keyUpdateIntervalMilliseconds
		|| m_epochBytes >= m_configuration.keyUpdateByteLimit || m_epochPackets >= (1U << 20U)))
	{
		if (m_aeadCodec->transmitEpoch() == (std::numeric_limits<std::uint16_t>::max)())
		{
			m_state = RDSKcpChannelState::FailedKcpChannelState;
			return RDSKcpChannelResult::WrongKeyEpochKcpChannelResult;
		}
		m_pendingEpoch = static_cast<std::uint16_t>(m_aeadCodec->transmitEpoch() + 1);
		m_updateStarted = now;
		m_updateLastSent = now - 250U;
	}
	if (m_pendingEpoch == 0)
		return RDSKcpChannelResult::SuccessKcpChannelResult;
	if (now - m_updateStarted >= 15000U)
	{
		m_state = RDSKcpChannelState::FailedKcpChannelState;
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	}
	if (now - m_updateLastSent < 250U)
		return RDSKcpChannelResult::SuccessKcpChannelResult;
	m_updateLastSent = now;
	return queuePacket(RDSUdpPacketType::KeyUpdateUdpPacketType,
		{static_cast<std::uint8_t>(m_pendingEpoch >> 8), static_cast<std::uint8_t>(m_pendingEpoch)});
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::receiveKeyUpdate(const RDSUdpEnvelope &envelope)
{
	if (!m_aeadCodec || envelope.payload.size() != 2)
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	const auto epoch = static_cast<std::uint16_t>((envelope.payload[0] << 8) | envelope.payload[1]);
	if (envelope.type == RDSUdpPacketType::KeyUpdateUdpPacketType)
	{
		const auto result = m_aeadCodec->prepareReceiveEpoch(epoch);
		if (result != RDSAeadResult::SuccessAeadResult)
			return MapAeadResult(result);
		return queuePacket(RDSUdpPacketType::KeyUpdateAckUdpPacketType, envelope.payload);
	}
	if (epoch == m_aeadCodec->transmitEpoch())
		return RDSKcpChannelResult::SuccessKcpChannelResult;
	if (m_pendingEpoch == 0 || epoch != m_pendingEpoch)
		return RDSKcpChannelResult::WrongKeyEpochKcpChannelResult;
	const auto result = m_aeadCodec->advanceTransmitEpoch(epoch);
	if (result == RDSAeadResult::SuccessAeadResult)
	{
		m_pendingEpoch = 0;
		m_lastRotation = m_now;
		m_epochBytes = 0;
		m_epochPackets = 0;
	}
	return MapAeadResult(result);
}

std::uint32_t RDSKcpChannel::RDSKcpChannelData::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_state == RDSKcpChannelState::ActiveKcpChannelState
		? m_adapter.nextUpdateTime(currentMilliseconds)
		: currentMilliseconds;
}

bool RDSKcpChannel::RDSKcpChannelData::shouldFlushNow(
	std::uint32_t currentMilliseconds) const
{
	return m_state == RDSKcpChannelState::ActiveKcpChannelState
		&& m_adapter.shouldFlushNow(currentMilliseconds);
}

void RDSKcpChannel::RDSKcpChannelData::setAdvertisedReceiveWindowLimit(
	std::optional<std::uint32_t> maximumFreeSegments)
{
	if (m_state == RDSKcpChannelState::ActiveKcpChannelState)
		m_adapter.setAdvertisedReceiveWindowLimit(maximumFreeSegments);
}

bool RDSKcpChannel::RDSKcpChannelData::takeOutputPacket(
	std::vector<std::uint8_t> *packet)
{
	if (packet == nullptr || m_outputPackets.empty())
		return false;
	*packet = std::move(m_outputPackets.front());
	m_outputBytes -= packet->size();
	m_outputPackets.pop_front();
	return true;
}

std::size_t RDSKcpChannel::RDSKcpChannelData::pendingOutputPacketCount() const
{
	return m_outputPackets.size();
}

RDSKcpChannel::RDSKcpChannel(
	const RDSDataOffer &offer,
	std::uint64_t initialPacketSequence,
	const RDSKcpConfiguration &configuration)
	: m_data(std::make_unique<RDSKcpChannelData>(
		offer,
		initialPacketSequence,
		configuration,
		nullptr))
{
}

RDSKcpChannel::RDSKcpChannel(
	const RDSDataOffer &offer,
	std::uint64_t initialPacketSequence,
	const RDSAeadKeyMaterial &keyMaterial)
	: RDSKcpChannel(
		offer,
		initialPacketSequence,
		keyMaterial,
		RDSKcpConfiguration())
{
}

RDSKcpChannel::RDSKcpChannel(
	const RDSDataOffer &offer,
	std::uint64_t initialPacketSequence,
	const RDSAeadKeyMaterial &keyMaterial,
	const RDSKcpConfiguration &configuration)
	: m_data(std::make_unique<RDSKcpChannelData>(
		offer,
		initialPacketSequence,
		configuration,
		&keyMaterial))
{
}

RDSKcpChannel::~RDSKcpChannel() = default;

RDSKcpMetrics RDSKcpChannel::RDSKcpChannelData::metrics() const
{
	auto metrics = m_adapter.metrics();
	metrics.settledDatagrams = m_settledDatagrams;
	metrics.missingDatagrams = m_missingDatagrams;
	if (m_aeadCodec)
	{
		metrics.transmitKeyEpoch = m_aeadCodec->transmitEpoch();
		metrics.receiveKeyEpoch = m_aeadCodec->receiveEpoch();
	}
	return metrics;
}

RDSKcpMetrics RDSKcpChannel::metrics() const
{
	return m_data->metrics();
}

RDSKcpChannelState RDSKcpChannel::state() const
{
	return m_data->state();
}

RDSKcpChannelResult RDSKcpChannel::buildHello(
	const RDSDataPlaneNonce &nonce,
	std::uint64_t sequence,
	std::vector<std::uint8_t> *packet) const
{
	return m_data->buildHello(nonce, sequence, packet);
}

RDSKcpChannelResult RDSKcpChannel::inputPacket(
	const std::vector<std::uint8_t> &packet, std::optional<std::uint32_t> arrivalMilliseconds)
{
	return m_data->inputPacket(packet, arrivalMilliseconds);
}

RDSKcpChannelResult RDSKcpChannel::write(
	const std::uint8_t *data,
	std::size_t length)
{
	return m_data->write(data, length);
}

RDSKcpChannelResult RDSKcpChannel::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	return m_data->read(buffer, capacity, bytesRead);
}

RDSKcpChannelResult RDSKcpChannel::update(
	std::uint32_t currentMilliseconds)
{
	return m_data->update(currentMilliseconds);
}

RDSKcpChannelResult RDSKcpChannel::flush(
	std::uint32_t currentMilliseconds)
{
	return m_data->flush(currentMilliseconds);
}

std::uint32_t RDSKcpChannel::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_data->nextUpdateTime(currentMilliseconds);
}

bool RDSKcpChannel::shouldFlushNow(
	std::uint32_t currentMilliseconds) const
{
	return m_data->shouldFlushNow(currentMilliseconds);
}

void RDSKcpChannel::setAdvertisedReceiveWindowLimit(
	std::optional<std::uint32_t> maximumFreeSegments)
{
	m_data->setAdvertisedReceiveWindowLimit(maximumFreeSegments);
}

bool RDSKcpChannel::takeOutputPacket(std::vector<std::uint8_t> *packet)
{
	return m_data->takeOutputPacket(packet);
}

std::size_t RDSKcpChannel::pendingOutputPacketCount() const
{
	return m_data->pendingOutputPacketCount();
}

} // namespace remote
