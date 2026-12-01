/*
 * File: file_transfer.h
 * Created by: Codex
 * Created on: 2026-10-31
 * Purpose: Provide streaming SHA-256 file source and resumable file sink primitives.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_FILE_TRANSFER_H_
#define REMOTE_FILE_TRANSFER_H_

#include <windows.h>

#include <cstddef>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "remote/task_protocol.h"

namespace remote
{
HRESULT ComputeFileSha256(
	const std::wstring &path,
	RDSSha256Digest *digest,
	std::uint64_t *fileSize);
HRESULT ComputeFileSha256(
	const std::wstring &path,
	const std::atomic<bool> *cancelRequested,
	RDSSha256Digest *digest,
	std::uint64_t *fileSize);
HRESULT CopyAndHashFileRange(
	HANDLE source,
	HANDLE destination,
	std::uint64_t length,
	const std::atomic<bool> *cancelRequested,
	RDSSha256Digest *digest);
bool IsSafeTransferFileName(const std::wstring &fileName);

class RDSFileSource
{
public:
	RDSFileSource();
	~RDSFileSource();

	HRESULT open(const std::wstring &path);
	HRESULT open(const std::wstring &path, const std::atomic<bool> *cancelRequested);
	void close();
	const RDSFileOffer &offer() const;
	HRESULT readChunk(
		std::uint64_t offset,
		std::size_t maximumBytes,
		RDSFileChunk *chunk) const;

private:
	class RDSFileSourceData;
	RDSFileSource(const RDSFileSource &) = delete;
	RDSFileSource &operator=(const RDSFileSource &) = delete;

	std::unique_ptr<RDSFileSourceData> m_data;
};

class RDSFileSink
{
public:
	RDSFileSink();
	~RDSFileSink();

	HRESULT prepare(
		const std::wstring &targetPath,
		const RDSFileOffer &offer,
		bool allowResume,
		bool allowOverwrite);
	HRESULT writeChunk(const RDSFileChunk &chunk);
	HRESULT finalize();
	HRESULT finalize(const std::atomic<bool> *cancelRequested);
	void cancel(bool retainPartialFile);
	std::uint64_t confirmedOffset() const;
	const std::wstring &partialPath() const;
	HRESULT lastStagingCleanupResult() const;
	const std::wstring &lastCleanupWarning() const;

private:
	class RDSFileSinkData;
	RDSFileSink(const RDSFileSink &) = delete;
	RDSFileSink &operator=(const RDSFileSink &) = delete;

	std::unique_ptr<RDSFileSinkData> m_data;
};
}

#endif // REMOTE_FILE_TRANSFER_H_
