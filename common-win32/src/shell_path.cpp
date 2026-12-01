/*
 * File: shell_path.cpp
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Resolve optional Shell exports without making them loader requirements.
 * SPDX-License-Identifier: MIT
 */

#include "remote/shell_path.h"

#include <shobjidl.h>
#include <wrl/client.h>

#include <array>
#include <vector>

namespace remote
{
bool FileSystemPathFromIdList(PCIDLIST_ABSOLUTE item, std::wstring *path)
{
	if (item == nullptr || path == nullptr)
		return false;

	using GetExtendedPath = BOOL(WINAPI *)(PCIDLIST_ABSOLUTE, PWSTR, DWORD, GPFIDL_FLAGS);
	const HMODULE shell = GetModuleHandleW(L"shell32.dll");
	const FARPROC entry = shell == nullptr ? nullptr : GetProcAddress(shell, "SHGetPathFromIDListEx");
	if (entry != nullptr)
	{
#pragma warning(suppress : 4191) // The optional export is resolved with its documented signature.
		const auto getExtendedPath = reinterpret_cast<GetExtendedPath>(entry);
		std::vector<wchar_t> buffer(32768);
		if (getExtendedPath(item, buffer.data(), static_cast<DWORD>(buffer.size()), GPFIDL_DEFAULT))
		{
			*path = buffer.data();
			return true;
		}
	}
	std::array<wchar_t, MAX_PATH> buffer{};
	if (!SHGetPathFromIDListW(item, buffer.data()))
		return false;
	*path = buffer.data();
	return true;
}

bool ChooseFileSystemFolder(HWND owner, const wchar_t *title, std::wstring *path)
{
	if (path == nullptr)
		return false;
	Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
	HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(dialog.GetAddressOf()));
	FILEOPENDIALOGOPTIONS flags{};
	if (SUCCEEDED(result))
		result = dialog->GetOptions(&flags);
	if (SUCCEEDED(result))
		result = dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
	if (SUCCEEDED(result))
	{
		if (title != nullptr)
			dialog->SetTitle(title);
		Microsoft::WRL::ComPtr<IShellItem> item;
		result = dialog->Show(owner);
		if (SUCCEEDED(result))
			result = dialog->GetResult(item.GetAddressOf());
		PWSTR selected = nullptr;
		if (SUCCEEDED(result))
			result = item->GetDisplayName(SIGDN_FILESYSPATH, &selected);
		if (SUCCEEDED(result) && selected != nullptr)
			*path = selected;
		CoTaskMemFree(selected);
		return SUCCEEDED(result) && !path->empty();
	}

	BROWSEINFOW picker{};
	picker.hwndOwner = owner;
	picker.lpszTitle = title;
	picker.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
	const PIDLIST_ABSOLUTE item = SHBrowseForFolderW(&picker);
	const bool chosen = FileSystemPathFromIdList(item, path);
	CoTaskMemFree(item);
	return chosen;
}
}
