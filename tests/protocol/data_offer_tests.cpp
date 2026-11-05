/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify the cross-language binary UDP/KCP route offer.
 */

#include "remote/data_offer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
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

bool TestRoundTrip()
{
	const remote::RDSDataOffer expected = TestOffer();
	std::vector<std::uint8_t> payload;
	if (remote::EncodeDataOffer(expected, &payload)
		!= remote::RDSDataOfferResult::SuccessDataOfferResult)
		return false;
	remote::RDSDataOffer actual;
	return remote::DecodeDataOffer(payload, &actual)
			== remote::RDSDataOfferResult::SuccessDataOfferResult
		&& actual.address == expected.address
		&& actual.routeId == expected.routeId
		&& actual.generation == expected.generation
		&& actual.conversationId == expected.conversationId
		&& actual.role == expected.role
		&& actual.bindingKey == expected.bindingKey
		&& actual.expiresAtUnix == expected.expiresAtUnix
		&& actual.maximumDatagram == expected.maximumDatagram;
}

bool TestGoldenVector()
{
	const std::array<std::uint8_t, 32> expectedPrefix = {
		'R', 'D', 'O', '2', 1, 2, 0, 15,
		0x04, 0xB0, 0, 0, 0x11, 0x22, 0x33, 0x44,
		1, 2, 3, 4, 5, 6, 7, 8,
		0, 0, 0, 0, 0x70, 0xDB, 0xD8, 0x80
	};
	std::vector<std::uint8_t> payload;
	if (remote::EncodeDataOffer(TestOffer(), &payload)
		!= remote::RDSDataOfferResult::SuccessDataOfferResult)
		return false;
	return payload.size() == remote::DATA_OFFER_HEADER_SIZE + 15U
		&& std::equal(expectedPrefix.begin(), expectedPrefix.end(), payload.begin())
		&& std::string(
			reinterpret_cast<const char *>(payload.data() + remote::DATA_OFFER_HEADER_SIZE),
			15U) == "127.0.0.1:50033";
}

bool TestMalformedPayloads()
{
	std::vector<std::uint8_t> payload;
	if (remote::EncodeDataOffer(TestOffer(), &payload)
		!= remote::RDSDataOfferResult::SuccessDataOfferResult)
		return false;

	remote::RDSDataOffer decoded;
	std::vector<std::uint8_t> truncated(payload.begin(), payload.begin() + 79);
	if (remote::DecodeDataOffer(truncated, &decoded)
		!= remote::RDSDataOfferResult::InvalidLengthDataOfferResult)
		return false;
	std::vector<std::uint8_t> reserved = payload;
	reserved[10] = 1;
	if (remote::DecodeDataOffer(reserved, &decoded)
		!= remote::RDSDataOfferResult::InvalidFieldDataOfferResult)
		return false;
	std::vector<std::uint8_t> noConversation = payload;
	noConversation[12] = 0;
	noConversation[13] = 0;
	noConversation[14] = 0;
	noConversation[15] = 0;
	return remote::DecodeDataOffer(noConversation, &decoded)
		== remote::RDSDataOfferResult::InvalidFieldDataOfferResult;
}

} // namespace

int main()
{
	if (!TestRoundTrip())
	{
		std::cerr << "Data-offer round-trip test failed.\n";
		return 1;
	}
	if (!TestGoldenVector())
	{
		std::cerr << "Data-offer golden-vector test failed.\n";
		return 1;
	}
	if (!TestMalformedPayloads())
	{
		std::cerr << "Data-offer malformed-payload test failed.\n";
		return 1;
	}
	std::cout << "Data-offer tests passed.\n";
	return 0;
}
