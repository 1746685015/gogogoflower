/*
 * File: device_identity.h
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Sign ephemeral session bindings with a persistent Windows device identity.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_DEVICE_IDENTITY_H_
#define REMOTE_DEVICE_IDENTITY_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace remote
{
constexpr std::size_t DEVICE_IDENTITY_PUBLIC_KEY_SIZE = 72;
constexpr std::size_t DEVICE_IDENTITY_SIGNATURE_SIZE = 64;

using RDSDeviceIdentityPublicKey =
	std::array<std::uint8_t, DEVICE_IDENTITY_PUBLIC_KEY_SIZE>;
using RDSDeviceIdentitySignature =
	std::array<std::uint8_t, DEVICE_IDENTITY_SIGNATURE_SIZE>;

enum class RDSDeviceIdentityResult
{
	SuccessDeviceIdentityResult = 0,
	InvalidArgumentDeviceIdentityResult,
	InvalidPublicKeyDeviceIdentityResult,
	InvalidSignatureDeviceIdentityResult,
	CryptoProviderDeviceIdentityResult
};

RDSDeviceIdentityResult LoadDeviceIdentityPublicKey(
	RDSDeviceIdentityPublicKey *publicKey);
RDSDeviceIdentityResult SignDeviceIdentity(
	const std::uint8_t *data,
	std::size_t length,
	RDSDeviceIdentitySignature *signature);
RDSDeviceIdentityResult SignDeviceIdentity(
	const std::uint8_t *data,
	std::size_t length,
	RDSDeviceIdentitySignature *signature,
	std::uint32_t *platformStatus);
RDSDeviceIdentityResult VerifyDeviceIdentity(
	const RDSDeviceIdentityPublicKey &publicKey,
	const std::uint8_t *data,
	std::size_t length,
	const RDSDeviceIdentitySignature &signature);
RDSDeviceIdentityResult FormatDeviceIdentityFingerprint(
	const RDSDeviceIdentityPublicKey &publicKey,
	std::wstring *fingerprint);
}

#endif // REMOTE_DEVICE_IDENTITY_H_
