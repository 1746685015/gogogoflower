/*
 * File: task_audit.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Append privacy-preserving task lifecycle records to a local audit log.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TASK_AUDIT_H_
#define REMOTE_TASK_AUDIT_H_

#include <windows.h>

#include <cstdint>
#include <string>

#include "remote/relay_protocol.h"

namespace remote
{
std::wstring TaskAuditLogPath();
HRESULT AppendTaskAuditRecord(
	const std::wstring &role,
	const std::wstring &eventName,
	const RDSRelaySessionId &sessionId,
	std::uint64_t requestId,
	const std::wstring &resultName);
}

#endif // REMOTE_TASK_AUDIT_H_
