/*
 * File: rdp_backend.h
 * Created by: Codex
 * Created on: 2026-11-23
 * Purpose: Describe the allowed and selected RDP connection backends.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RDP_BACKEND_H_
#define REMOTE_RDP_BACKEND_H_

#include <cstdint>

namespace remote
{
enum class RDSRdpBackend : std::uint8_t
{
	UnspecifiedRdpBackend = 0,
	DirectRdpBackend = 1,
	LoopbackRdpBackend = 2,
	FilesOnlyRdpBackend = 3
};

enum class RDSRdpBackendPolicy : std::uint8_t
{
	LegacyRdpBackendPolicy = 0,
	DirectOnlyRdpBackendPolicy = 1,
	LoopbackOnlyRdpBackendPolicy = 2,
	AutomaticRdpBackendPolicy = 3,
	FilesOnlyRdpBackendPolicy = 4
};
}

#endif // REMOTE_RDP_BACKEND_H_
