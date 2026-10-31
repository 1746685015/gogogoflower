/*
 * File: file_task_controller.cpp
 * Created by: Codex
 * Created on: 2026-11-01
 * Purpose: Implement Relay file offers, approval, chunks, acknowledgements, resume, and verification.
 * SPDX-License-Identifier: MIT
 */

#include "remote/file_task_controller.h"

#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"

namespace
{
bool AutoApproveTasks()
{
	std::array<wchar_t, 8> value = {};
	const DWORD length = GetEnvironmentVariableW(
		L"RDS_TASK_AUTO_APPROVE",
		value.data(),
		static_cast<DWORD>(value.size()));
	return length == 1 && value[0] == L'1';
}

std::wstring AutomaticReceivePath(const remote::RDSFileOffer &offer)
{
	std::array<wchar_t, 32768> configured = {};
	const DWORD configuredLength = GetEnvironmentVariableW(
		L"RDS_TASK_RECEIVE_DIRECTORY",
		configured.data(),
		static_cast<DWORD>(configured.size()));
	std::wstring directory;
	if (configuredLength > 0 && configuredLength < configured.size())
		directory.assign(configured.data(), configuredLength);
	else
	{
		std::array<wchar_t, MAX_PATH> temporary = {};
		if (GetTempPathW(static_cast<DWORD>(temporary.size()), temporary.data()) == 0)
			return std::wstring();
		directory = std::wstring(temporary.data()) + L"RemoteDesktopCourseProject";
	}
	if (!CreateDirectoryW(directory.c_str(), nullptr)
		&& GetLastError() != ERROR_ALREADY_EXISTS)
		return std::wstring();
	return directory + L"\\received-" + offer.fileName;
}
}

