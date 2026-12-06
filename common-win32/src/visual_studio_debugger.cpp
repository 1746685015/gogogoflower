/*
 * File: visual_studio_debugger.cpp
 * Created by: Codex
 * Created on: 2026-12-02
 * Purpose: Auto-detect, verify, visibly launch Microsoft Remote Debugger (msvsmon.exe), and show connection endpoints.
 * SPDX-License-Identifier: MIT
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "remote/visual_studio_debugger.h"
#include <commdlg.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <winver.h>

#include <array>
#include <cwchar>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "remote/process_privilege.h"
#include "remote/session_ui_text.h"

namespace
{
bool Is64BitWindowsSystem()
{
#if defined(_WIN64)
	return true;
#else
	BOOL wow64 = FALSE;
	return IsWow64Process(GetCurrentProcess(), &wow64) && wow64 != FALSE;
#endif
}

std::wstring GetEnvString(const wchar_t *name)
{
	std::array<wchar_t, 1024> buffer{};
	const DWORD length = GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
	if (length == 0 || length >= buffer.size())
		return {};
	return std::wstring(buffer.data(), length);
}

std::wstring DetectInstalledRemoteDebugger()
{
	const std::wstring arch = Is64BitWindowsSystem() ? L"x64" : L"x86";
	std::vector<std::wstring> roots;
	for (const wchar_t *env : {L"ProgramW6432", L"ProgramFiles", L"ProgramFiles(x86)"})
	{
		const std::wstring value = GetEnvString(env);
		if (!value.empty())
			roots.push_back(value);
	}
	const std::array<const wchar_t *, 4> vsYears{L"2026", L"2022", L"2019", L"2017"};
	const std::array<const wchar_t *, 5> editions{L"Community", L"Professional", L"Enterprise", L"BuildTools", L"Preview"};
	const std::array<const wchar_t *, 5> standaloneVersions{L"18.0", L"17.0", L"16.0", L"15.0", L"14.0"};

	for (const auto &root : roots)
	{
		for (const auto *year : vsYears)
		{
			for (const auto *edition : editions)
			{
				const std::wstring candidate = root + L"\\Microsoft Visual Studio\\" + year + L"\\" + edition
					+ L"\\Common7\\IDE\\Remote Debugger\\" + arch + L"\\msvsmon.exe";
				const DWORD attrs = GetFileAttributesW(candidate.c_str());
				if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
					return candidate;
			}
		}
		for (const auto *ver : standaloneVersions)
		{
			const std::wstring candidate = root + L"\\Microsoft Visual Studio " + ver
				+ L"\\Common7\\IDE\\Remote Debugger\\" + arch + L"\\msvsmon.exe";
			const DWORD attrs = GetFileAttributesW(candidate.c_str());
			if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
				return candidate;
		}
	}
	return {};
}

std::wstring BuildLocalDebugEndpointHint()
{
	std::wostringstream out;
	std::array<wchar_t, 256> hostName{};
	DWORD hostLen = static_cast<DWORD>(hostName.size());
	if (GetComputerNameW(hostName.data(), &hostLen) && hostLen > 0)
		out << L"• 主机名：" << hostName.data() << L":4026\n";

	ULONG bufferSize = 16384;
	std::vector<BYTE> buffer(bufferSize);
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &bufferSize) == ERROR_BUFFER_OVERFLOW)
	{
		buffer.resize(bufferSize);
	}
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
		nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &bufferSize) == NO_ERROR)
	{
		int shown = 0;
		for (auto *adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
			adapter != nullptr && shown < 4; adapter = adapter->Next)
		{
			if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
				continue;
			for (auto *unicast = adapter->FirstUnicastAddress; unicast != nullptr && shown < 4; unicast = unicast->Next)
			{
				if (unicast->Address.lpSockaddr == nullptr || unicast->Address.lpSockaddr->sa_family != AF_INET)
					continue;
				const auto *addr = reinterpret_cast<const SOCKADDR_IN *>(unicast->Address.lpSockaddr);
				wchar_t ipText[64] = {};
				if (InetNtopW(AF_INET, const_cast<IN_ADDR *>(&addr->sin_addr), ipText, static_cast<size_t>(std::size(ipText))) != nullptr)
				{
					out << L"• 局域网 IP：" << ipText << L":4026\n";
					++shown;
				}
			}
		}
	}
	return out.str();
}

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

bool VerifyMicrosoftSignatureOnce(const std::wstring &path, HANDLE file, bool allowOfflineCache, LONG *trustError)
{
	WINTRUST_FILE_INFO target{};
	target.cbStruct = sizeof(target);
	target.pcwszFilePath = path.c_str();
	target.hFile = file;
	WINTRUST_DATA trust{};
	trust.cbStruct = sizeof(trust);
	trust.dwUIChoice = WTD_UI_NONE;
	trust.fdwRevocationChecks = allowOfflineCache ? WTD_REVOKE_NONE : WTD_REVOKE_WHOLECHAIN;
	trust.dwUnionChoice = WTD_CHOICE_FILE;
	trust.pFile = &target;
	trust.dwStateAction = WTD_STATEACTION_VERIFY;
	trust.dwProvFlags = allowOfflineCache
		? WTD_CACHE_ONLY_URL_RETRIEVAL
		: WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;
	GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	bool valid = false;
	const LONG status = WinVerifyTrust(nullptr, &policy, &trust);
	if (trustError != nullptr)
		*trustError = status;
	if (status == ERROR_SUCCESS)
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

bool VerifyMicrosoftSignature(const std::wstring &path, HANDLE file)
{
	LONG status = 0;
	if (VerifyMicrosoftSignatureOnce(path, file, false, &status))
		return true;
	// On Windows 7 or offline/intranet environments, Microsoft's online CRL/OCSP endpoints
	// may be unreachable over legacy TLS; fall back to offline certificate-chain verification
	// while still strictly requiring a valid trusted Microsoft Corporation signature.
	if (status == static_cast<LONG>(CERT_E_REVOCATION_FAILURE)
		|| status == static_cast<LONG>(CRYPT_E_NO_REVOCATION_CHECK)
		|| status == static_cast<LONG>(CRYPT_E_REVOCATION_OFFLINE))
	{
		return VerifyMicrosoftSignatureOnce(path, file, true, nullptr);
	}
	return false;
}
}

namespace remote
{
HRESULT StartVisualStudioRemoteDebugger(HWND owner)
{
	bool elevated = false;
	const DWORD privilegeError = QueryProcessElevation(&elevated);
	if (privilegeError != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(privilegeError);

	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const auto title = SessionUiText(instance, IDS_SESSION_VS_DEBUG_TITLE, L"Visual Studio 远程调试");
	const std::wstring detectedPath = DetectInstalledRemoteDebugger();
	std::wstring initialDir;
	std::vector<wchar_t> selected(32768, L'\0');
	if (!detectedPath.empty())
	{
		const std::size_t slash = detectedPath.find_last_of(L'\\');
		if (slash != std::wstring::npos)
			initialDir = detectedPath.substr(0, slash);
		wcsncpy_s(selected.data(), selected.size(), detectedPath.c_str(), _TRUNCATE);
	}
	OPENFILENAMEW dialog{};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = owner;
	dialog.lpstrTitle = detectedPath.empty()
		? L"请选择本机的 Microsoft Remote Debugger (msvsmon.exe)"
		: L"已自动定位到本机 Remote Debugger (msvsmon.exe)，点击「打开」继续";
	dialog.lpstrInitialDir = initialDir.empty() ? nullptr : initialDir.c_str();
	dialog.lpstrFile = selected.data();
	dialog.nMaxFile = static_cast<DWORD>(selected.size());
	dialog.lpstrFilter = L"Visual Studio Remote Debugger (msvsmon.exe)\0msvsmon.exe\0\0";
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
	std::wstring prompt = explanation + L"\n\n程序路径：" + path;
	if (elevated)
		prompt += L"\n\n提示：当前为管理员权限，msvsmon.exe 将以管理员身份启动（可用于附加调试高权限进程）。";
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

	const std::wstring endpoints = BuildLocalDebugEndpointHint();
	std::wstring guide = L"Microsoft Remote Debugger (msvsmon.exe) 已启动！\n\n";
	if (!endpoints.empty())
		guide += L"本机可用调试连接目标（默认端口 4026，以 msvsmon 窗口实际显示为准）：\n" + endpoints + L"\n";
	guide += L"主控端 Visual Studio 附加步骤：\n"
		L"1. 打开 Visual Studio → 菜单「调试」→「附加到进程 (Ctrl+Alt+P)」\n"
		L"2. 连接类型选「默认」，连接目标填上方 IP:端口 后回车\n"
		L"3. 选择目标进程（例如 vs_remote_debug_target.exe）点击「附加」即可命中源码断点。";
	MessageBoxW(owner, guide.c_str(), title.c_str(), MB_OK | MB_ICONINFORMATION);
	return S_OK;
}
}
