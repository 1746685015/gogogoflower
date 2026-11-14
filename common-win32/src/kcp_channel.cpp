/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Implement a bounded KCP channel over the opaque Relay envelope.
 */

#include "remote/kcp_channel.h"

#include <deque>
#include <limits>
#include <utility>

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
	RDSKcpChannelResult inputPacket(const std::vector<std::uint8_t> &packet);
	RDSKcpChannelResult write(const std::uint8_t *data, std::size_t length);
	RDSKcpChannelResult read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead);
	RDSKcpChannelResult update(std::uint32_t currentMilliseconds);
	std::uint32_t nextUpdateTime(std::uint32_t currentMilliseconds) const;
	bool takeOutputPacket(std::vector<std::uint8_t> *packet);
	std::size_t pendingOutputPacketCount() const;
	RDSKcpMetrics metrics() const;

private:
	bool matchesRoute(const RDSUdpEnvelope &envelope) const;
	RDSKcpChannelResult collectOutput();

	RDSDataOffer m_offer;
	RDSKcpConfiguration m_configuration;
	RDSKcpAdapter m_adapter;
	std::unique_ptr<RDSAeadCodec> m_aeadCodec;
	RDSKcpChannelState m_state;
	std::uint64_t m_nextPacketSequence;
	std::deque<std::vector<std::uint8_t>> m_outputPackets;
	std::size_t m_outputBytes;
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
	, m_outputBytes(0)
{
	if (keyMaterial != nullptr)
	{
		m_aeadCodec = std::make_unique<RDSAeadCodec>();
		if (!m_aeadCodec
			|| m_aeadCodec->init(*keyMaterial) != RDSAeadResult::SuccessAeadResult)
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
	const std::vector<std::uint8_t> &packet)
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
	if (envelope.type != RDSUdpPacketType::DataUdpPacketType
		|| m_state != RDSKcpChannelState::ActiveKcpChannelState
		|| envelope.sequence == 0
		|| envelope.payload.empty()
		|| envelope.payload.size() > KCP_MAXIMUM_DATAGRAM_SIZE + AEAD_TAG_SIZE)
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	if (m_aeadCodec)
	{
		const RDSAeadResult result = m_aeadCodec->decrypt(&envelope);
		if (result != RDSAeadResult::SuccessAeadResult)
			return MapAeadResult(result);
	}
	else if (envelope.flags != 0)
	{
		return RDSKcpChannelResult::ProtocolErrorKcpChannelResult;
	}
	return MapAdapterResult(
		m_adapter.inputDatagram(envelope.payload.data(), envelope.payload.size()));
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
	const RDSKcpChannelResult updateResult =
		MapAdapterResult(m_adapter.update(currentMilliseconds));
	if (updateResult != RDSKcpChannelResult::SuccessKcpChannelResult)
		return updateResult;
	return collectOutput();
}

RDSKcpChannelResult RDSKcpChannel::RDSKcpChannelData::collectOutput()
{
	std::vector<std::uint8_t> datagram;
	while (m_adapter.takeOutputDatagram(&datagram))
	{
		if (m_nextPacketSequence == 0
			|| m_outputPackets.size()
				>= m_configuration.maximumOutputDatagrams)
		{
			m_state = RDSKcpChannelState::FailedKcpChannelState;
			return RDSKcpChannelResult::QueueFullKcpChannelResult;
		}

		RDSUdpEnvelope envelope;
		envelope.type = RDSUdpPacketType::DataUdpPacketType;
		envelope.routeId = m_offer.routeId;
		envelope.generation = m_offer.generation;
		envelope.sequence = m_nextPacketSequence++;
		envelope.payload = std::move(datagram);
		if (m_aeadCodec)
		{
			const RDSAeadResult result = m_aeadCodec->encrypt(&envelope);
			if (result != RDSAeadResult::SuccessAeadResult)
			{
				m_state = RDSKcpChannelState::FailedKcpChannelState;
				return MapAeadResult(result);
			}
		}
		std::vector<std::uint8_t> packet;
		if (EncodeUdpEnvelope(envelope, &packet)
			!= RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
			|| m_outputBytes + packet.size()
				> m_configuration.maximumOutputBytes)
		{
			m_state = RDSKcpChannelState::FailedKcpChannelState;
			return RDSKcpChannelResult::QueueFullKcpChannelResult;
		}
		m_outputBytes += packet.size();
		m_outputPackets.push_back(std::move(packet));
		datagram.clear();
	}
	return RDSKcpChannelResult::SuccessKcpChannelResult;
}

std::uint32_t RDSKcpChannel::RDSKcpChannelData::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_state == RDSKcpChannelState::ActiveKcpChannelState
		? m_adapter.nextUpdateTime(currentMilliseconds)
		: currentMilliseconds;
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
	return m_adapter.metrics();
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
	const std::vector<std::uint8_t> &packet)
{
	return m_data->inputPacket(packet);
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

std::uint32_t RDSKcpChannel::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_data->nextUpdateTime(currentMilliseconds);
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
