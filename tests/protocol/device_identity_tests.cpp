/*
 * File: device_identity_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Verify persistent CNG device identity signatures and fingerprints.
 * SPDX-License-Identifier: MIT
 */

#include "remote/device_identity.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <string>

int main()
{
	remote::RDSDeviceIdentityPublicKey firstPublicKey{};
	remote::RDSDeviceIdentityPublicKey secondPublicKey{};
	if (remote::LoadDeviceIdentityPublicKey(&firstPublicKey)
			!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| remote::LoadDeviceIdentityPublicKey(&secondPublicKey)
			!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| firstPublicKey != secondPublicKey)
	{
		std::cerr << "Persistent device identity load failed.\n";
		return 1;
	}

	const std::array<std::uint8_t, 8> binding = {
		0x01U, 0x23U, 0x45U, 0x67U, 0x89U, 0xABU, 0xCDU, 0xEFU
	};
	remote::RDSDeviceIdentitySignature signature{};
	std::uint32_t platformStatus = 1;
	if (remote::SignDeviceIdentity(binding.data(), binding.size(), &signature, &platformStatus)
			!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| platformStatus != 0
		|| remote::VerifyDeviceIdentity(
			firstPublicKey,
			binding.data(),
			binding.size(),
			signature) != remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
	{
		std::cerr << "Device identity signing or verification failed. Windows status=0x"
			<< std::hex << platformStatus << '\n';
		return 2;
	}

	remote::RDSDeviceIdentitySignature changedSignature = signature;
	changedSignature.back() ^= 1U;
	if (remote::VerifyDeviceIdentity(
		firstPublicKey,
		binding.data(),
		binding.size(),
		changedSignature)
		!= remote::RDSDeviceIdentityResult::InvalidSignatureDeviceIdentityResult)
	{
		std::cerr << "Changed device identity signature was accepted.\n";
		return 3;
	}

	std::wstring firstFingerprint;
	std::wstring secondFingerprint;
	if (remote::FormatDeviceIdentityFingerprint(firstPublicKey, &firstFingerprint)
			!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| remote::FormatDeviceIdentityFingerprint(secondPublicKey, &secondFingerprint)
			!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult
		|| firstFingerprint.size() != 64U
		|| firstFingerprint != secondFingerprint)
	{
		std::cerr << "Stable device identity fingerprint generation failed.\n";
		return 4;
	}

	std::cout << "Device identity tests passed.\n";
	return 0;
}
