/*
 * File: visual_studio_debugger.cpp
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Validate and visibly launch the locally selected Microsoft remote debugger.
 * SPDX-License-Identifier: MIT
 */

#include "remote/visual_studio_debugger.h"

#include <commdlg.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <winver.h>

#include <array>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

#include "remote/process_privilege.h"
#include "remote/session_ui_text.h"

namespace
{
bool IsRemoteDebuggerExecutable(const std::wstring &path)
{
	DWORD ignored = 0;
	const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
	if (size == 0 || size > 1024 * 1024)
		return false;
	std::vector<BYTE> information(size);
	if (!GetFileVersionInfoW(path.c_str(), 0, size, information.data()))
		return false;
	struct RDSVersionTranslation
	{
		WORD language;
		WORD codePage;
	};
	void *values = nullptr;
	UINT bytes = 0;
	if (!VerQueryValueW(information.data(), L"\\VarFileInfo\\Translation", &values, &bytes))
		return false;
	const auto *translations = static_cast<const RDSVersionTranslation *>(values);
	for (UINT index = 0; index < bytes / sizeof(RDSVersionTranslation); ++index)
	{
		std::array<wchar_t, 64> key{};
		swprintf_s(key.data(), key.size(), L"\\StringFileInfo\\%04x%04x\\OriginalFilename",
			static_cast<unsigned int>(translations[index].language),
			static_cast<unsigned int>(translations[index].codePage));
		void *name = nullptr;
		UINT units = 0;
		if (VerQueryValueW(information.data(), key.data(), &name, &units)
			&& units == std::size(L"msvsmon.exe")
			&& _wcsnicmp(static_cast<const wchar_t *>(name), L"msvsmon.exe", units) == 0)
			return true;
	}
	return false;
}

bool VerifyMicrosoftSignature(const std::wstring &path, HANDLE file)
{
	WINTRUST_FILE_INFO target{};
	target.cbStruct = sizeof(target);
	target.pcwszFilePath = path.c_str();
	target.hFile = file;
	WINTRUST_DATA trust{};
	trust.cbStruct = sizeof(trust);
	trust.dwUIChoice = WTD_UI_NONE;
	trust.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
	trust.dwUnionChoice = WTD_CHOICE_FILE;
	trust.pFile = &target;
	trust.dwStateAction = WTD_STATEACTION_VERIFY;
	trust.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;
	GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	bool valid = false;
	if (WinVerifyTrust(nullptr, &policy, &trust) == ERROR_SUCCESS)
	{
		CRYPT_PROVIDER_DATA *provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
		const CRYPT_PROVIDER_SGNR *signer = provider == nullptr ? nullptr
			: WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0);
		if (signer != nullptr && signer->csCertChain != 0)
		{
			std::array<wchar_t, 128> organization{};
			char attribute[] = szOID_ORGANIZATION_NAME;
			if (CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0, attribute,
				organization.data(), static_cast<DWORD>(organization.size())) > 1)
			{
				valid = std::wcscmp(organization.data(), L"Microsoft Corporation") == 0;
			}
		}
	}
	trust.dwStateAction = WTD_STATEACTION_CLOSE;
	(void)WinVerifyTrust(nullptr, &policy, &trust);
	return valid;
}
}

namespace remote
{
HRESULT StartVisualStudioRemoteDebugger(HWND owner)
{
	// A signed executable can still load dependencies from its installation directory.
	bool elevated = false;
	const DWORD privilegeError = QueryProcessElevation(&elevated);
	if (privilegeError != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(privilegeError);
	if (elevated)
		return VS_DEBUGGER_REQUIRES_STANDARD_PRIVILEGES;

	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const auto title = SessionUiText(instance, IDS_SESSION_VS_DEBUG_TITLE, L"Visual Studio 远程调试");
	std::vector<wchar_t> selected(32768, L'\0');
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = owner;
	dialog.lpstrTitle = title.c_str();
	dialog.lpstrFile = selected.data();
	dialog.nMaxFile = static_cast<DWORD>(selected.size());
	dialog.lpstrFilter = L"Visual Studio Remote Debugger\0msvsmon.exe\0\0";
	dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
	if (!GetOpenFileNameW(&dialog))
		return CommDlgExtendedError() == 0 ? S_FALSE : E_FAIL;

	const std::wstring chosenPath = selected.data();
	if (dialog.nFileOffset >= chosenPath.size()
		|| _wcsicmp(chosenPath.c_str() + dialog.nFileOffset, L"msvsmon.exe") != 0)
		return E_INVALIDARG;
	const HANDLE file = CreateFileW(chosenPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return HRESULT_FROM_WIN32(GetLastError());
	const std::unique_ptr<void, decltype(&CloseHandle)> lockedFile(file, CloseHandle);

	// Use the same resolved path for the confirmation, verification and process creation.
	std::wstring path(32768, L'\0');
	const DWORD pathLength = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()),
		FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	if (pathLength == 0)
		return HRESULT_FROM_WIN32(GetLastError());
	if (pathLength >= path.size())
		return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
	path.resize(pathLength);
	const std::size_t separator = path.find_last_of(L'\\');
	if (separator == std::wstring::npos || _wcsicmp(path.c_str() + separator + 1, L"msvsmon.exe") != 0)
		return E_INVALIDARG;
	const auto explanation = SessionUiText(instance, IDS_SESSION_VS_DEBUG_CONFIRM,
		L"启动本机 Microsoft Remote Debugger？请在调试器中确认 Windows 身份验证和允许的账户。");
	const std::wstring prompt = explanation + L"\n\n" + path;
	if (MessageBoxW(owner, prompt.c_str(), title.c_str(), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
		return S_FALSE;

	if (!IsRemoteDebuggerExecutable(path) || !VerifyMicrosoftSignature(path, file))
		return TRUST_E_SUBJECT_NOT_TRUSTED;

	const std::wstring directory = path.substr(0, separator + 1);
	std::wstring commandLine = L"\"" + path + L"\"";
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESHOWWINDOW;
	startup.wShowWindow = SW_SHOWNORMAL;
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(path.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
		directory.c_str(), &startup, &process))
		return HRESULT_FROM_WIN32(GetLastError());
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return S_OK;
}
}
