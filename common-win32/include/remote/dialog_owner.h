/*
 * File: dialog_owner.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Anchor session dialogs to a visible application window.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_DIALOG_OWNER_H_
#define REMOTE_DIALOG_OWNER_H_

#include <windows.h>

namespace remote
{
inline HWND DialogOwner(HWND window)
{
	for (HWND owner = GetAncestor(window, GA_ROOT); owner != nullptr; owner = GetWindow(owner, GW_OWNER))
	{
		if (IsWindowVisible(owner) && !IsIconic(owner))
			return owner;
	}
	return nullptr;
}

inline int ShowSessionMessageBox(HWND window, const wchar_t *text, const wchar_t *title, UINT flags)
{
	const HWND owner = DialogOwner(window);
	return MessageBoxW(owner, text, title, flags | MB_SETFOREGROUND | (owner == nullptr ? MB_TOPMOST : 0U));
}
}

#endif // REMOTE_DIALOG_OWNER_H_
