/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Encode and decode the bounded binary UDP/KCP route offer.
 */

#include "remote/data_offer.h"

#include <algorithm>
#include <array>
#include <limits>

namespace
{

constexpr std::array<std::uint8_t, 4> DATA_OFFER_MAGIC = {'R', 'D', 'O', '2'};

void WriteUint16(std::uint16_t value, std::uint8_t *output)
{
	output[0] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
	output[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint32(std::uint32_t value, std::uint8_t *output)
{
	for (int index = 0; index < 4; ++index)
		output[index] = static_cast<std::uint8_t>(value >> ((3 - index) * 8));
}

void WriteUint64(std::uint64_t value, std::uint8_t *output)
{
	for (int index = 0; index < 8; ++index)
		output[index] = static_cast<std::uint8_t>(value >> ((7 - index) * 8));
}

std::uint16_t ReadUint16(const std::uint8_t *input)
{
	return static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(input[0]) << 8)
		| static_cast<std::uint16_t>(input[1]));
}

std::uint32_t ReadUint32(const std::uint8_t *input)
{
	std::uint32_t value = 0;
	for (int index = 0; index < 4; ++index)
		value = (value << 8) | input[index];
	return value;
}

std::uint64_t ReadUint64(const std::uint8_t *input)
{
	std::uint64_t value = 0;
	for (int index = 0; index < 8; ++index)
		value = (value << 8) | input[index];
	return value;
}

template <std::size_t Size>
bool IsAllZero(const std::array<std::uint8_t, Size> &value)
{
	return std::all_of(
		value.begin(),
		value.end(),
		[](std::uint8_t byteValue)
		{
			return byteValue == 0;
		});
}

bool IsValidPort(const std::string &portText)
{
	if (portText.empty() || portText.size() > 5U)
		return false;
	std::uint32_t port = 0;
	for (char character : portText)
	{
		if (character < '0' || character > '9')
			return false;
		port = (port * 10U) + static_cast<std::uint32_t>(character - '0');
	}
	return port > 0 && port <= 65535U;
}

bool IsValidAddress(const std::string &address)
{
	if (address.empty()
		|| address.size() > remote::DATA_OFFER_MAXIMUM_ADDRESS_SIZE)
		return false;
	if (!std::all_of(
		address.begin(),
		address.end(),
		[](unsigned char character)
		{
			return character >= 0x21U && character <= 0x7EU;
		}))
		return false;

	std::size_t portSeparator = std::string::npos;
	std::string host;
	if (address.front() == '[')
	{
		const std::size_t closingBracket = address.find(']');
		if (closingBracket == std::string::npos
			|| closingBracket <= 1U
			|| closingBracket + 1U >= address.size()
			|| address[closingBracket + 1U] != ':')
			return false;
		host = address.substr(1, closingBracket - 1U);
		portSeparator = closingBracket + 1U;
	}
	else
	{
		portSeparator = address.rfind(':');
		if (portSeparator == std::string::npos
			|| portSeparator == 0
			|| address.find(':') != portSeparator)
			return false;
		host = address.substr(0, portSeparator);
	}
	return !host.empty() && IsValidPort(address.substr(portSeparator + 1U));
}

bool IsValidRole(remote::RDSDataEndpointRole role)
{
	return role == remote::RDSDataEndpointRole::ServerDataEndpointRole
		|| role == remote::RDSDataEndpointRole::ClientDataEndpointRole;
}

remote::RDSDataOfferResult ValidateOffer(const remote::RDSDataOffer &offer)
{
	if (!IsValidRole(offer.role)
		|| IsAllZero(offer.routeId)
		|| IsAllZero(offer.bindingKey)
		|| offer.generation == 0
		|| offer.conversationId == 0
		|| offer.expiresAtUnix <= 0
		|| offer.maximumDatagram == 0
		|| offer.maximumDatagram > remote::UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE)
		return remote::RDSDataOfferResult::InvalidFieldDataOfferResult;
	return IsValidAddress(offer.address)
		? remote::RDSDataOfferResult::SuccessDataOfferResult
		: remote::RDSDataOfferResult::InvalidAddressDataOfferResult;
}

} // namespace

