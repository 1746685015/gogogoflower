/*
 * File: rotating_aead_codec.h
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Rotate independent traffic keys after authenticated update and acknowledgement.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_ROTATING_AEAD_CODEC_H_
#define REMOTE_ROTATING_AEAD_CODEC_H_

#include <cstdint>
#include <memory>

#include "remote/aead_codec.h"

namespace remote
{
class RDSRotatingAeadCodec final
{
public:
	RDSRotatingAeadCodec();
	~RDSRotatingAeadCodec();
	RDSAeadResult init(const RDSAeadKeyMaterial &material, const RDSUdpRouteId &route, std::uint64_t generation);
	RDSAeadResult encrypt(RDSUdpEnvelope *envelope);
	RDSAeadResult decrypt(RDSUdpEnvelope *envelope, std::uint32_t now);
	RDSAeadResult prepareReceiveEpoch(std::uint16_t epoch);
	RDSAeadResult advanceTransmitEpoch(std::uint16_t epoch);
	void retirePreviousKey(std::uint32_t now);
	std::uint16_t transmitEpoch() const;
	std::uint16_t receiveEpoch() const;

private:
	RDSRotatingAeadCodec(const RDSRotatingAeadCodec &) = delete;
	RDSRotatingAeadCodec &operator=(const RDSRotatingAeadCodec &) = delete;
	RDSAeadResult deriveNext(const RDSAeadKeyMaterial &current, bool transmit, RDSAeadKeyMaterial *next);

	RDSUdpRouteId m_route;
	std::uint64_t m_generation;
	RDSAeadKeyMaterial m_transmitMaterial;
	RDSAeadKeyMaterial m_receiveMaterial;
	RDSAeadKeyMaterial m_nextReceiveMaterial;
	std::unique_ptr<RDSAeadCodec> m_transmit;
	std::unique_ptr<RDSAeadCodec> m_receive;
	std::unique_ptr<RDSAeadCodec> m_nextReceive;
	std::unique_ptr<RDSAeadCodec> m_previousReceive;
	std::uint16_t m_previousEpoch;
	std::uint32_t m_previousSince;
	std::uint64_t m_lastTransmitSequence;
	std::uint64_t m_highestReceiveSequence;
};
}

#endif // REMOTE_ROTATING_AEAD_CODEC_H_
