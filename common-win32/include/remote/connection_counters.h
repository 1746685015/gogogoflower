/*
 * File: connection_counters.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Expose per-connection transport statistics to the diagnostics window.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_CONNECTION_COUNTERS_H_
#define REMOTE_CONNECTION_COUNTERS_H_

#include <cstdint>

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
	bool hasByteCounters = false;
	std::uint64_t uploadBytes = 0;
	std::uint64_t downloadBytes = 0;
	std::uint64_t lossNumerator = 0;
	std::uint64_t lossDenominator = 0;
};
}

#endif // REMOTE_CONNECTION_COUNTERS_H_