namespace remote
{

RDSDataOffer::RDSDataOffer()
	: address()
	, routeId()
	, generation(0)
	, conversationId(0)
	, role(RDSDataEndpointRole::UnknownDataEndpointRole)
	, bindingKey()
	, expiresAtUnix(0)
	, maximumDatagram(0)
	, keyRotation(false)
{
}

RDSDataOfferResult EncodeDataOffer(
	const RDSDataOffer &offer,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr)
		return RDSDataOfferResult::InvalidArgumentDataOfferResult;
	const RDSDataOfferResult validation = ValidateOffer(offer);
	if (validation != RDSDataOfferResult::SuccessDataOfferResult)
		return validation;

	payload->assign(DATA_OFFER_HEADER_SIZE + offer.address.size(), 0);
	std::copy(DATA_OFFER_MAGIC.begin(), DATA_OFFER_MAGIC.end(), payload->begin());
	(*payload)[4] = DATA_OFFER_VERSION;
	(*payload)[5] = static_cast<std::uint8_t>(offer.role);
	WriteUint16(static_cast<std::uint16_t>(offer.address.size()), payload->data() + 6);
	WriteUint16(offer.maximumDatagram, payload->data() + 8);
	WriteUint16(offer.keyRotation ? 1 : 0, payload->data() + 10);
	WriteUint32(offer.conversationId, payload->data() + 12);
	WriteUint64(offer.generation, payload->data() + 16);
	WriteUint64(static_cast<std::uint64_t>(offer.expiresAtUnix), payload->data() + 24);
	std::copy(offer.routeId.begin(), offer.routeId.end(), payload->begin() + 32);
	std::copy(offer.bindingKey.begin(), offer.bindingKey.end(), payload->begin() + 48);
	std::copy(offer.address.begin(), offer.address.end(), payload->begin() + DATA_OFFER_HEADER_SIZE);
	return RDSDataOfferResult::SuccessDataOfferResult;
}

RDSDataOfferResult DecodeDataOffer(
	const std::vector<std::uint8_t> &payload,
	RDSDataOffer *offer)
{
	if (offer == nullptr)
		return RDSDataOfferResult::InvalidArgumentDataOfferResult;
	if (payload.size() < DATA_OFFER_HEADER_SIZE)
		return RDSDataOfferResult::InvalidLengthDataOfferResult;
	if (!std::equal(DATA_OFFER_MAGIC.begin(), DATA_OFFER_MAGIC.end(), payload.begin()))
		return RDSDataOfferResult::InvalidMagicDataOfferResult;
	if (payload[4] != DATA_OFFER_VERSION)
		return RDSDataOfferResult::InvalidVersionDataOfferResult;
	if (payload[10] != 0 || payload[11] > 1)
		return RDSDataOfferResult::InvalidFieldDataOfferResult;

	const std::size_t addressLength = ReadUint16(payload.data() + 6);
	if (addressLength == 0
		|| addressLength > DATA_OFFER_MAXIMUM_ADDRESS_SIZE
		|| payload.size() != DATA_OFFER_HEADER_SIZE + addressLength)
		return RDSDataOfferResult::InvalidLengthDataOfferResult;
	const std::uint64_t expiresAtUnix = ReadUint64(payload.data() + 24);
	if (expiresAtUnix
		> static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()))
		return RDSDataOfferResult::InvalidFieldDataOfferResult;

	RDSDataOffer decoded;
	decoded.address.assign(
		reinterpret_cast<const char *>(payload.data() + DATA_OFFER_HEADER_SIZE),
		addressLength);
	decoded.generation = ReadUint64(payload.data() + 16);
	decoded.conversationId = ReadUint32(payload.data() + 12);
	decoded.role = static_cast<RDSDataEndpointRole>(payload[5]);
	decoded.expiresAtUnix = static_cast<std::int64_t>(expiresAtUnix);
	decoded.maximumDatagram = ReadUint16(payload.data() + 8);
	decoded.keyRotation = payload[11] == 1;
	std::copy_n(payload.begin() + 32, decoded.routeId.size(), decoded.routeId.begin());
	std::copy_n(payload.begin() + 48, decoded.bindingKey.size(), decoded.bindingKey.begin());
	const RDSDataOfferResult validation = ValidateOffer(decoded);
	if (validation != RDSDataOfferResult::SuccessDataOfferResult)
		return validation;

	*offer = std::move(decoded);
	return RDSDataOfferResult::SuccessDataOfferResult;
}

} // namespace remote
