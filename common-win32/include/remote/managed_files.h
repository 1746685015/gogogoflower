/*
 * File: managed_files.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Describe queued transfers and expose progress without parsing UI messages.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_MANAGED_FILES_H_
#define REMOTE_MANAGED_FILES_H_

#include <cstdint>
#include <string>

namespace remote
{
struct RDSFileJob
{
	bool upload = false;
	bool directory = false;
	std::wstring source;
	std::wstring destination;
	std::wstring scope;
};

enum class RDSFileProgressState
{
	IdleFileProgressState = 0,
	WaitingFileProgressState,
	TransferringFileProgressState,
	CompletedFileProgressState,
	FailedFileProgressState
};

struct RDSFileProgress
{
	std::uint64_t requestId = 0;
	std::uint64_t confirmedBytes = 0;
	std::uint64_t totalBytes = 0;
	RDSFileProgressState state = RDSFileProgressState::IdleFileProgressState;
	std::wstring error;
};
}

#endif // REMOTE_MANAGED_FILES_H_
