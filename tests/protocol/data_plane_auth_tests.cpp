/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify authenticated UDP binding and readiness packets.
 */

#include "remote/data_plane_auth.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace
{

remote::RDSDataOffer TestOffer()
{
	remote::RDSDataOffer offer;
	offer.address = "127.0.0.1:50033";
	offer.generation = 0x0102030405060708ULL;
	offer.conversationId = 0x11223344U;
	offer.role = remote::RDSDataEndpointRole::ClientDataEndpointRole;
	offer.expiresAtUnix = 1893456000;
	offer.maximumDatagram = 1200;
	for (std::size_t index = 0; index < offer.routeId.size(); ++index)
		offer.routeId[index] = static_cast<std::uint8_t>(index);
	for (std::size_t index = 0; index < offer.bindingKey.size(); ++index)
		offer.bindingKey[index] = static_cast<std::uint8_t>(0x20U + index);
	return offer;
}

std::vector<std::uint8_t> DecodeHex(const std::string &value)
{
	auto nibble = [](char character) -> std::uint8_t
	{
		if (character >= '0' && character <= '9')
			return static_cast<std::uint8_t>(character - '0');
		return static_cast<std::uint8_t>(character - 'a' + 10);
	};
	std::vector<std::uint8_t> decoded;
	for (std::size_t index = 0; index + 1U < value.size(); index += 2U)
		decoded.push_back(static_cast<std::uint8_t>(
			(nibble(value[index]) << 4) | nibble(value[index + 1U])));
	return decoded;
}

bool TestHelloPacket()
{
	remote::RDSDataPlaneNonce nonce{};
	for (std::size_t index = 0; index < nonce.size(); ++index)
		nonce[index] = static_cast<std::uint8_t>(index + 1U);
	std::vector<std::uint8_t> packet;
	if (remote::BuildDataHello(TestOffer(), nonce, 9, &packet)
		!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
		return false;

	remote::RDSUdpEnvelope envelope;
	return remote::DecodeUdpEnvelope(packet, &envelope)
			== remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		&& envelope.type == remote::RDSUdpPacketType::DataHelloUdpPacketType
		&& envelope.sequence == 9
		&& envelope.payload.size() == 49U
		&& envelope.payload[0] == 2
		&& std::equal(nonce.begin(), nonce.end(), envelope.payload.begin() + 1);
}

bool TestReadyAuthentication()
{
	const remote::RDSDataOffer offer = TestOffer();
	std::vector<std::uint8_t> packet;
	if (remote::BuildDataReady(offer, 12, &packet)
		!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
		return false;
	const std::vector<std::uint8_t> expected = DecodeHex(
		"5244553201020000002c0021000102030405060708090a0b0c0d0e0f"
		"0102030405060708000000000000000c02f796ec068557ff3092af1f6ec4"
		"e1dda4c3b70c358c48e452e001705bd001e626");
	if (packet != expected)
		return false;
	remote::RDSUdpEnvelope envelope;
	if (remote::DecodeUdpEnvelope(packet, &envelope)
		!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		|| remote::VerifyDataReady(offer, envelope)
			!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
		return false;

	envelope.payload.back() ^= 0x01U;
	return remote::VerifyDataReady(offer, envelope)
		== remote::RDSDataPlaneAuthResult::AuthenticationFailedDataPlaneAuthResult;
}

bool TestRebindAuthentication()
{
	// Independently generated with Python hmac/struct and shared with the Go implementation.
	const auto packet = DecodeHex("5244553201040000002c0031000102030405060708090a0b0c0d0e0f"
		"01020304050607080000000000000009020102030405060708090a0b0c0d0e0f10"
		"8b93400acbec45504ff8b8512302ab6aed3a74ba4f0b77b152de2af1d559f018");
	const auto expected = DecodeHex("5244553201050000002c0031000102030405060708090a0b0c0d0e0f"
		"01020304050607080000000000000009020102030405060708090a0b0c0d0e0f10"
		"f575cc96bbce9affc9489b51d30a237cb91dff554414a62d8e4ca1f9e17c7533");
	remote::RDSUdpEnvelope challenge;
	std::vector<std::uint8_t> proof;
	if (remote::DecodeUdpEnvelope(packet, &challenge) != remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
		|| remote::BuildDataRebindProof(TestOffer(), challenge, &proof)
			!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult || proof != expected)
	{
		return false;
	}
	challenge.payload[1] ^= 1;
	if (remote::BuildDataRebindProof(TestOffer(), challenge, &proof)
		!= remote::RDSDataPlaneAuthResult::AuthenticationFailedDataPlaneAuthResult || !proof.empty())
	{
		return false;
	}
	challenge.generation++;
	return remote::BuildDataRebindProof(TestOffer(), challenge, &proof)
		== remote::RDSDataPlaneAuthResult::InvalidPacketDataPlaneAuthResult;
}

} // namespace

int main()
{
	if (!TestHelloPacket())
	{
		std::cerr << "Data-plane hello test failed.\n";
		return 1;
	}
	if (!TestReadyAuthentication())
	{
		std::cerr << "Data-plane ready authentication test failed.\n";
		return 1;
	}
	if (!TestRebindAuthentication())
	{
		std::cerr << "Data-plane rebind authentication test failed.\n";
		return 1;
	}
	std::cout << "Data-plane authentication tests passed.\n";
	return 0;
}
