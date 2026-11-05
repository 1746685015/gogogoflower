/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify RFC 5869 HKDF-SHA-256 derivation vectors and limits.
 */

#include "remote/hkdf_sha256.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>

namespace
{

bool TestRfc5869CaseOne()
{
	std::array<std::uint8_t, 22> inputKeyMaterial{};
	inputKeyMaterial.fill(0x0BU);
	const std::array<std::uint8_t, 13> salt = {
		0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0x06U,
		0x07U, 0x08U, 0x09U, 0x0AU, 0x0BU, 0x0CU
	};
	const std::array<std::uint8_t, 10> info = {
		0xF0U, 0xF1U, 0xF2U, 0xF3U, 0xF4U,
		0xF5U, 0xF6U, 0xF7U, 0xF8U, 0xF9U
	};
	const std::array<std::uint8_t, 42> expected = {
		0x3CU, 0xB2U, 0x5FU, 0x25U, 0xFAU, 0xACU, 0xD5U,
		0x7AU, 0x90U, 0x43U, 0x4FU, 0x64U, 0xD0U, 0x36U,
		0x2FU, 0x2AU, 0x2DU, 0x2DU, 0x0AU, 0x90U, 0xCFU,
		0x1AU, 0x5AU, 0x4CU, 0x5DU, 0xB0U, 0x2DU, 0x56U,
		0xECU, 0xC4U, 0xC5U, 0xBFU, 0x34U, 0x00U, 0x72U,
		0x08U, 0xD5U, 0xB8U, 0x87U, 0x18U, 0x58U, 0x65U
	};

	std::array<std::uint8_t, expected.size()> actual{};
	return remote::DeriveHkdfSha256(
		inputKeyMaterial.data(),
		inputKeyMaterial.size(),
		salt.data(),
		salt.size(),
		info.data(),
		info.size(),
		actual.data(),
		actual.size()) == remote::RDSHkdfResult::SuccessHkdfResult
		&& actual == expected;
}

bool TestRfc5869CaseThree()
{
	std::array<std::uint8_t, 22> inputKeyMaterial{};
	inputKeyMaterial.fill(0x0BU);
	const std::array<std::uint8_t, 42> expected = {
		0x8DU, 0xA4U, 0xE7U, 0x75U, 0xA5U, 0x63U, 0xC1U,
		0x8FU, 0x71U, 0x5FU, 0x80U, 0x2AU, 0x06U, 0x3CU,
		0x5AU, 0x31U, 0xB8U, 0xA1U, 0x1FU, 0x5CU, 0x5EU,
		0xE1U, 0x87U, 0x9EU, 0xC3U, 0x45U, 0x4EU, 0x5FU,
		0x3CU, 0x73U, 0x8DU, 0x2DU, 0x9DU, 0x20U, 0x13U,
		0x95U, 0xFAU, 0xA4U, 0xB6U, 0x1AU, 0x96U, 0xC8U
	};

	std::array<std::uint8_t, expected.size()> actual{};
	return remote::DeriveHkdfSha256(
		inputKeyMaterial.data(),
		inputKeyMaterial.size(),
		nullptr,
		0,
		nullptr,
		0,
		actual.data(),
		actual.size()) == remote::RDSHkdfResult::SuccessHkdfResult
		&& actual == expected;
}

bool TestRejectsInvalidLengths()
{
	std::array<std::uint8_t, 1> input = {1};
	std::array<std::uint8_t, (255U * 32U) + 1U> output{};
	return remote::DeriveHkdfSha256(
		input.data(),
		input.size(),
		nullptr,
		0,
		nullptr,
		0,
		output.data(),
		output.size()) == remote::RDSHkdfResult::OutputTooLargeHkdfResult;
}

} // namespace

int main()
{
	if (!TestRfc5869CaseOne())
	{
		std::cerr << "RFC 5869 case one failed.\n";
		return 1;
	}
	if (!TestRfc5869CaseThree())
	{
		std::cerr << "RFC 5869 case three failed.\n";
		return 2;
	}
	if (!TestRejectsInvalidLengths())
	{
		std::cerr << "HKDF output limit test failed.\n";
		return 3;
	}
	std::cout << "HKDF-SHA-256 tests passed.\n";
	return 0;
}
