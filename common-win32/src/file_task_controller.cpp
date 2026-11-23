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
#include <chrono>
#include <string>
#include <system_error>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"

#if defined(RDS_FILE_TASK_TEST_FIXTURE)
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
#endif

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
	, m_senderSubmittedOffset(0)
	, m_senderError(ERROR_SUCCESS)
	, m_reportedOffset(0)
	, m_receiverRequestId(0)
	, m_receiverOffer()
	, m_receiverAwaitingApproval(false)
	, m_preparationWorker()
	, m_preparationDone(false)
	, m_sourceReady(false)
	, m_preparationStage(RDSPreparationStage::IdlePreparationStage)
	, m_preparationResult(S_OK)
	, m_preparationPath()
	, m_backupRoot()
	, m_backupSummary()
	, m_cancelledRequests()
	, m_receiverWorker()
	, m_receiverMutex()
	, m_receiveAvailable()
	, m_receiveQueue()
	, m_receiveQueuedBytes(0)
	, m_receiveFinishRequested(false)
	, m_receiverStopping(false)
	, m_receiverDone(false)
	, m_receiverConfirmedOffset(0)
	, m_receiverResult(S_OK)
	, m_receiverVerified(false)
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
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	if (m_senderWorker.joinable())
		m_senderWorker.join();
	stopReceiver();
	m_sink.cancel(true);
	m_source.close();
	m_connection = nullptr;
	m_sessionId = RDSRelaySessionId();
	m_senderRequestId = 0;
	m_senderConfirmedOffset = 0;
	m_senderSubmittedOffset.store(0);
	m_senderError.store(ERROR_SUCCESS);
	m_receiverRequestId = 0;
	m_receiverOffer = RDSFileOffer();
	m_receiverAwaitingApproval = false;
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
	m_sourceReady.store(false);
	m_preparationPath.clear();
	m_backupRoot.clear();
	m_cancelledRequests.clear();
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
	if (path.empty())
		return E_INVALIDARG;
	const std::uint64_t requestId = ++m_nextRequestId;
	m_senderRequestId = requestId;
	m_senderConfirmedOffset = 0;
	m_senderSubmittedOffset.store(0);
	m_preparationPath = path;
	m_backupRoot.clear();
	*status = L"Preparing file and computing SHA-256 in the background. File / Cancel transfer stops this task.";
	return startPreparation(false);
}

HRESULT RDSFileTaskController::offerBackup(
	const std::wstring &source, const std::wstring &archive, std::wstring *status)
{
	if (status == nullptr || source.empty() || archive.empty())
		return E_INVALIDARG;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_senderRequestId != 0)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	m_preparationPath = archive;
	m_backupRoot = source;
	m_senderRequestId = ++m_nextRequestId;
	m_senderConfirmedOffset = 0;
	m_senderSubmittedOffset.store(0);
	*status = L"Scanning the selected backup folder. The size estimate will be shown for approval.";
	return startPreparation(true);
}

HRESULT RDSFileTaskController::startPreparation(bool scan)
{
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	m_stopRequested.store(false);
	m_preparationDone.store(false);
	m_sourceReady.store(false);
	m_preparationResult = E_PENDING;
	m_preparationStage = scan ? RDSPreparationStage::ScanningPreparationStage : RDSPreparationStage::OfferingPreparationStage;
	try
	{
		m_preparationWorker = std::thread(&RDSFileTaskController::prepareFileWorker, this, scan, m_senderRequestId);
	}
	catch (const std::system_error &)
	{
		m_preparationStage = RDSPreparationStage::IdlePreparationStage;
		m_senderRequestId = 0;
		return E_OUTOFMEMORY;
	}
	return S_OK;
}

