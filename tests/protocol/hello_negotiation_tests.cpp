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
	std::cout << "HELLO negotiation tests passed.\n";
	return 0;
}