namespace remote
{
RDSFileTaskController::RDSFileTaskController(
	const std::wstring &auditRole,
	bool serverSide)
	: m_auditRole(auditRole)
	, m_owner(nullptr)
	, m_connection(nullptr)
	, m_sessionId()
	, m_nextRequestId((serverSide ? (1ULL << 63U) : 0ULL) | GetTickCount64())
	, m_source()
	, m_sink()
	, m_senderWorker()
	, m_stopRequested(false)
	, m_senderRequestId(0)
	, m_senderConfirmedOffset(0)
	, m_receiverRequestId(0)
	, m_receiverOffer()
{
	if (m_nextRequestId == 0)
		m_nextRequestId = 1;
}

RDSFileTaskController::~RDSFileTaskController()
{
	stop();
}

void RDSFileTaskController::initialize(
	HWND owner,
	RDSRelayConnection *connection,
	const RDSRelaySessionId &sessionId)
{
	stop();
	m_owner = owner;
	m_connection = connection;
	m_sessionId = sessionId;
	m_stopRequested.store(false);
}

void RDSFileTaskController::stop()
{
	m_stopRequested.store(true);
	if (m_senderWorker.joinable())
		m_senderWorker.join();
	m_sink.cancel(true);
	m_source.close();
	m_connection = nullptr;
	m_sessionId = RDSRelaySessionId();
	m_senderRequestId = 0;
	m_senderConfirmedOffset = 0;
	m_receiverRequestId = 0;
	m_receiverOffer = RDSFileOffer();
}

HRESULT RDSFileTaskController::offerFile(
	const std::wstring &path,
	std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_senderRequestId != 0)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	HRESULT result = m_source.open(path);
	if (FAILED(result))
		return result;
	std::vector<std::uint8_t> payload;
	if (EncodeFileOffer(m_source.offer(), &payload)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	const std::uint64_t requestId = ++m_nextRequestId;
	const int sendResult = m_connection->sendTaskMessage(
		RDSRelayMessageType::FileOfferRelayMessageType,
		requestId,
		m_sessionId,
		payload);
	if (sendResult != ERROR_SUCCESS)
		return HRESULT_FROM_WIN32(sendResult);
	m_senderRequestId = requestId;
	m_senderConfirmedOffset = 0;
	*status = L"File offered: " + m_source.offer().fileName
		+ L" (" + std::to_wstring(m_source.offer().fileSize) + L" bytes); receiver approval required.";
	AppendTaskAuditRecord(m_auditRole, L"file-offered", m_sessionId, requestId, L"pending");
	return S_OK;
}

HRESULT RDSFileTaskController::handleMessage(
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const std::vector<std::uint8_t> &payload,
	std::wstring *status)
{
	if (status == nullptr || m_connection == nullptr || requestId == 0)
		return E_INVALIDARG;
	if (messageType == RDSRelayMessageType::FileOfferRelayMessageType)
	{
		RDSFileOffer offer;
		if (DecodeFileOffer(payload, &offer)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| !IsSafeTransferFileName(offer.fileName))
			return sendCancel(requestId, L"invalid file offer");
		if (m_receiverRequestId == requestId)
		{
			std::vector<std::uint8_t> offsetPayload;
			EncodeTaskOffset(m_sink.confirmedOffset(), &offsetPayload);
			const int resendResult = m_connection->sendTaskMessage(
				RDSRelayMessageType::FileAcceptRelayMessageType,
				requestId,
				m_sessionId,
				offsetPayload);
			*status = L"Duplicate file offer resumed from the last confirmed offset.";
			return resendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(resendResult);
		}
		if (m_receiverRequestId != 0)
			return sendCancel(requestId, L"another incoming file task is active");
		const std::wstring targetPath = chooseTargetPath(offer);
		if (targetPath.empty())
		{
			*status = L"Incoming file was denied by the local user.";
			return sendCancel(requestId, L"receiver denied the file offer");
		}
		HRESULT result = m_sink.prepare(targetPath, offer, true, true);
		if (FAILED(result))
			return sendCancel(requestId, L"receiver could not prepare the target file");
		m_receiverRequestId = requestId;
		m_receiverOffer = offer;
		std::vector<std::uint8_t> offsetPayload;
		EncodeTaskOffset(m_sink.confirmedOffset(), &offsetPayload);
		const int sendResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::FileAcceptRelayMessageType,
			requestId,
			m_sessionId,
			offsetPayload);
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		*status = L"Incoming file approved; transfer resumes at offset "
			+ std::to_wstring(m_sink.confirmedOffset()) + L".";
		AppendTaskAuditRecord(m_auditRole, L"file-accepted", m_sessionId, requestId, L"running");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileAcceptRelayMessageType)
	{
		std::uint64_t offset = 0;
		if (requestId != m_senderRequestId
			|| DecodeTaskOffset(payload, &offset)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| offset > m_source.offer().fileSize)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		if (m_senderWorker.joinable())
			m_senderWorker.join();
		m_stopRequested.store(false);
		m_senderWorker = std::thread(&RDSFileTaskController::sendFileWorker, this, requestId, offset);
		*status = L"Receiver approved the file; streaming from offset " + std::to_wstring(offset) + L".";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileChunkRelayMessageType)
	{
		RDSFileChunk chunk;
		if (requestId != m_receiverRequestId
			|| DecodeFileChunk(payload, &chunk)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		const HRESULT result = m_sink.writeChunk(chunk);
		if (FAILED(result))
		{
			sendCancel(requestId, L"invalid chunk offset or write failure");
			return result;
		}
		std::vector<std::uint8_t> offsetPayload;
		EncodeTaskOffset(m_sink.confirmedOffset(), &offsetPayload);
		const int sendResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::FileAckRelayMessageType,
			requestId,
			m_sessionId,
			offsetPayload);
		return sendResult == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(sendResult);
	}
	if (messageType == RDSRelayMessageType::FileAckRelayMessageType)
	{
		std::uint64_t offset = 0;
		if (requestId != m_senderRequestId
			|| DecodeTaskOffset(payload, &offset)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| offset > m_source.offer().fileSize)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_senderConfirmedOffset = (std::max)(m_senderConfirmedOffset, offset);
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileFinishRelayMessageType)
	{
		if (requestId != m_receiverRequestId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		const HRESULT result = m_sink.finalize();
		const bool verified = SUCCEEDED(result);
		std::vector<std::uint8_t> verifyPayload;
		EncodeFileVerification(verified, m_receiverOffer.sha256, &verifyPayload);
		m_connection->sendTaskMessage(
			RDSRelayMessageType::FileVerifyRelayMessageType,
			requestId,
			m_sessionId,
			verifyPayload);
		*status = verified
			? L"Incoming file committed after SHA-256 verification."
			: L"Incoming file failed SHA-256 verification; partial data was retained.";
		AppendTaskAuditRecord(
			m_auditRole,
			L"file-verified",
			m_sessionId,
			requestId,
			verified ? L"verified" : L"failed");
		m_receiverRequestId = 0;
		m_receiverOffer = RDSFileOffer();
		return result;
	}
	if (messageType == RDSRelayMessageType::FileVerifyRelayMessageType)
	{
		bool verified = false;
		RDSSha256Digest digest = {};
		if (requestId != m_senderRequestId
			|| DecodeFileVerification(payload, &verified, &digest)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		verified = verified && digest == m_source.offer().sha256;
		*status = verified
			? L"Receiver verified the complete file with SHA-256."
			: L"Receiver reported a file verification failure.";
		AppendTaskAuditRecord(
			m_auditRole,
			L"file-complete",
			m_sessionId,
			requestId,
			verified ? L"verified" : L"failed");
		m_senderRequestId = 0;
		m_source.close();
		return verified ? S_OK : HRESULT_FROM_WIN32(ERROR_CRC);
	}
	if (messageType == RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == RDSRelayMessageType::TaskErrorRelayMessageType)
	{
		std::wstring reason;
		DecodeTaskText(payload, &reason);
		if (requestId == m_senderRequestId)
		{
			m_stopRequested.store(true);
			if (m_senderWorker.joinable())
				m_senderWorker.join();
			m_senderRequestId = 0;
			m_source.close();
		}
		if (requestId == m_receiverRequestId)
		{
			m_sink.cancel(true);
			m_receiverRequestId = 0;
		}
		*status = L"File task cancelled: " + reason;
		AppendTaskAuditRecord(m_auditRole, L"file-cancelled", m_sessionId, requestId, L"cancelled");
		return S_OK;
	}
	return E_NOTIMPL;
}

std::wstring RDSFileTaskController::chooseTargetPath(const RDSFileOffer &offer) const
{
	if (AutoApproveTasks())
		return AutomaticReceivePath(offer);
	std::vector<wchar_t> path(32768, L'\0');
	if (offer.fileName.size() >= path.size())
		return std::wstring();
	std::copy(offer.fileName.begin(), offer.fileName.end(), path.begin());
	OPENFILENAMEW dialog = {};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = m_owner;
	dialog.lpstrFile = path.data();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.lpstrFilter = L"All files\0*.*\0\0";
	dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	dialog.lpstrTitle = L"Approve incoming file and choose its destination";
	return GetSaveFileNameW(&dialog) ? std::wstring(path.data()) : std::wstring();
}

void RDSFileTaskController::sendFileWorker(
	std::uint64_t requestId,
	std::uint64_t offset)
{
	while (!m_stopRequested.load() && offset < m_source.offer().fileSize)
	{
		RDSFileChunk chunk;
		if (FAILED(m_source.readChunk(offset, TASK_MAXIMUM_FILE_CHUNK_BYTES, &chunk)))
		{
			sendCancel(requestId, L"source file read failed");
			return;
		}
		std::vector<std::uint8_t> payload;
		if (EncodeFileChunk(chunk, &payload)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| m_connection->sendTaskMessage(
				RDSRelayMessageType::FileChunkRelayMessageType,
				requestId,
				m_sessionId,
				payload) != ERROR_SUCCESS)
		{
			return;
		}
		offset += chunk.data.size();
		Sleep(1);
	}
	if (!m_stopRequested.load())
	{
		m_connection->sendTaskMessage(
			RDSRelayMessageType::FileFinishRelayMessageType,
			requestId,
			m_sessionId,
			{});
	}
}

HRESULT RDSFileTaskController::sendCancel(
	std::uint64_t requestId,
	const std::wstring &reason)
{
	std::vector<std::uint8_t> payload;
	if (EncodeTaskText(reason, &payload)
		!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return E_INVALIDARG;
	const int result = m_connection->sendTaskMessage(
		RDSRelayMessageType::FileCancelRelayMessageType,
		requestId,
		m_sessionId,
		payload);
	return result == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(result);
}
}
