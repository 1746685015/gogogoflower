/*
 * File: diagnostics.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Collect bounded, non-secret diagnostics selected by the Server user.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_DIAGNOSTICS_H_
#define REMOTE_DIAGNOSTICS_H_

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace remote
{
bool IsMissingRdpComponent(HRESULT result);
HRESULT CollectSelectedDiagnostics(
	std::uint32_t categories,
	std::size_t participantCount,
	bool controllerActive,
	std::wstring *report);
}

#endif // REMOTE_DIAGNOSTICS_H_
