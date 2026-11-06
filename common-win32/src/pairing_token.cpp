/*
 * File: pairing_token.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Generate CNG-backed 256-bit pairing tokens encoded as hexadecimal.
 * SPDX-License-Identifier: MIT
 */

#include "remote/pairing_token.h"

#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace
{
constexpr std::size_t PAIRING_TOKEN_BYTE_SIZE = 32;
constexpr wchar_t TOKEN_HEX[] = L"0123456789abcdef";

bool IsHexadecimal(wchar_t character)
{
	return (character >= L'0' && character <= L'9')
		|| (character >= L'a' && character <= L'f')
		|| (character >= L'A' && character <= L'F');
}
}

namespace remote
{
int GeneratePairingToken(std::wstring *token)
{
	if (token == nullptr)
		return ERROR_INVALID_PARAMETER;
	if (!token->empty())
		SecureZeroMemory(token->data(), token->size() * sizeof(wchar_t));
	token->clear();
	token->resize(PAIRING_TOKEN_BYTE_SIZE * 2U);

	std::array<std::uint8_t, PAIRING_TOKEN_BYTE_SIZE> randomBytes = {};
	const NTSTATUS status = BCryptGenRandom(
		nullptr,
		randomBytes.data(),
		static_cast<ULONG>(randomBytes.size()),
		BCRYPT_USE_SYSTEM_PREFERRED_RNG);
	if (!BCRYPT_SUCCESS(status))
	{
		SecureZeroMemory(randomBytes.data(), randomBytes.size());
		SecureZeroMemory(token->data(), token->size() * sizeof(wchar_t));
		token->clear();
		return ERROR_GEN_FAILURE;
	}

	for (std::size_t index = 0; index < randomBytes.size(); ++index)
	{
		(*token)[index * 2U] = TOKEN_HEX[randomBytes[index] >> 4U];
		(*token)[index * 2U + 1U] = TOKEN_HEX[randomBytes[index] & 0x0FU];
	}
	SecureZeroMemory(randomBytes.data(), randomBytes.size());
	return ERROR_SUCCESS;
}

bool IsValidPairingToken(const std::wstring &token)
{
	if (token.size() != PAIRING_TOKEN_BYTE_SIZE * 2U)
		return false;
	for (wchar_t character : token)
	{
		if (!IsHexadecimal(character))
			return false;
	}
	return true;
}
}
