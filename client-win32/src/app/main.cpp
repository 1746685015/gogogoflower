/*
 * File: main.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Run the RDP Viewer COM availability or connection probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_viewer_probe.h"

#include <windows.h>

#include <iomanip>
#include <iostream>
#include <string>

#include "remote/com_apartment.h"

namespace
{
void PrintFailure(const wchar_t *operation, HRESULT result)
{
	std::wcerr << operation << L" failed with HRESULT 0x"
		<< std::hex << std::uppercase << static_cast<unsigned long>(result) << L"\n";
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
	{
		PrintFailure(L"CoInitializeEx", apartment.result());
		return 1;
	}

	remote::RDSViewerProbe probe;
	HRESULT result = probe.init();
	if (FAILED(result))
	{
		PrintFailure(L"CoCreateInstance(RDPViewer)", result);
		return 2;
	}

	if (argumentCount == 1)
	{
		std::wcout << L"RDP Viewer COM object is available.\n";
		return 0;
	}
	if (argumentCount != 2 || std::wstring(arguments[1]) != L"--connect-stdin")
	{
		std::wcerr << L"Usage: rdp_viewer_probe [--connect-stdin]\n";
		return 3;
	}

	std::wstring connectionString;
	if (!std::getline(std::wcin, connectionString) || connectionString.empty())
	{
		std::wcerr << L"Expected a non-empty invitation on standard input.\n";
		return 4;
	}

	result = probe.connect(connectionString);
	connectionString.clear();
	if (FAILED(result))
	{
		PrintFailure(L"IRDPSRAPIViewer::Connect", result);
		return 5;
	}

	std::wcout << L"Viewer connection request accepted. Press Enter to disconnect.\n";
	std::wstring ignored;
	std::getline(std::wcin, ignored);
	probe.disconnect();
	return 0;
}
