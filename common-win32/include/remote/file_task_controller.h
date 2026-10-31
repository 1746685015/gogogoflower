/*
 * File: file_task_controller.h
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Coordinate one resumable bidirectional file task per Relay participant.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_FILE_TASK_CONTROLLER_H_
#define REMOTE_FILE_TASK_CONTROLLER_H_

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "remote/file_transfer.h"
#include "remote/relay_connection.h"

namespace remote
{
class RDSFileTaskController
{
public:
	RDSFileTaskController(const std::wstring &auditRole, bool serverSide);
	~RDSFileTaskController();

	void initialize(
		HWND owner,
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId);
	void stop();
	HRESULT offerFile(const std::wstring &path, std::wstring *status);
	HRESULT handleMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status);

private:
	RDSFileTaskController(const RDSFileTaskController &) = delete;
	RDSFileTaskController &operator=(const RDSFileTaskController &) = delete;

	std::wstring chooseTargetPath(const RDSFileOffer &offer) const;
	void sendFileWorker(std::uint64_t requestId, std::uint64_t offset);
	HRESULT sendCancel(std::uint64_t requestId, const std::wstring &reason);

	std::wstring m_auditRole;
	HWND m_owner;
	RDSRelayConnection *m_connection;
	RDSRelaySessionId m_sessionId;
	std::uint64_t m_nextRequestId;
	RDSFileSource m_source;
	RDSFileSink m_sink;
	std::thread m_senderWorker;
	std::atomic<bool> m_stopRequested;
	std::uint64_t m_senderRequestId;
	std::uint64_t m_senderConfirmedOffset;
	std::uint64_t m_receiverRequestId;
	RDSFileOffer m_receiverOffer;
};
}

#endif // REMOTE_FILE_TASK_CONTROLLER_H_
