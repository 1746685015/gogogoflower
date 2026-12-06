/*
 * File: connection_counters.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Expose per-connection transport statistics to the diagnostics window.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_CONNECTION_COUNTERS_H_
#define REMOTE_CONNECTION_COUNTERS_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace remote
{
enum class RDSConnectionTransport
{
	DisconnectedConnectionTransport = 0,
	TlsConnectionTransport,
	KcpConnectionTransport
};

struct RDSConnectionCounters
{
	RDSConnectionTransport transport = RDSConnectionTransport::DisconnectedConnectionTransport;
	int rttMilliseconds = -1;
	int sendQueueMilliseconds = -1;
	int channelRttMilliseconds = -1;
	int peakChannelRttMilliseconds = -1;
	int channelProbeWaitMilliseconds = -1;
	bool channelProbeTimedOut = false;
	int hostQueueMilliseconds = -1;
	std::size_t hostPendingKb = 0;
	std::size_t pendingReceiveBytes = 0;
	std::size_t kcpReceiveQueueBytes = 0;
	int clientBridgeBlockedMs = 0;
	bool hasViewerPaintCounter = false;
	std::uint64_t viewerPaintFrames = 0;
	bool hasByteCounters = false;
	std::uint64_t uploadBytes = 0;
	std::uint64_t downloadBytes = 0;
	std::uint64_t lossNumerator = 0;
	std::uint64_t lossDenominator = 0;
	std::wstring hostDisplaySummary;
};
}

#endif // REMOTE_CONNECTION_COUNTERS_H_
