/*
 * File: hello_negotiation.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Implement strict bounded JSON for Relay HELLO and HELLO_OK.
 * SPDX-License-Identifier: MIT
 */

#include "remote/hello_negotiation.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace
{
constexpr char BUILD_VERSION[] = "0.1.0";
constexpr std::size_t MAXIMUM_HELLO_PAYLOAD_SIZE = 1024;

bool IsHexadecimal(char character)
{
	return (character >= '0' && character <= '9')
		|| (character >= 'a' && character <= 'f');
}

bool IsValidNonce(const std::string &nonce)
{
	return nonce.size() == 64U
		&& std::all_of(nonce.begin(), nonce.end(), IsHexadecimal);
}

bool IsValidBuildVersion(const std::string &version)
{
	if (version.empty() || version.size() > 32U)
		return false;
	return std::all_of(
		version.begin(),
		version.end(),
		[](char character) {
			return (character >= 'a' && character <= 'z')
				|| (character >= 'A' && character <= 'Z')
				|| (character >= '0' && character <= '9')
				|| character == '.' || character == '-' || character == '_';
		});
}

class RDSJsonReader final
{
public:
	explicit RDSJsonReader(const std::string &text)
		: m_text(text)
		, m_offset(0)
	{
	}

	bool consume(char expected)
	{
		skipWhitespace();
		if (m_offset >= m_text.size() || m_text[m_offset] != expected)
			return false;
		++m_offset;
		return true;
	}

	bool parseString(std::string *value)
	{
		if (value == nullptr || !consume('"'))
			return false;
		value->clear();
		while (m_offset < m_text.size())
		{
			const char character = m_text[m_offset++];
			if (character == '"')
				return true;
			if (character == '\\'
				|| static_cast<unsigned char>(character) < 0x20U)
			{
				return false;
			}
			value->push_back(character);
		}
		return false;
	}

	bool parseUnsigned(std::uint64_t *value)
	{
		if (value == nullptr)
			return false;
		skipWhitespace();
		const std::size_t start = m_offset;
		while (m_offset < m_text.size()
			&& m_text[m_offset] >= '0' && m_text[m_offset] <= '9')
		{
			++m_offset;
		}
		if (start == m_offset
			|| (m_offset - start > 1U && m_text[start] == '0'))
		{
			return false;
		}
		const char *first = m_text.data() + start;
		const char *last = m_text.data() + m_offset;
		const std::from_chars_result result = std::from_chars(first, last, *value);
		return result.ec == std::errc() && result.ptr == last;
	}

	bool atEnd()
	{
		skipWhitespace();
		return m_offset == m_text.size();
	}

	char nextToken()
	{
		skipWhitespace();
		return m_offset < m_text.size() ? m_text[m_offset] : '\0';
	}

private:
	void skipWhitespace()
	{
		while (m_offset < m_text.size())
		{
			const char character = m_text[m_offset];
			if (character != ' ' && character != '\t'
				&& character != '\r' && character != '\n')
			{
				break;
			}
			++m_offset;
		}
	}

	const std::string &m_text;
	std::size_t m_offset;
};

struct RDSHelloResponseFields
{
	std::uint64_t protocolVersion = 0;
	std::string buildVersion;
	std::uint64_t capabilities = 0;
	std::string nonce;
	std::uint64_t maximumPayload = 0;
	std::string registerChallenge;
	std::uint64_t serverTimeUnix = 0;
	unsigned int fields = 0;
};

bool ParseHelloResponse(
	const std::string &text,
	RDSHelloResponseFields *response)
{
	if (response == nullptr || text.empty()
		|| text.size() > MAXIMUM_HELLO_PAYLOAD_SIZE)
	{
		return false;
	}
	constexpr unsigned int PROTOCOL_VERSION_FIELD = 1U << 0U;
	constexpr unsigned int BUILD_VERSION_FIELD = 1U << 1U;
	constexpr unsigned int CAPABILITIES_FIELD = 1U << 2U;
	constexpr unsigned int NONCE_FIELD = 1U << 3U;
	constexpr unsigned int MAXIMUM_PAYLOAD_FIELD = 1U << 4U;
	constexpr unsigned int REGISTER_CHALLENGE_FIELD = 1U << 5U;
	constexpr unsigned int SERVER_TIME_UNIX_FIELD = 1U << 6U;
	constexpr unsigned int REQUIRED_FIELDS = PROTOCOL_VERSION_FIELD
		| BUILD_VERSION_FIELD | CAPABILITIES_FIELD | NONCE_FIELD
		| MAXIMUM_PAYLOAD_FIELD;
	RDSJsonReader reader(text);
	if (!reader.consume('{'))
		return false;
	while (reader.nextToken() != '}')
	{
		std::string name;
		if (!reader.parseString(&name) || !reader.consume(':'))
			return false;
		unsigned int field = 0;
		bool parsed = false;
		if (name == "ProtocolVersion")
		{
			field = PROTOCOL_VERSION_FIELD;
			parsed = reader.parseUnsigned(&response->protocolVersion);
		}
		else if (name == "BuildVersion")
		{
			field = BUILD_VERSION_FIELD;
			parsed = reader.parseString(&response->buildVersion);
		}
		else if (name == "Capabilities")
		{
			field = CAPABILITIES_FIELD;
			parsed = reader.parseUnsigned(&response->capabilities);
		}
		else if (name == "Nonce")
		{
			field = NONCE_FIELD;
			parsed = reader.parseString(&response->nonce);
		}
		else if (name == "MaximumPayload")
		{
			field = MAXIMUM_PAYLOAD_FIELD;
			parsed = reader.parseUnsigned(&response->maximumPayload);
		}
		else if (name == "RegisterChallenge")
		{
			field = REGISTER_CHALLENGE_FIELD;
			parsed = reader.parseString(&response->registerChallenge);
		}
		else if (name == "ServerTimeUnix")
		{
			field = SERVER_TIME_UNIX_FIELD;
			parsed = reader.parseUnsigned(&response->serverTimeUnix)
				&& response->serverTimeUnix <= static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
		}
		if (field == 0 || !parsed || (response->fields & field) != 0)
			return false;
		response->fields |= field;
		if (reader.nextToken() == ',')
		{
			if (!reader.consume(',') || reader.nextToken() == '}')
				return false;
		}
		else if (reader.nextToken() != '}')
			return false;
	}
	return reader.consume('}') && reader.atEnd()
		&& (response->fields & REQUIRED_FIELDS) == REQUIRED_FIELDS;
}
}

