/*
 * File: rdp_loopback_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify a local RDP Sharing invitation can be passed to the Viewer API.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <iomanip>
#include <iostream>
#include <string>

#include "rdp/rdp_sharing_probe.h"
#include "rdp/rdp_viewer_probe.h"
#include "remote/com_apartment.h"

namespace
{
void PrintFailure(const wchar_t *operation, HRESULT result)
{
	std::wcerr << operation << L" failed with HRESULT 0x"
		<< std::hex << std::uppercase << static_cast<unsigned long>(result) << L"\n";
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr || value->empty())
		return;

	SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
	value->clear();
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

	remote::RDSSharingProbe sharingProbe;
	HRESULT result = sharingProbe.init();
	if (FAILED(result))
	{
		PrintFailure(L"CoCreateInstance(RDPSession)", result);
		return 2;
	}
	result = sharingProbe.open();
	if (FAILED(result))
	{
		PrintFailure(L"IRDPSRAPISharingSession::Open", result);
		return 3;
	}

	std::wstring connectionString;
	result = sharingProbe.createInvitation(&connectionString);
	if (FAILED(result))
	{
		PrintFailure(L"CreateInvitation", result);
		return 4;
	}

	remote::RDSViewerProbe viewerProbe;
	result = viewerProbe.init();
	if (FAILED(result))
	{
		ClearSensitiveString(&connectionString);
		PrintFailure(L"CoCreateInstance(RDPViewer)", result);
		return 5;
	}

	result = viewerProbe.connect(connectionString);
	ClearSensitiveString(&connectionString);
	if (FAILED(result))
	{
		PrintFailure(L"IRDPSRAPIViewer::Connect", result);
		return 6;
	}

	viewerProbe.disconnect();
	sharingProbe.close();
	std::wcout << L"RDP Viewer accepted a local invitation; the credential was not logged.\n";
	return 0;
}
