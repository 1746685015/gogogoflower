/*
 * File: process_privilege.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Read elevation from the Windows process token.
 * SPDX-License-Identifier: MIT
 */

#include "remote/process_privilege.h"

namespace remote
{
DWORD QueryProcessElevation(bool *elevated)
{
	if (elevated == nullptr)
		return ERROR_INVALID_PARAMETER;
	*elevated = false;
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return GetLastError();
	TOKEN_ELEVATION information{};
	DWORD returned = 0;
	const BOOL queried = GetTokenInformation(token, TokenElevation, &information, sizeof(information), &returned);
	const DWORD error = queried ? ERROR_SUCCESS : GetLastError();
	CloseHandle(token);
	if (queried)
		*elevated = information.TokenIsElevated != 0;
	return error;
}
}
