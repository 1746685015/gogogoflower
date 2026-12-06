/*
 * File: diagnostics.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Collect bounded, privacy-safe system, disk, network, service, process, display and RDP diagnostics for AI-assisted troubleshooting.
 * SPDX-License-Identifier: MIT
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#define PSAPI_VERSION 2
#include <psapi.h>
#include <tlhelp32.h>

#include "remote/diagnostics.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include "remote/task_protocol.h"

namespace
{
struct RDSMonitorReportContext
{
	std::wostringstream *report;
	std::size_t count;
};

BOOL CALLBACK AppendMonitor(
	HMONITOR monitor,
	HDC,
	LPRECT,
	LPARAM parameter)
{
	RDSMonitorReportContext *context =
		reinterpret_cast<RDSMonitorReportContext *>(parameter);
	MONITORINFOEXW information = {};
	information.cbSize = sizeof(information);
	if (context == nullptr || context->report == nullptr
		|| !GetMonitorInfoW(monitor, &information))
		return TRUE;
	++context->count;
	const RECT &bounds = information.rcMonitor;
	*context->report << L"display." << context->count << L"="
		<< information.szDevice << L"," << bounds.left << L"," << bounds.top
		<< L"," << bounds.right << L"," << bounds.bottom << L",primary="
		<< ((information.dwFlags & MONITORINFOF_PRIMARY) != 0 ? L"true" : L"false")
		<< L"\r\n";
	return TRUE;
}

std::wstring FormatOsVersion()
{
	using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOEXW *);
	OSVERSIONINFOEXW info{};
	info.dwOSVersionInfoSize = sizeof(info);
	if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr)
	{
		const auto getVersion = reinterpret_cast<RtlGetVersionFn>(
			GetProcAddress(ntdll, "RtlGetVersion"));
		if (getVersion != nullptr && getVersion(&info) == 0)
		{
			const wchar_t *family = L"Windows";
			if (info.dwMajorVersion == 10 && info.dwBuildNumber >= 22000)
				family = L"Windows 11";
			else if (info.dwMajorVersion == 10)
				family = L"Windows 10";
			else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 3)
				family = L"Windows 8.1";
			else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 2)
				family = L"Windows 8";
			else if (info.dwMajorVersion == 6 && info.dwMinorVersion == 1)
				family = info.wServicePackMajor >= 1 ? L"Windows 7 SP1" : L"Windows 7";
			std::wostringstream out;
			out << family << L" (" << info.dwMajorVersion << L"." << info.dwMinorVersion
				<< L"." << info.dwBuildNumber << L")";
			return out.str();
		}
	}
	return L"Windows (unknown)";
}

const wchar_t *ArchitectureName(WORD arch)
{
	switch (arch)
	{
	case PROCESSOR_ARCHITECTURE_AMD64: return L"x64";
	case PROCESSOR_ARCHITECTURE_INTEL: return L"x86";
	case PROCESSOR_ARCHITECTURE_ARM64: return L"ARM64";
	default: return L"unknown";
	}
}

std::wstring ProcessElevationLabel()
{
	HANDLE token = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return L"unknown";
	TOKEN_ELEVATION elevation{};
	DWORD returned = 0;
	const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returned);
	CloseHandle(token);
	if (!ok || returned != sizeof(elevation))
		return L"unknown";
	return elevation.TokenIsElevated != 0 ? L"admin" : L"standard";
}

void AppendDiskSummary(std::wostringstream &output)
{
	std::array<wchar_t, 512> drives{};
	const DWORD len = GetLogicalDriveStringsW(static_cast<DWORD>(drives.size() - 1U), drives.data());
	if (len == 0 || len >= drives.size())
		return;
	std::wostringstream disks;
	bool first = true;
	const wchar_t *cursor = drives.data();
	while (*cursor != L'\0')
	{
		const std::wstring root(cursor);
		cursor += root.size() + 1U;
		if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED)
			continue;
		ULARGE_INTEGER avail{};
		ULARGE_INTEGER total{};
		if (!GetDiskFreeSpaceExW(root.c_str(), &avail, &total, nullptr) || total.QuadPart == 0)
			continue;
		if (!first)
			disks << L"; ";
		first = false;
		const double freeGb = static_cast<double>(avail.QuadPart) / (1024.0 * 1024.0 * 1024.0);
		const double totalGb = static_cast<double>(total.QuadPart) / (1024.0 * 1024.0 * 1024.0);
		disks << root << L" free=" << std::fixed << std::setprecision(1) << freeGb
			<< L"GB/" << totalGb << L"GB";
	}
	if (!first)
		output << L"system.disks=" << disks.str() << L"\r\n";
}

void AppendNetworkSummary(std::wostringstream &output)
{
	ULONG size = 16384;
	std::vector<BYTE> buffer(size);
	ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
		nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()), &size);
	if (ret == ERROR_BUFFER_OVERFLOW && size <= 1024U * 1024U)
	{
		buffer.resize(size);
		ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
			nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buffer.data()), &size);
	}
	if (ret != ERROR_SUCCESS)
		return;
	std::wostringstream nets;
	std::size_t count = 0;
	for (const auto *adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES *>(buffer.data());
		adapter != nullptr && count < 6U; adapter = adapter->Next)
	{
		if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
			continue;
		for (const auto *uni = adapter->FirstUnicastAddress; uni != nullptr && count < 6U; uni = uni->Next)
		{
			if (uni->Address.lpSockaddr == nullptr || uni->Address.lpSockaddr->sa_family != AF_INET)
				continue;
			const auto *addr = reinterpret_cast<const sockaddr_in *>(uni->Address.lpSockaddr);
			wchar_t ip[INET_ADDRSTRLEN]{};
			if (InetNtopW(AF_INET, const_cast<in_addr *>(&addr->sin_addr), ip, INET_ADDRSTRLEN) == nullptr)
				continue;
			if (std::wcsncmp(ip, L"169.254.", 8) == 0)
				continue;
			if (count > 0)
				nets << L"; ";
			const wchar_t *kind = adapter->IfType == IF_TYPE_IEEE80211 ? L"WiFi" : L"LAN";
			nets << kind << L":" << ip;
			if (adapter->TransmitLinkSpeed > 0 && adapter->TransmitLinkSpeed < 100000000000ULL)
				nets << L"(" << (adapter->TransmitLinkSpeed / 1000000ULL) << L"Mbps)";
			++count;
		}
	}
	if (count > 0)
		output << L"system.network_ipv4=" << nets.str() << L"\r\n";
}

void AppendServiceSummary(std::wostringstream &output)
{
	const SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
	if (scm == nullptr)
		return;
	constexpr std::array<const wchar_t *, 5> SERVICES = {
		L"TermService", L"MpsSvc", L"WinDefend", L"Dhcp", L"Dnscache"
	};
	std::wostringstream summary;
	for (std::size_t i = 0; i < SERVICES.size(); ++i)
	{
		if (i > 0)
			summary << L", ";
		const wchar_t *statusText = L"inaccessible";
		const SC_HANDLE svc = OpenServiceW(scm, SERVICES[i], SERVICE_QUERY_STATUS);
		if (svc != nullptr)
		{
			SERVICE_STATUS status{};
			if (QueryServiceStatus(svc, &status))
			{
				switch (status.dwCurrentState)
				{
				case SERVICE_RUNNING: statusText = L"running"; break;
				case SERVICE_STOPPED: statusText = L"stopped"; break;
				case SERVICE_PAUSED: statusText = L"paused"; break;
				default: statusText = L"transition"; break;
				}
			}
			CloseServiceHandle(svc);
		}
		else if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST)
		{
			statusText = L"missing";
		}
		summary << SERVICES[i] << L"=" << statusText;
	}
	CloseServiceHandle(scm);
	output << L"system.services=" << summary.str() << L"\r\n";
}

void AppendTopProcesses(std::wostringstream &output)
{
	const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return;
	struct RDSProcMem
	{
		std::wstring name;
		DWORD pid = 0;
		std::uint64_t workingSetMb = 0;
	};
	std::vector<RDSProcMem> procs;
	PROCESSENTRY32W entry{};
	entry.dwSize = sizeof(entry);
	if (Process32FirstW(snapshot, &entry))
	{
		do
		{
			if (entry.th32ProcessID <= 4)
				continue;
			std::uint64_t mb = 0;
			const HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
			if (proc != nullptr)
			{
				PROCESS_MEMORY_COUNTERS counters{};
				counters.cb = sizeof(counters);
				if (GetProcessMemoryInfo(proc, &counters, sizeof(counters)))
					mb = counters.WorkingSetSize / (1024ULL * 1024ULL);
				CloseHandle(proc);
			}
			if (mb > 0)
				procs.push_back({entry.szExeFile, entry.th32ProcessID, mb});
		}
		while (Process32NextW(snapshot, &entry) && procs.size() < 512U);
	}
	CloseHandle(snapshot);
	if (procs.empty())
		return;
	std::sort(procs.begin(), procs.end(), [](const RDSProcMem &a, const RDSProcMem &b)
	{
		return a.workingSetMb > b.workingSetMb;
	});
	const std::size_t limit = (std::min<std::size_t>)(procs.size(), 10U);
	output << L"system.top_processes_mem=";
	for (std::size_t i = 0; i < limit; ++i)
	{
		if (i > 0)
			output << L"; ";
		output << procs[i].name << L"(PID=" << procs[i].pid << L"," << procs[i].workingSetMb << L"MB)";
	}
	output << L"\r\n";
}

bool HasSystemBinary(const wchar_t *fileName)
{
	return SearchPathW(nullptr, fileName, nullptr, 0, nullptr, nullptr) != 0;
}
}

namespace remote
{
bool IsMissingRdpComponent(HRESULT result)
{
	return result == REGDB_E_CLASSNOTREG || result == CO_E_DLLNOTFOUND
		|| result == HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND)
		|| result == HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND)
		|| result == HRESULT_FROM_WIN32(ERROR_DLL_NOT_FOUND);
}

HRESULT CollectSelectedDiagnostics(
	std::uint32_t categories,
	std::size_t participantCount,
	bool controllerActive,
	std::wstring *report)
{
	if (report == nullptr || categories == 0
		|| (categories & ~TASK_DIAGNOSTIC_ALL) != 0)
		return E_INVALIDARG;

	std::wostringstream output;
	output << L"Remote Desktop diagnostics\r\n"
		<< L"privacy=user-content-not-collected\r\n";
	if ((categories & TASK_DIAGNOSTIC_SYSTEM) != 0)
	{
		SYSTEM_INFO system = {};
		GetNativeSystemInfo(&system);
		MEMORYSTATUSEX memory = {};
		memory.dwLength = sizeof(memory);
		GlobalMemoryStatusEx(&memory);
		const std::uint64_t totalMb = memory.ullTotalPhys / (1024ULL * 1024ULL);
		const std::uint64_t availMb = memory.ullAvailPhys / (1024ULL * 1024ULL);
		const std::uint64_t usedMb = totalMb > availMb ? (totalMb - availMb) : 0ULL;
		output << L"system.os_version=" << FormatOsVersion() << L"\r\n"
			<< L"system.architecture=" << system.wProcessorArchitecture
			<< L" (" << ArchitectureName(system.wProcessorArchitecture) << L")\r\n"
			<< L"system.process_bits=" << (sizeof(void *) == 8 ? L"64-bit" : L"32-bit") << L"\r\n"
			<< L"system.process_privilege=" << ProcessElevationLabel() << L"\r\n"
			<< L"system.uptime_minutes=" << (GetTickCount64() / 60000ULL) << L"\r\n"
			<< L"system.logical_processors=" << system.dwNumberOfProcessors << L"\r\n"
			<< L"system.memory_load_percent=" << memory.dwMemoryLoad << L"\r\n"
			<< L"system.memory_mb=" << usedMb << L"/" << totalMb << L"\r\n";
		AppendDiskSummary(output);
		AppendNetworkSummary(output);
		AppendServiceSummary(output);
		AppendTopProcesses(output);
	}
	if ((categories & TASK_DIAGNOSTIC_DISPLAYS) != 0)
	{
		RDSMonitorReportContext context = { &output, 0 };
		EnumDisplayMonitors(
			nullptr,
			nullptr,
			&AppendMonitor,
			reinterpret_cast<LPARAM>(&context));
		output << L"display.count=" << context.count << L"\r\n";
		if (const HDC screenDc = GetDC(nullptr); screenDc != nullptr)
		{
			output << L"display.system_dpi=" << GetDeviceCaps(screenDc, LOGPIXELSY) << L"\r\n";
			ReleaseDC(nullptr, screenDc);
		}
	}
	if ((categories & TASK_DIAGNOSTIC_APPLICATION) != 0)
	{
		output << L"application.participants=" << participantCount << L"\r\n"
			<< L"application.controller_active="
			<< (controllerActive ? L"true" : L"false") << L"\r\n"
			<< L"application.rdp_sharer_dll="
			<< (HasSystemBinary(L"rdpencom.dll") ? L"present" : L"missing") << L"\r\n"
			<< L"application.rdp_viewer_dll="
			<< (HasSystemBinary(L"rdpviewerax.dll") || HasSystemBinary(L"rdpencom.dll") ? L"present" : L"missing") << L"\r\n";
	}
	*report = output.str();
	if (report->size() > 6000U)
		report->resize(6000U);
	return S_OK;
}
}