void RDSFileTaskController::prepareFileWorker(bool scan, std::uint64_t requestId)
{
	try
	{
		HRESULT result = S_OK;
		if (scan)
		{
			result = InspectBackupScope(m_backupRoot, &m_stopRequested, &m_backupSummary);
		}
		else
		{
			if (!m_backupRoot.empty())
				result = CreateBackupArchive(m_backupRoot, m_preparationPath, &m_stopRequested, &m_backupSummary);
			if (SUCCEEDED(result))
				result = m_source.open(m_preparationPath, &m_stopRequested);
			std::vector<std::uint8_t> payload;
			if (SUCCEEDED(result) && EncodeFileOffer(m_source.offer(), &payload)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult)
			{
				result = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
			}
			if (SUCCEEDED(result) && !m_stopRequested.load())
			{
				m_sourceReady.store(true);
				result = HRESULT_FROM_WIN32(m_connection->sendTaskMessage(
					RDSRelayMessageType::FileOfferRelayMessageType, requestId, m_sessionId, payload));
			}
			else if (SUCCEEDED(result))
			{
				result = HRESULT_FROM_WIN32(ERROR_CANCELLED);
			}
		}
		m_preparationResult = result;
	}
	catch (const std::bad_alloc &)
	{
		m_preparationResult = E_OUTOFMEMORY;
	}
	m_preparationDone.store(true);
}

