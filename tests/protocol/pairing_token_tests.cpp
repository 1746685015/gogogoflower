/*
 * File: pairing_token_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Verify CNG pairing-token generation and validation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <iostream>
#include <string>
#include <unordered_set>

#include "remote/pairing_token.h"

int wmain()
{
	std::unordered_set<std::wstring> tokens;
	for (int tokenIndex = 0; tokenIndex < 128; ++tokenIndex)
	{
		std::wstring token;
		if (remote::GeneratePairingToken(&token) != ERROR_SUCCESS
			|| !remote::IsValidPairingToken(token))
		{
			std::wcerr << L"Pairing token generation failed.\n";
			return 1;
		}
		if (!tokens.insert(token).second)
		{
			std::wcerr << L"Pairing token generation produced a duplicate.\n";
			return 2;
		}
		SecureZeroMemory(token.data(), token.size() * sizeof(wchar_t));
	}

	if (remote::IsValidPairingToken(L"short")
		|| remote::IsValidPairingToken(
			L"00112233445566778899aabbccddeeff00112233445566778899aabbccddeg"))
	{
		std::wcerr << L"Pairing token validation accepted invalid input.\n";
		return 3;
	}

	std::wcout << L"Pairing token generation tests passed.\n";
	return 0;
}