namespace remote
{
RDSHelloNegotiationResult EncodeHelloRequest(
	bool serverRole,
	const std::string &nonce,
	std::uint32_t maximumPayload,
	std::vector<std::uint8_t> *payload)
{
	return EncodeHelloRequest(serverRole, nonce, maximumPayload, HELLO_ENDPOINT_CAPABILITIES, payload);
}

RDSHelloNegotiationResult EncodeHelloRequest(
	bool serverRole,
	const std::string &nonce,
	std::uint32_t maximumPayload,
	std::uint64_t capabilities,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr)
		return RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
	payload->clear();
	if (!IsValidNonce(nonce) || maximumPayload == 0
		|| (capabilities & HELLO_REQUIRED_CAPABILITIES) != HELLO_REQUIRED_CAPABILITIES
		|| (capabilities & (HELLO_CAPABILITY_KCP_DATA | HELLO_CAPABILITY_TLS_TCP_FALLBACK)) == 0)
		return RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
	const std::string role = serverRole ? "server" : "client";
	const std::string text = std::string("{\"ProtocolVersion\":")
		+ std::to_string(HELLO_APPLICATION_PROTOCOL_VERSION)
		+ ",\"BuildVersion\":\"" + BUILD_VERSION
		+ "\",\"Role\":\"" + role
		+ "\",\"Capabilities\":" + std::to_string(capabilities)
		+ ",\"Nonce\":\"" + nonce
		+ "\",\"MaximumPayload\":" + std::to_string(maximumPayload) + "}";
	if (text.size() > MAXIMUM_HELLO_PAYLOAD_SIZE)
		return RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
	payload->assign(text.begin(), text.end());
	return RDSHelloNegotiationResult::SuccessHelloNegotiationResult;
}

RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload)
{
	std::uint64_t capabilities = 0;
	return ValidateHelloResponse(payload, expectedNonce, offeredMaximumPayload, negotiatedMaximumPayload, &capabilities);
}

RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities)
{
	std::string ignoredChallenge;
	return ValidateHelloResponse(
		payload, expectedNonce, offeredMaximumPayload, negotiatedMaximumPayload,
		negotiatedCapabilities, &ignoredChallenge);
}

RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities,
	std::string *registerChallenge)
{
	std::int64_t ignoredServerTime = 0;
	return ValidateHelloResponse(
		payload, expectedNonce, offeredMaximumPayload, negotiatedMaximumPayload,
		negotiatedCapabilities, registerChallenge, &ignoredServerTime);
}

RDSHelloNegotiationResult ValidateHelloResponse(
	const std::vector<std::uint8_t> &payload,
	const std::string &expectedNonce,
	std::uint32_t offeredMaximumPayload,
	std::uint32_t *negotiatedMaximumPayload,
	std::uint64_t *negotiatedCapabilities,
	std::string *registerChallenge,
	std::int64_t *serverTimeUnix)
{
	if (negotiatedMaximumPayload == nullptr || negotiatedCapabilities == nullptr
		|| registerChallenge == nullptr || serverTimeUnix == nullptr)
		return RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
	*negotiatedMaximumPayload = 0;
	*negotiatedCapabilities = 0;
	registerChallenge->clear();
	*serverTimeUnix = 0;
	if (!IsValidNonce(expectedNonce) || offeredMaximumPayload == 0)
		return RDSHelloNegotiationResult::InvalidArgumentHelloNegotiationResult;
	const std::string text(payload.begin(), payload.end());
	RDSHelloResponseFields response;
	if (!ParseHelloResponse(text, &response)
		|| !IsValidBuildVersion(response.buildVersion)
		|| !IsValidNonce(response.nonce)
		|| (!response.registerChallenge.empty() && !IsValidNonce(response.registerChallenge)))
	{
		return RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult;
	}
	if (response.protocolVersion != HELLO_APPLICATION_PROTOCOL_VERSION)
		return RDSHelloNegotiationResult::IncompatibleVersionHelloNegotiationResult;
	if ((response.capabilities & HELLO_REQUIRED_CAPABILITIES)
		!= HELLO_REQUIRED_CAPABILITIES)
	{
		return RDSHelloNegotiationResult::MissingCapabilityHelloNegotiationResult;
	}
	if (response.nonce != expectedNonce)
		return RDSHelloNegotiationResult::NonceMismatchHelloNegotiationResult;
	if (response.maximumPayload == 0
		|| response.maximumPayload > offeredMaximumPayload
		|| response.maximumPayload > (std::numeric_limits<std::uint32_t>::max)())
	{
		return RDSHelloNegotiationResult::PayloadLimitHelloNegotiationResult;
	}
	*negotiatedMaximumPayload = static_cast<std::uint32_t>(response.maximumPayload);
	*negotiatedCapabilities = response.capabilities;
	*registerChallenge = std::move(response.registerChallenge);
	*serverTimeUnix = static_cast<std::int64_t>(response.serverTimeUnix);
	return RDSHelloNegotiationResult::SuccessHelloNegotiationResult;
}

bool ParseRegisterOkChallenge(
	const std::vector<std::uint8_t> &payload,
	std::string *nextChallenge)
{
	if (nextChallenge == nullptr || payload.empty() || payload.size() > MAXIMUM_HELLO_PAYLOAD_SIZE)
		return false;
	nextChallenge->clear();
	const std::string text(payload.begin(), payload.end());
	RDSJsonReader reader(text);
	std::string name;
	std::string value;
	if (!reader.consume('{') || !reader.parseString(&name) || name != "NextChallenge"
		|| !reader.consume(':') || !reader.parseString(&value)
		|| !reader.consume('}') || !reader.atEnd() || !IsValidNonce(value))
	{
		return false;
	}
	*nextChallenge = std::move(value);
	return true;
}
}
