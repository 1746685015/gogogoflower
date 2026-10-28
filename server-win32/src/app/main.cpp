/*
 * File: main.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Run the RDP Sharing host feasibility probe.
 * SPDX-License-Identifier: MIT
 */

#include "rdp/rdp_sharing_probe.h"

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

int wmain()
{
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
	{
		PrintFailure(L"CoInitializeEx", apartment.result());
		return 1;
	}

	remote::RDSSharingProbe probe;
	HRESULT result = probe.init();
	if (FAILED(result))
	{
		PrintFailure(L"CoCreateInstance(RDPSession)", result);
		return 2;
	}

	result = probe.open();
	if (FAILED(result))
	{
		PrintFailure(L"IRDPSRAPISharingSession::Open", result);
		return 3;
	}

	std::wstring connectionString;
	result = probe.createInvitation(&connectionString);
	if (FAILED(result))
	{
		PrintFailure(L"CreateInvitation", result);
		return 4;
	}
	if (connectionString.empty())
	{
		std::wcerr << L"CreateInvitation returned an empty connection string.\n";
		return 5;
	}

	// The invitation is deliberately not printed because it is a session credential.
	std::wcout << L"RDP Sharing session opened and a non-empty invitation was created.\n";
	probe.close();
	return 0;
}
