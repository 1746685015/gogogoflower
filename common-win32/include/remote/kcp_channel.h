/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Join a KCP byte stream to the authenticated UDP routing envelope.
 */

#ifndef REMOTE_KCP_CHANNEL_H_
#define REMOTE_KCP_CHANNEL_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "remote/aead_codec.h"
#include "remote/data_plane_auth.h"
#include "remote/kcp_adapter.h"

namespace remote
{

enum class RDSKcpChannelState
{
	InvalidKcpChannelState = 0,
	WaitingForReadyKcpChannelState,
	ActiveKcpChannelState,
	FailedKcpChannelState
};

enum class RDSKcpChannelResult
{
	SuccessKcpChannelResult = 0,
	NoDataKcpChannelResult,
	InvalidArgumentKcpChannelResult,
	NotActiveKcpChannelResult,
	WrongThreadKcpChannelResult,
	QueueFullKcpChannelResult,
	AuthenticationFailedKcpChannelResult,
	WrongKeyEpochKcpChannelResult,
	ReplayRejectedKcpChannelResult,
	ProtocolErrorKcpChannelResult
};

class RDSKcpChannel final
{
public:
	RDSKcpChannel(
		const RDSDataOffer &offer,
		std::uint64_t initialPacketSequence,
		const RDSKcpConfiguration &configuration = RDSKcpConfiguration());
	RDSKcpChannel(
		const RDSDataOffer &offer,
		std::uint64_t initialPacketSequence,
		const RDSAeadKeyMaterial &keyMaterial);
	RDSKcpChannel(
		const RDSDataOffer &offer,
		std::uint64_t initialPacketSequence,
		const RDSAeadKeyMaterial &keyMaterial,
		const RDSKcpConfiguration &configuration);
	~RDSKcpChannel();

	RDSKcpChannelState state() const;
	RDSKcpChannelResult buildHello(
		const RDSDataPlaneNonce &nonce,
		std::uint64_t sequence,
		std::vector<std::uint8_t> *packet) const;
	RDSKcpChannelResult inputPacket(const std::vector<std::uint8_t> &packet,
		std::optional<std::uint32_t> arrivalMilliseconds = std::nullopt);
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
	class RDSKcpChannelData;

	RDSKcpChannel(const RDSKcpChannel &) = delete;
	RDSKcpChannel &operator=(const RDSKcpChannel &) = delete;

	std::unique_ptr<RDSKcpChannelData> m_data;
};

} // namespace remote

#endif // REMOTE_KCP_CHANNEL_H_
