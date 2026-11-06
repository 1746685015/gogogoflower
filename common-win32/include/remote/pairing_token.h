/*
 * File: pairing_token.h
 * Created by: Codex
 * Created on: 2026-11-06
 * Purpose: Generate and validate short-lived pairing tokens.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_PAIRING_TOKEN_H_
#define REMOTE_PAIRING_TOKEN_H_

#include <string>

namespace remote
{
int GeneratePairingToken(std::wstring *token);
bool IsValidPairingToken(const std::wstring &token);
}

#endif // REMOTE_PAIRING_TOKEN_H_
