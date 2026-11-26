/*
 * File: file_queue_store.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Persist the unfinished file queue for an authenticated relay target.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_FILE_QUEUE_STORE_H_
#define REMOTE_FILE_QUEUE_STORE_H_

#include <windows.h>

#include <string>
#include <vector>

#include "remote/managed_files.h"

namespace remote
{
constexpr std::size_t MAXIMUM_FILE_QUEUE_JOBS = 256;

struct RDSStoredFileJob
{
	RDSFileJob job;
	bool failed = false;
};

class RDSFileQueueStore
{
public:
	RDSFileQueueStore() = default;
	~RDSFileQueueStore();
	bool open(const std::wstring &peer);
	bool load(std::vector<RDSStoredFileJob> *jobs) const;
	bool save(const std::vector<RDSStoredFileJob> &jobs) const;

private:
	RDSFileQueueStore(const RDSFileQueueStore &) = delete;
	RDSFileQueueStore &operator=(const RDSFileQueueStore &) = delete;

	std::wstring m_path;
	HANDLE m_lock = INVALID_HANDLE_VALUE;
};
}

#endif // REMOTE_FILE_QUEUE_STORE_H_
