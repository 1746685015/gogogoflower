/*
 * File: hello_negotiation_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Verify strict Relay HELLO request and response negotiation.
 * SPDX-License-Identifier: MIT
 */

#include "remote/hello_negotiation.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace
{
const std::string NONCE(64U, 'a');

std::vector<std::uint8_t> Bytes(const std::string &text)
{
	return std::vector<std::uint8_t>(text.begin(), text.end());
}

bool TestRequestEncoding()
{
	std::vector<std::uint8_t> payload;
	if (remote::EncodeHelloRequest(true, NONCE, 65536, &payload)
		!= remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult)
	{
		return false;
	}
	const std::string text(payload.begin(), payload.end());
	return text.find("\"ProtocolVersion\":2") != std::string::npos
		&& text.find("\"Role\":\"server\"") != std::string::npos
		&& text.find("\"Nonce\":\"" + NONCE + "\"") != std::string::npos
		&& text.find("\"MaximumPayload\":65536") != std::string::npos;
}

bool TestResponseAcceptsAnyFieldOrder()
{
	const std::string response =
		" { \"Nonce\" : \"" + NONCE
		+ "\", \"MaximumPayload\" : 32768, \"Capabilities\" : 511, "
			"\"BuildVersion\" : \"relay-0.1.0\", \"ProtocolVersion\" : 2 } ";
	std::uint32_t negotiatedMaximumPayload = 0;
	return remote::ValidateHelloResponse(
		Bytes(response),
		NONCE,
		65536,
		&negotiatedMaximumPayload)
			== remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult
		&& negotiatedMaximumPayload == 32768;
}

bool TestResponseRejections()
{
	struct TestCase
	{
		std::string response;
		remote::RDSHelloNegotiationResult expected;
	};
	const std::vector<TestCase> tests = {
		{
			"{\"ProtocolVersion\":1,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::IncompatibleVersionHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":3,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::MissingCapabilityHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":255,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::MissingCapabilityHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":127,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::MissingCapabilityHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + std::string(64U, 'b') + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::NonceMismatchHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65537}",
			remote::RDSHelloNegotiationResult::PayloadLimitHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536,}",
			remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + NONCE
				+ "\",\"MaximumPayload\":65536,\"Unknown\":1}",
			remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult
		},
		{
			"{\"ProtocolVersion\":2,\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\","
				"\"Capabilities\":511,\"Nonce\":\"" + NONCE
				+ "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult
		},
		{
			"\v{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
				"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}",
			remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult
		}
	};
	for (const TestCase &test : tests)
	{
		std::uint32_t negotiatedMaximumPayload = 0;
		if (remote::ValidateHelloResponse(
			Bytes(test.response),
			NONCE,
			65536,
			&negotiatedMaximumPayload)
			!= test.expected)
		{
			return false;
		}
	}
	return true;
}
bool TestRegisterChallengeParsing()
{
	const std::string challenge(64U, 'a');
	const std::string response =
		"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":131583,"
		"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536,\"RegisterChallenge\":\"" + challenge + "\"}";
	std::uint32_t maxPayload = 0;
	std::uint64_t caps = 0;
	std::string parsedChallenge;
	if (remote::ValidateHelloResponse(Bytes(response), NONCE, 65536, &maxPayload, &caps, &parsedChallenge)
		!= remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult
		|| parsedChallenge != challenge)
	{
		return false;
	}
	const std::string badChallengeResponse =
		"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":131583,"
		"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536,\"RegisterChallenge\":\"short\"}";
	if (remote::ValidateHelloResponse(Bytes(badChallengeResponse), NONCE, 65536, &maxPayload, &caps, &parsedChallenge)
		!= remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult)
	{
		return false;
	}
	std::string nextChallenge;
	return remote::ParseRegisterOkChallenge(Bytes("{\"NextChallenge\":\"" + challenge + "\"}"), &nextChallenge)
		&& nextChallenge == challenge
		&& !remote::ParseRegisterOkChallenge(Bytes("{\"NextChallenge\":\"bad\"}"), &nextChallenge)
		&& !remote::ParseRegisterOkChallenge(Bytes("{\"Other\":\"" + challenge + "\"}"), &nextChallenge);
}

bool TestServerTimeParsing()
{
	static_assert(
		(remote::HELLO_ENDPOINT_CAPABILITIES & remote::HELLO_CAPABILITY_SERVER_TIME) != 0,
		"HELLO_CAPABILITY_SERVER_TIME must be enabled in endpoint capabilities");
	const std::string withTime =
		"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":393727,"
		"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536,\"ServerTimeUnix\":1760000123}";
	std::uint32_t maxPayload = 0;
	std::uint64_t caps = 0;
	std::string challenge;
	std::int64_t serverTime = -1;
	if (remote::ValidateHelloResponse(Bytes(withTime), NONCE, 65536, &maxPayload, &caps, &challenge, &serverTime)
		!= remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult
		|| serverTime != 1760000123)
	{
		return false;
	}
	const std::string withoutTime =
		"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":511,"
		"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536}";
	serverTime = 42;
	if (remote::ValidateHelloResponse(Bytes(withoutTime), NONCE, 65536, &maxPayload, &caps, &challenge, &serverTime)
		!= remote::RDSHelloNegotiationResult::SuccessHelloNegotiationResult
		|| serverTime != 0)
	{
		return false;
	}
	const std::string invalidTime =
		"{\"ProtocolVersion\":2,\"BuildVersion\":\"0.1.0\",\"Capabilities\":393727,"
		"\"Nonce\":\"" + NONCE + "\",\"MaximumPayload\":65536,\"ServerTimeUnix\":\"bad\"}";
	return remote::ValidateHelloResponse(Bytes(invalidTime), NONCE, 65536, &maxPayload, &caps, &challenge, &serverTime)
		== remote::RDSHelloNegotiationResult::InvalidJsonHelloNegotiationResult;
}
}

int main()
{
	if (!TestRequestEncoding())
	{
		std::cerr << "HELLO request encoding test failed.\n";
		return 1;
	}
	if (!TestResponseAcceptsAnyFieldOrder())
	{
		std::cerr << "HELLO response acceptance test failed.\n";
		return 2;
	}
	if (!TestResponseRejections())
	{
		std::cerr << "HELLO response rejection test failed.\n";
		return 3;
	}
	if (!TestRegisterChallengeParsing())
	{
		std::cerr << "RegisterChallenge / NextChallenge parsing test failed.\n";
		return 4;
	}
	if (!TestServerTimeParsing())
	{
		std::cerr << "ServerTimeUnix parsing test failed.\n";
		return 5;
	}
	std::cout << "HELLO negotiation tests passed.\n";
	return 0;
}
