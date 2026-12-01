/*
 * File: persistent_config.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Store opt-in pairing configuration in Windows Credential Manager.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_PERSISTENT_CONFIG_H_
#define REMOTE_PERSISTENT_CONFIG_H_

#include <windows.h>

#include <cstdint>
#include <string>

namespace remote
{
struct RDSPersistentConnection
{
	RDSPersistentConnection();

	std::wstring address;
	std::uint16_t port;
	std::wstring pairingKey;
};

HRESULT SavePersistentConnection(
	bool serverRole,
	const RDSPersistentConnection &connection);
HRESULT LoadPersistentConnection(
	bool serverRole,
	RDSPersistentConnection *connection);
HRESULT DeletePersistentConnection(bool serverRole);

enum class RDSLoginStartupTarget
{
	ServerLoginStartupTarget,
	DesktopLoginStartupTarget
};

HRESULT SetLoginStartupEnabled(RDSLoginStartupTarget target, bool enabled);
bool IsLoginStartupEnabled(RDSLoginStartupTarget target);

HRESULT SaveBackupStorageDirectory(const std::wstring &directory);
std::wstring LoadBackupStorageDirectory();
}

#endif // REMOTE_PERSISTENT_CONFIG_H_
