/*
 * File: loopback_bridge.h
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Adapt a local RDP TCP connection to the existing bounded transport stream.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_LOOPBACK_BRIDGE_H_
#define REMOTE_LOOPBACK_BRIDGE_H_

#include <windows.h>
#include <rdpencomapi.h>

#include <cstdint>
#include <memory>
#include <string>

#include "remote/rdp_backend.h"

namespace remote
{
bool LoadRdpBackendPolicy(RDSRdpBackendPolicy *policy);
bool LoadLoopbackBackend(bool *loopback);

class RDSLoopbackBridge final
{
public:
	RDSLoopbackBridge();
	~RDSLoopbackBridge();
	HRESULT listen(IRDPSRAPITransportStream *stream);
	HRESULT connect(IRDPSRAPITransportStream *stream, std::uint16_t port);
	HRESULT connect(IRDPSRAPITransportStream *stream, const std::wstring &address, std::uint16_t port);
	void stop();
	std::uint16_t port() const;
	HRESULT result() const;
	std::uint64_t currentSendBlockedMilliseconds() const;
	std::uint64_t peakSendBlockedMilliseconds() const;
	std::uint64_t currentWriteStalledMilliseconds() const;

private:
	class RDSLoopbackBridgeData;
	RDSLoopbackBridge(const RDSLoopbackBridge &) = delete;
	RDSLoopbackBridge &operator=(const RDSLoopbackBridge &) = delete;
	std::unique_ptr<RDSLoopbackBridgeData> m_data;
};
}

#endif // REMOTE_LOOPBACK_BRIDGE_H_