HRESULT RDSFileTaskController::pollPreparation(std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	const HRESULT received = pollReceiver(status);
	if (received != S_FALSE)
		return received;
	const int senderError = m_senderError.exchange(ERROR_SUCCESS);
	if (senderError != ERROR_SUCCESS)
	{
		if (m_senderWorker.joinable())
			m_senderWorker.join();
		m_senderRequestId = 0;
		m_source.close();
		*status = L"File transmission stopped with error " + std::to_wstring(senderError) + L".";
		return HRESULT_FROM_WIN32(senderError);
	}
	if (m_preparationStage == RDSPreparationStage::IdlePreparationStage)
	{
		const auto confirmed = m_senderConfirmedOffset.load();
		if (m_senderRequestId != 0 && m_senderWorker.joinable() && confirmed != m_reportedOffset)
		{
			m_reportedOffset = confirmed;
			*status = L"File upload confirmed " + std::to_wstring(confirmed) + L"/"
				+ std::to_wstring(m_source.offer().fileSize) + L" bytes, in flight "
				+ std::to_wstring(pendingWriteBytes()) + L" bytes.";
			return S_OK;
		}
		return S_FALSE;
	}
	if (!m_preparationDone.load())
		return S_FALSE;
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	const auto stage = m_preparationStage;
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
	if (FAILED(m_preparationResult))
	{
		m_senderRequestId = 0;
		m_source.close();
		*status = L"File preparation failed. Error " + std::to_wstring(static_cast<unsigned long>(m_preparationResult));
		return m_preparationResult;
	}
	if (stage == RDSPreparationStage::ScanningPreparationStage)
	{
		RDSRelayConnection *const connection = m_connection;
		const auto sessionId = m_sessionId;
		const auto requestId = m_senderRequestId;
		const std::wstring prompt = L"Create and upload a backup of this selected folder?\n\n"
			+ m_backupRoot + L"\n\nFiles: " + std::to_wstring(m_backupSummary.fileCount)
			+ L"\nContent bytes: " + std::to_wstring(m_backupSummary.contentBytes)
			+ L"\n\nArchive: " + m_preparationPath;
		const bool approved =
#if defined(RDS_FILE_TASK_TEST_FIXTURE)
			AutoApproveTasks() ||
#endif
			MessageBoxW(m_owner, prompt.c_str(), L"Approve backup upload",
				MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
		if (m_connection != connection || m_sessionId != sessionId || m_senderRequestId != requestId
			|| m_stopRequested.load())
		{
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		}
		if (!approved)
		{
			m_senderRequestId = 0;
			*status = L"Backup cancelled before packaging.";
			return S_OK;
		}
		*status = L"Creating the approved backup in the background. File / Cancel transfer stops this task.";
		return startPreparation(false);
	}
	*status = L"File offered: " + m_source.offer().fileName + L" ("
		+ std::to_wstring(m_source.offer().fileSize) + L" bytes); receiver approval required.";
	AppendTaskAuditRecord(m_auditRole, L"file-offered", m_sessionId, m_senderRequestId, L"pending");
	return S_OK;
}

HRESULT RDSFileTaskController::cancel(std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	m_stopRequested.store(true);
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	if (m_senderWorker.joinable())
		m_senderWorker.join();
	stopReceiver();
	if (m_connection != nullptr)
	{
		if (m_senderRequestId != 0 && m_sourceReady.load())
			sendCancel(m_senderRequestId, L"cancelled by the local user");
		if (m_receiverRequestId != 0)
			sendCancel(m_receiverRequestId, L"cancelled by the local user");
	}
	for (const auto requestId : {m_senderRequestId, m_receiverRequestId})
	{
		if (requestId != 0)
			m_cancelledRequests.push_back(requestId);
	}
	while (m_cancelledRequests.size() > 32)
		m_cancelledRequests.pop_front();
	m_source.close();
	m_sink.cancel(true);
	m_senderRequestId = 0;
	m_receiverRequestId = 0;
	m_senderSubmittedOffset.store(0);
	m_senderConfirmedOffset.store(0);
	m_senderError.store(ERROR_SUCCESS);
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
	m_receiverAwaitingApproval = false;
	m_sourceReady.store(false);
	*status = L"File and backup tasks cancelled. Resumable incoming partial files were retained.";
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
	if (std::find(m_cancelledRequests.begin(), m_cancelledRequests.end(), requestId) != m_cancelledRequests.end())
		return S_FALSE;
	if (m_receiverDone.load())
	{
		const HRESULT received = pollReceiver(status);
		if (FAILED(received))
			return received;
	}
	if (messageType == RDSRelayMessageType::FileOfferRelayMessageType)
	{
		RDSFileOffer offer;
		if (DecodeFileOffer(payload, &offer)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| !IsSafeTransferFileName(offer.fileName))
			return sendCancel(requestId, L"invalid file offer");
		if (m_receiverRequestId == requestId)
		{
			if (m_receiverAwaitingApproval)
				return S_FALSE;
			std::vector<std::uint8_t> offsetPayload;
			EncodeTaskOffset(m_receiverConfirmedOffset.load(), &offsetPayload);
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
		RDSRelayConnection *const connection = m_connection;
		const auto sessionId = m_sessionId;
		m_receiverRequestId = requestId;
		m_receiverAwaitingApproval = true;
		bool overwriteApproved = false;
		const std::wstring targetPath = chooseTargetPath(offer, &overwriteApproved);
		if (m_connection != connection || m_sessionId != sessionId || m_receiverRequestId != requestId)
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		m_receiverAwaitingApproval = false;
		if (targetPath.empty())
		{
			m_receiverRequestId = 0;
			*status = L"Incoming file was denied by the local user.";
			return sendCancel(requestId, L"receiver denied the file offer");
		}
		HRESULT result = m_sink.prepare(targetPath, offer, true, overwriteApproved);
		if (FAILED(result))
		{
			m_receiverRequestId = 0;
			return sendCancel(requestId, L"receiver could not prepare the target file");
		}
		m_receiverRequestId = requestId;
		m_receiverOffer = offer;
		m_receiverConfirmedOffset.store(m_sink.confirmedOffset());
		m_receiverStopping.store(false);
		m_receiverDone.store(false);
		m_receiverResult = S_OK;
		m_receiverVerified = false;
		{
			std::lock_guard<std::mutex> lock(m_receiverMutex);
			m_receiveFinishRequested = false;
		}
		try
		{
			m_receiverWorker = std::thread(&RDSFileTaskController::receiveFileWorker, this, requestId, offer);
		}
		catch (const std::system_error &)
		{
			m_sink.cancel(true);
			m_receiverRequestId = 0;
			return E_OUTOFMEMORY;
		}
		std::vector<std::uint8_t> offsetPayload;
		EncodeTaskOffset(m_receiverConfirmedOffset.load(), &offsetPayload);
		const int sendResult = m_connection->sendTaskMessage(
			RDSRelayMessageType::FileAcceptRelayMessageType,
			requestId,
			m_sessionId,
			offsetPayload);
		if (sendResult != ERROR_SUCCESS)
			return HRESULT_FROM_WIN32(sendResult);
		*status = L"Incoming file approved; transfer resumes at offset "
			+ std::to_wstring(m_receiverConfirmedOffset.load()) + L".";
		AppendTaskAuditRecord(m_auditRole, L"file-accepted", m_sessionId, requestId, L"running");
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileAcceptRelayMessageType)
	{
		if (requestId == m_senderRequestId && m_preparationStage != RDSPreparationStage::IdlePreparationStage)
		{
			if (!m_sourceReady.load())
				return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
			if (m_preparationWorker.joinable())
				m_preparationWorker.join();
			const HRESULT prepared = pollPreparation(status);
			if (FAILED(prepared))
				return prepared;
		}
		std::uint64_t offset = 0;
		if (requestId != m_senderRequestId
			|| DecodeTaskOffset(payload, &offset)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| offset > m_source.offer().fileSize)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		if (m_senderWorker.joinable())
			return offset <= m_senderSubmittedOffset.load() ? S_FALSE : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_senderConfirmedOffset.store(offset);
		m_reportedOffset = offset;
		m_senderSubmittedOffset.store(offset);
		m_senderError.store(ERROR_SUCCESS);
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
		bool full = false;
		{
			std::lock_guard<std::mutex> lock(m_receiverMutex);
			full = m_receiveFinishRequested || chunk.data.size() > 512U * 1024U - m_receiveQueuedBytes;
			if (!full)
			{
				m_receiveQueuedBytes += chunk.data.size();
				m_receiveQueue.push_back(std::move(chunk));
			}
		}
		if (full)
		{
			stopReceiver();
			m_sink.cancel(true);
			m_receiverRequestId = 0;
			return sendCancel(requestId, L"receiver queue capacity reached or transfer already finished");
		}
		m_receiveAvailable.notify_one();
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileAckRelayMessageType)
	{
		std::uint64_t offset = 0;
		if (requestId != m_senderRequestId
			|| DecodeTaskOffset(payload, &offset)
				!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| offset > m_senderSubmittedOffset.load())
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		m_senderConfirmedOffset.store((std::max)(m_senderConfirmedOffset.load(), offset));
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileFinishRelayMessageType)
	{
		if (requestId != m_receiverRequestId)
			return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
		{
			std::lock_guard<std::mutex> lock(m_receiverMutex);
			if (m_receiveFinishRequested)
				return S_FALSE;
			m_receiveFinishRequested = true;
		}
		m_receiveAvailable.notify_one();
		*status = L"Verifying the complete incoming file in the background.";
		return S_OK;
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
		if (m_senderWorker.joinable())
			m_senderWorker.join();
		m_source.close();
		return verified ? S_OK : HRESULT_FROM_WIN32(ERROR_CRC);
	}
	if (messageType == RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == RDSRelayMessageType::TaskErrorRelayMessageType)
	{
		m_cancelledRequests.push_back(requestId);
		if (m_cancelledRequests.size() > 32)
			m_cancelledRequests.pop_front();
		std::wstring reason;
		DecodeTaskText(payload, &reason);
		if (requestId == m_senderRequestId)
		{
			m_stopRequested.store(true);
			if (m_preparationWorker.joinable())
				m_preparationWorker.join();
			if (m_senderWorker.joinable())
				m_senderWorker.join();
			m_preparationStage = RDSPreparationStage::IdlePreparationStage;
			m_sourceReady.store(false);
			m_senderRequestId = 0;
			m_source.close();
		}
		if (requestId == m_receiverRequestId)
		{
			stopReceiver();
			m_sink.cancel(true);
			m_receiverRequestId = 0;
		}
		*status = L"File task cancelled: " + reason;
		AppendTaskAuditRecord(m_auditRole, L"file-cancelled", m_sessionId, requestId, L"cancelled");
		return S_OK;
	}
	return E_NOTIMPL;
}

void RDSFileTaskController::stopReceiver()
{
	m_receiverStopping.store(true);
	m_receiveAvailable.notify_all();
	if (m_receiverWorker.joinable())
		m_receiverWorker.join();
	std::lock_guard<std::mutex> lock(m_receiverMutex);
	m_receiveQueue.clear();
	m_receiveQueuedBytes = 0;
	m_receiveFinishRequested = false;
	m_receiverDone.store(false);
}

HRESULT RDSFileTaskController::pollReceiver(std::wstring *status)
{
	if (!m_receiverDone.load())
		return S_FALSE;
	if (m_receiverWorker.joinable())
		m_receiverWorker.join();
	const HRESULT result = m_receiverResult;
	if (FAILED(result))
		m_sink.cancel(true);
	*status = m_receiverVerified
		? L"Incoming file committed after SHA-256 verification."
		: L"Incoming file task failed; available partial data was retained.";
	AppendTaskAuditRecord(m_auditRole, L"file-verified", m_sessionId, m_receiverRequestId,
		m_receiverVerified ? L"verified" : L"failed");
	m_receiverRequestId = 0;
	m_receiverOffer = RDSFileOffer();
	m_receiverDone.store(false);
	{
		std::lock_guard<std::mutex> lock(m_receiverMutex);
		m_receiveQueue.clear();
		m_receiveQueuedBytes = 0;
	}
	return result;
}

void RDSFileTaskController::receiveFileWorker(std::uint64_t requestId, RDSFileOffer offer)
{
	try
	{
		while (!m_receiverStopping.load())
		{
			RDSFileChunk chunk;
			bool finish = false;
			{
				std::unique_lock<std::mutex> lock(m_receiverMutex);
				m_receiveAvailable.wait(lock, [this]() {
					return m_receiverStopping.load() || !m_receiveQueue.empty() || m_receiveFinishRequested;
				});
				if (m_receiverStopping.load())
					return;
				if (!m_receiveQueue.empty())
				{
					chunk = std::move(m_receiveQueue.front());
					m_receiveQueue.pop_front();
					m_receiveQueuedBytes -= chunk.data.size();
				}
				else
				{
					finish = true;
				}
			}
			if (finish)
			{
				m_receiverResult = m_sink.finalize(&m_receiverStopping);
				m_receiverVerified = SUCCEEDED(m_receiverResult);
				if (m_receiverStopping.load())
					return;
				std::vector<std::uint8_t> payload;
				EncodeFileVerification(m_receiverVerified, offer.sha256, &payload);
				m_receiverDone.store(true);
				const int sent = m_connection->sendTaskMessage(RDSRelayMessageType::FileVerifyRelayMessageType,
					requestId, m_sessionId, payload);
				if (sent != ERROR_SUCCESS)
					m_receiverResult = HRESULT_FROM_WIN32(sent);
				return;
			}
			m_receiverResult = m_sink.writeChunk(chunk);
			if (FAILED(m_receiverResult))
			{
				m_receiverDone.store(true);
				sendCancel(requestId, L"invalid chunk offset or file write failure");
				return;
			}
			m_receiverConfirmedOffset.store(m_sink.confirmedOffset());
			std::vector<std::uint8_t> payload;
			EncodeTaskOffset(m_receiverConfirmedOffset.load(), &payload);
			const int sent = m_connection->sendTaskMessage(RDSRelayMessageType::FileAckRelayMessageType,
				requestId, m_sessionId, payload);
			if (sent != ERROR_SUCCESS)
			{
				m_receiverResult = HRESULT_FROM_WIN32(sent);
				m_receiverDone.store(true);
				return;
			}
		}
	}
	catch (const std::bad_alloc &)
	{
		m_receiverResult = E_OUTOFMEMORY;
		m_receiverDone.store(true);
	}
}

std::wstring RDSFileTaskController::chooseTargetPath(const RDSFileOffer &offer, bool *overwriteApproved) const
{
	*overwriteApproved = false;
#if defined(RDS_FILE_TASK_TEST_FIXTURE)
	if (AutoApproveTasks())
	{
		*overwriteApproved = true;
		return AutomaticReceivePath(offer);
	}
#endif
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
	dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	const std::wstring title = L"Approve incoming file (" + std::to_wstring(offer.fileSize)
		+ L" bytes) and choose its destination";
	dialog.lpstrTitle = title.c_str();
	if (!GetSaveFileNameW(&dialog))
		return std::wstring();
	const DWORD attributes = GetFileAttributesW(path.data());
	if (attributes != INVALID_FILE_ATTRIBUTES)
	{
		if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
			return std::wstring();
		const std::wstring prompt = L"Replace the existing file after verification?\n\n" + std::wstring(path.data());
		if (MessageBoxW(m_owner, prompt.c_str(), L"Approve file replacement",
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
			return std::wstring();
		*overwriteApproved = true;
	}
	return std::wstring(path.data());
}

void RDSFileTaskController::sendFileWorker(
	std::uint64_t requestId,
	std::uint64_t offset)
{
	constexpr std::uint64_t MAXIMUM_UNACKNOWLEDGED_BYTES = 512U * 1024U;
	auto progressAt = std::chrono::steady_clock::now();
	std::uint64_t lastConfirmed = offset;
	while (!m_stopRequested.load() && offset < m_source.offer().fileSize)
	{
		const auto confirmed = m_senderConfirmedOffset.load();
		if (confirmed > lastConfirmed)
		{
			lastConfirmed = confirmed;
			progressAt = std::chrono::steady_clock::now();
		}
		if (offset - confirmed >= MAXIMUM_UNACKNOWLEDGED_BYTES)
		{
			if (std::chrono::steady_clock::now() - progressAt >= std::chrono::seconds(30))
			{
				sendCancel(requestId, L"file acknowledgement timed out");
				m_senderError.store(ERROR_TIMEOUT);
				return;
			}
			Sleep(5);
			continue;
		}
		RDSFileChunk chunk;
		const auto capacity = static_cast<std::size_t>(MAXIMUM_UNACKNOWLEDGED_BYTES - (offset - confirmed));
		if (FAILED(m_source.readChunk(offset, (std::min)(TASK_MAXIMUM_FILE_CHUNK_BYTES, capacity), &chunk)))
		{
			sendCancel(requestId, L"source file read failed");
			m_senderError.store(ERROR_READ_FAULT);
			return;
		}
		std::vector<std::uint8_t> payload;
		m_senderSubmittedOffset.store(offset + chunk.data.size());
		if (EncodeFileChunk(chunk, &payload)
			!= RDSTaskDecodeResult::SuccessTaskDecodeResult
			|| m_connection->sendTaskMessage(
				RDSRelayMessageType::FileChunkRelayMessageType,
				requestId,
				m_sessionId,
				payload) != ERROR_SUCCESS)
		{
			m_senderError.store(ERROR_CONNECTION_ABORTED);
			return;
		}
		offset += chunk.data.size();
		Sleep(1);
	}
	if (!m_stopRequested.load())
	{
		const int result = m_connection->sendTaskMessage(
			RDSRelayMessageType::FileFinishRelayMessageType,
			requestId,
			m_sessionId,
			{});
		if (result != ERROR_SUCCESS)
			m_senderError.store(result);
	}
}

std::uint64_t RDSFileTaskController::pendingWriteBytes() const
{
	const auto submitted = m_senderSubmittedOffset.load();
	const auto confirmed = m_senderConfirmedOffset.load();
	return submitted > confirmed ? submitted - confirmed : 0;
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
