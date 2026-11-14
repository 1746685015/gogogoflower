/*
 * File: invitation_xml_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Reject unsafe invitation XML and retain authentication while replacing endpoints.
 * SPDX-License-Identifier: MIT
 */

#include "remote/invitation_xml.h"

#include <objbase.h>

#include <iostream>
#include <vector>

#include "remote/com_apartment.h"

int main()
{
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!apartment.isInitialized())
		return 1;
	const std::wstring valid = L"<E><A ID='fixture&amp;identity'/><C><T ID='1' SID='native-metadata'>"
		L"<L N='192.0.2.1' P='40000'/><L N='::1' P='40000'/></T>"
		L"<T ID='2'><L N='192.0.2.2' P='50000'/></T></C></E>";
	std::wstring output;
	std::wstring address;
	std::uint16_t port = 0;
	const std::wstring multiplePorts = L"<E><A/><C><T ID='1'>"
		L"<L N='::1' P='40001'/><L N='192.0.2.1' P='40002'/></T></C></E>";
	if (FAILED(remote::GetInvitationTcpEndpoint(multiplePorts, &address, &port))
		|| address != L"192.0.2.1" || port != 40002
		|| FAILED(remote::RewriteInvitationForLoopback(multiplePorts, 41234, &output)))
	{
		return 2;
	}
	const std::wstring nested = L"<E><A ID='fixture'><C><T ID='1'><L N='::1' P='40000'/></T></C></A></E>";
	if (FAILED(remote::GetInvitationTcpPort(nested, &port)) || port != 40000
		|| FAILED(remote::RewriteInvitationForLoopback(nested, 41234, &output)))
	{
		return 2;
	}
	if (FAILED(remote::GetInvitationTcpPort(valid, &port)) || port != 40000
		|| FAILED(remote::RewriteInvitationForLoopback(valid, 41234, &output))
		|| FAILED(remote::GetInvitationTcpPort(output, &port)) || port != 41234
		|| output.find(L"fixture&amp;identity") == std::wstring::npos
		|| output.find(L"native-metadata") == std::wstring::npos
		|| output.find(L"127.0.0.1") == std::wstring::npos
		|| output.find(L"192.0.2.") != std::wstring::npos || output.find(L"::1") != std::wstring::npos)
	{
		std::cerr << "Invitation rewrite failed.\n";
		return 2;
	}
	const std::vector<std::wstring> invalid = {
		L"", L"<E/>", L"<E><A/><C><T ID='1'/></C></E>",
		L"<!DOCTYPE E [<!ENTITY x SYSTEM 'file:///invalid'>]><E>&x;</E>",
		L"<E><A/><C/><C/></E>",
		L"<E><A/><C><T ID='1'><L N='x' P='0'/></T></C></E>",
		L"<E><A/><C><T ID='1'><L P='65536'/></T></C></E>",
		L"<E><A/><C><T ID='1'><L P='1'/><L P='2'/></T></C></E>",
		L"<E><A/><C><T ID='1'><L P='1'/></T><T ID='1'><L P='1'/></T></C></E>",
		L"<E><A/><C><T ID='1'><L P='1'/></T></C><X><L P='2'/></X></E>",
		L"<E xmlns='untrusted'><A/><C><T ID='1'><L P='1'/></T></C></E>",
		std::wstring(65537, L'x')
	};
	for (const auto &text : invalid)
	{
		if (SUCCEEDED(remote::RewriteInvitationForLoopback(text, 41234, &output)))
		{
			std::cerr << "Invalid invitation was accepted.\n";
			return 3;
		}
	}
	std::cout << "Invitation XML tests passed.\n";
	return 0;
}
