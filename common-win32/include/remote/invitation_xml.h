/*
 * File: invitation_xml.h
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Validate RDP invitations and restrict their network endpoints to loopback.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_INVITATION_XML_H_
#define REMOTE_INVITATION_XML_H_

#include <windows.h>

#include <cstdint>
#include <string>

namespace remote
{
HRESULT RewriteInvitationForLoopback(
	const std::wstring &invitation,
	std::uint16_t port,
	std::wstring *rewritten);
HRESULT GetInvitationTcpPort(const std::wstring &invitation, std::uint16_t *port);
HRESULT GetInvitationTcpEndpoint(
	const std::wstring &invitation,
	std::wstring *address,
	std::uint16_t *port);
}

#endif // REMOTE_INVITATION_XML_H_
