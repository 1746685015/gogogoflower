/*
 * File: diagnostics.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Implement consent-based diagnostic collection without user-content capture.
 * SPDX-License-Identifier: MIT
 */

#include "remote/diagnostics.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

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
		output << L"system.architecture=" << system.wProcessorArchitecture << L"\r\n"
			<< L"system.logical_processors=" << system.dwNumberOfProcessors << L"\r\n"
			<< L"system.memory_load_percent=" << memory.dwMemoryLoad << L"\r\n";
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
	}
	if ((categories & TASK_DIAGNOSTIC_APPLICATION) != 0)
	{
		output << L"application.participants=" << participantCount << L"\r\n"
			<< L"application.controller_active="
			<< (controllerActive ? L"true" : L"false") << L"\r\n";
	}
	*report = output.str();
	if (report->size() * sizeof(wchar_t) > TASK_MAXIMUM_TEXT_BYTES * sizeof(wchar_t))
	{
		report->clear();
		return HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
	}
	return S_OK;
}
}
