/*
 * File: session_ui_text.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Read localized session labels with a fallback for standalone tools.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SESSION_UI_TEXT_H_
#define REMOTE_SESSION_UI_TEXT_H_

#include <windows.h>

#include <array>
#include <string>

#include "remote/session_ui_ids.h"

namespace remote
{
inline std::wstring SessionUiText(HINSTANCE instance, UINT id, const wchar_t *fallback)
{
	std::array<wchar_t, 512> value{};
	const int length = LoadStringW(instance, id, value.data(), static_cast<int>(value.size()));
	return length == 0 ? std::wstring(fallback) : std::wstring(value.data(), static_cast<std::size_t>(length));
}
}

#endif // REMOTE_SESSION_UI_TEXT_H_
