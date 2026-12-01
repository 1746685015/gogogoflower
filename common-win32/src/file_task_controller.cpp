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
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"
#include "remote/remote_file_browser.h"
#include "remote/dialog_owner.h"
#include "remote/persistent_config.h"
#include "remote/session_ui_text.h"

namespace
{
std::wstring MakeFolderArchivePath()
{
	std::vector<wchar_t> path(32768);
	const DWORD length = GetTempPathW(static_cast<DWORD>(path.size()), path.data());
	GUID identifier{};
	wchar_t token[40]{};
	if (length == 0 || length >= path.size() || FAILED(CoCreateGuid(&identifier))
		|| StringFromGUID2(identifier, token, 40) == 0)
	{
		return {};
	}
	return (std::filesystem::path(path.data()) / (std::wstring(L"rds-folder-") + token + L".rdbak")).wstring();
}
}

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
	, m_correlatedOffer(false)
	, m_senderPlacement()
	, m_senderArchive()
	, m_fileProgress()
	, m_managedDestination()
	, m_senderConfirmedOffset(0)
	, m_senderSubmittedOffset(0)
	, m_senderError(ERROR_SUCCESS)
	, m_senderAckMutex()
	, m_senderAckAvailable()
	, m_reportedOffset(0)
	, m_receiverRequestId(0)
	, m_receiverOffer()
	, m_preparationWorker()
	, m_preparationDone(false)
	, m_sourceReady(false)
	, m_preparationStage(RDSPreparationStage::IdlePreparationStage)
	, m_preparationResult(S_OK)
	, m_preparationPath()
	, m_backupRoot()
	, m_backupPlan()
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
	, m_receiverFinalizing(false)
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
	m_senderAckAvailable.notify_all();
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	if (m_senderWorker.joinable())
		m_senderWorker.join();
	stopReceiver();
	m_sink.cancel(true);
	closeSource();
	m_connection = nullptr;
	m_sessionId = RDSRelaySessionId();
	m_senderRequestId = 0;
	m_senderConfirmedOffset = 0;
	m_senderSubmittedOffset.store(0);
	m_senderError.store(ERROR_SUCCESS);
	m_receiverRequestId = 0;
	m_receiverOffer = RDSFileOffer();
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
	m_sourceReady.store(false);
	m_preparationPath.clear();
	m_backupRoot.clear();
	m_backupPlan = {};
	m_cancelledRequests.clear();
	m_fileProgress = {};
	m_senderPlacement = RDSFileOffer();
	m_managedDestination = {};
	m_localApproval = {};
}

void RDSFileTaskController::setLocalApproval(std::function<HRESULT(const std::function<HRESULT()> &)> approve)
{
	m_localApproval = std::move(approve);
}

HRESULT RDSFileTaskController::runLocalApproval(const std::function<HRESULT()> &action) const
{
	const auto approve = m_localApproval;
	return approve ? approve(action) : action();
}

HRESULT RDSFileTaskController::offerFile(
	const std::wstring &path,
	std::wstring *status,
	std::uint64_t pullRequestId)
{
	std::uint64_t requestId = 0;
	return prepareOffer(path, RDSFileOffer(), pullRequestId, &requestId, status);
}

HRESULT RDSFileTaskController::offerManagedFile(const std::wstring &path, const RDSFileOffer &placement,
	std::uint64_t pullRequestId, std::uint64_t *requestId, std::wstring *status)
{
	if (placement.kind == RDSFileOfferKind::LegacyFileOfferKind || !IsSafeTransferFileName(placement.fileName)
		|| !IsSafeRemoteRelativePath(placement.folder, true) || !IsFileDirectoryScope(placement.scope))
	{
		return E_INVALIDARG;
	}
	return prepareOffer(path, placement, pullRequestId, requestId, status);
}

HRESULT RDSFileTaskController::prepareOffer(const std::wstring &path, const RDSFileOffer &placement,
	std::uint64_t pullRequestId, std::uint64_t *requestId, std::wstring *status)
{
	if (status == nullptr || requestId == nullptr)
		return E_POINTER;
	if (m_connection == nullptr || m_sessionId == RDSRelaySessionId())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	if (m_senderRequestId != 0)
		return HRESULT_FROM_WIN32(ERROR_BUSY);
	if (path.empty())
		return E_INVALIDARG;
	m_senderRequestId = pullRequestId != 0 ? pullRequestId : ++m_nextRequestId;
	*requestId = m_senderRequestId;
	m_correlatedOffer = pullRequestId != 0;
	m_senderPlacement = placement;
	m_senderConfirmedOffset = 0;
	m_senderSubmittedOffset.store(0);
	m_preparationPath = path;
	m_backupRoot.clear();
	m_backupPlan = {};
	*status = L"Preparing file and computing SHA-256 in the background. File / Cancel transfer stops this task.";
	const HRESULT result = startPreparation(false);
	if (SUCCEEDED(result) && placement.kind != RDSFileOfferKind::LegacyFileOfferKind)
		expectManagedFile(*requestId);
	return result;
}

void RDSFileTaskController::setManagedDestination(
	std::function<HRESULT(std::uint64_t, const RDSFileOffer &, std::wstring *)> choose)
{
	m_managedDestination = std::move(choose);
}

void RDSFileTaskController::expectManagedFile(std::uint64_t requestId)
{
	m_fileProgress = {};
	m_fileProgress.requestId = requestId;
	m_fileProgress.state = RDSFileProgressState::WaitingFileProgressState;
}

void RDSFileTaskController::finishManagedFile(std::uint64_t requestId, bool success, const std::wstring &error)
{
	if (requestId == 0 || m_fileProgress.requestId != requestId)
		return;
	if (!success)
	{
		if (requestId == m_senderRequestId)
			m_fileProgress.confirmedBytes = m_senderConfirmedOffset.load();
		else if (requestId == m_receiverRequestId)
			m_fileProgress.confirmedBytes = m_receiverConfirmedOffset.load();
	}
	m_fileProgress.state = success ? RDSFileProgressState::CompletedFileProgressState : RDSFileProgressState::FailedFileProgressState;
	m_fileProgress.error = error;
	if (success)
		m_fileProgress.confirmedBytes = m_fileProgress.totalBytes;
}

void RDSFileTaskController::rememberPreparedFileSize()
{
	if (m_senderRequestId != 0 && m_fileProgress.requestId == m_senderRequestId && m_sourceReady.load())
		m_fileProgress.totalBytes = m_source.offer().fileSize;
}

RDSFileProgress RDSFileTaskController::fileProgress() const
{
	RDSFileProgress progress = m_fileProgress;
	if (progress.requestId != 0 && progress.state == RDSFileProgressState::TransferringFileProgressState)
	{
		if (progress.requestId == m_senderRequestId)
			progress.confirmedBytes = m_senderConfirmedOffset.load();
		if (progress.requestId == m_receiverRequestId)
			progress.confirmedBytes = m_receiverConfirmedOffset.load();
	}
	return progress;
}

void RDSFileTaskController::closeSource()
{
	m_source.close();
	if (!m_senderArchive.empty())
	{
		DeleteFileW(m_senderArchive.c_str());
		m_senderArchive.clear();
	}
}

bool RDSFileTaskController::isCancelled(std::uint64_t requestId) const
{
	return std::find(m_cancelledRequests.begin(), m_cancelledRequests.end(), requestId) != m_cancelledRequests.end();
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
	m_backupPlan = {};
	m_senderRequestId = ++m_nextRequestId;
	m_correlatedOffer = false;
	m_senderPlacement = RDSFileOffer();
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
			result = PrepareBackupArchive(m_backupRoot, m_preparationPath, &m_stopRequested, &m_backupPlan);
		}
		else
		{
			std::wstring path = m_preparationPath;
			if (!m_backupRoot.empty())
			{
				path = m_backupPlan.archivePath;
				result = CreateBackupArchive(m_backupPlan, &m_stopRequested);
				m_backupPlan = {};
			}
			if (m_senderPlacement.kind != RDSFileOfferKind::LegacyFileOfferKind && !HasSafePathComponents(path, false))
				result = E_ACCESSDENIED;
			if (SUCCEEDED(result) && m_senderPlacement.kind == RDSFileOfferKind::FolderFileOfferKind)
			{
				m_senderArchive = MakeFolderArchivePath();
				result = CreateFolderArchive(path, m_senderArchive, &m_stopRequested);
				path = m_senderArchive;
			}
			if (SUCCEEDED(result))
				result = m_source.open(path, &m_stopRequested);
			std::vector<std::uint8_t> payload;
			if (SUCCEEDED(result))
			{
				RDSFileOffer offer = m_source.offer();
				if (m_senderPlacement.kind != RDSFileOfferKind::LegacyFileOfferKind)
				{
					offer = m_senderPlacement;
					offer.fileSize = m_source.offer().fileSize;
					offer.sha256 = m_source.offer().sha256;
				}
				if (EncodeFileOffer(offer, &payload) != RDSTaskDecodeResult::SuccessTaskDecodeResult)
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
		*status = L"File transmission stopped with error " + std::to_wstring(senderError) + L".";
		finishManagedFile(m_senderRequestId, false, *status);
		m_senderRequestId = 0;
		closeSource();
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
	rememberPreparedFileSize();
	if (FAILED(m_preparationResult))
	{
		if (m_correlatedOffer)
			sendCancel(m_senderRequestId, L"file preparation failed");
		*status = L"File preparation failed. Error " + std::to_wstring(static_cast<unsigned long>(m_preparationResult));
		finishManagedFile(m_senderRequestId, false, *status);
		m_senderRequestId = 0;
		closeSource();
		return m_preparationResult;
	}
	if (stage == RDSPreparationStage::ScanningPreparationStage)
	{
		RDSRelayConnection *const connection = m_connection;
		const auto sessionId = m_sessionId;
		const auto requestId = m_senderRequestId;
		const std::wstring prompt = L"Create and upload a backup of this selected folder?\n\n"
			+ m_backupPlan.sourceDirectory + L"\n\nFiles: " + std::to_wstring(m_backupPlan.summary.fileCount)
			+ L"\nContent bytes: " + std::to_wstring(m_backupPlan.summary.contentBytes)
			+ (m_backupPlan.replaceArchive ? L"\n\nReplace existing archive: " : L"\n\nArchive: ")
			+ m_backupPlan.archivePath;
		const bool approved =
#if defined(RDS_FILE_TASK_TEST_FIXTURE)
			AutoApproveTasks() ||
#endif
			runLocalApproval([&]()
			{
				return ShowSessionMessageBox(m_owner, prompt.c_str(), L"Approve backup upload",
					MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES ? S_OK : S_FALSE;
			}) == S_OK;
		if (m_connection != connection || m_sessionId != sessionId || m_senderRequestId != requestId
			|| m_stopRequested.load())
		{
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		}
		if (!approved)
		{
			m_backupPlan = {};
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

HRESULT RDSFileTaskController::cancelManagedFile(std::wstring *status)
{
	const auto requestId = m_fileProgress.requestId;
	if (m_connection != nullptr && requestId != 0 && requestId != m_senderRequestId && requestId != m_receiverRequestId
		&& m_fileProgress.state == RDSFileProgressState::WaitingFileProgressState)
	{
		sendCancel(requestId, L"paused by the local user");
		m_cancelledRequests.push_back(requestId);
	}
	const HRESULT result = cancel(status);
	finishManagedFile(requestId, false, L"Paused; partial data retained.");
	return result;
}

HRESULT RDSFileTaskController::cancel(std::wstring *status)
{
	if (status == nullptr)
		return E_POINTER;
	m_stopRequested.store(true);
	m_senderAckAvailable.notify_all();
	if (m_preparationWorker.joinable())
		m_preparationWorker.join();
	if (m_senderWorker.joinable())
		m_senderWorker.join();
	stopReceiver();
	if (m_connection != nullptr)
	{
		if (m_senderRequestId != 0 && (m_sourceReady.load() || m_correlatedOffer))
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
	closeSource();
	m_sink.cancel(true);
	m_backupPlan = {};
	m_senderRequestId = 0;
	m_receiverRequestId = 0;
	m_senderSubmittedOffset.store(0);
	m_senderConfirmedOffset.store(0);
	m_senderError.store(ERROR_SUCCESS);
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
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
	if (isCancelled(requestId))
		return S_FALSE;
	if (m_receiverDone.load())
	{
		// Finalize the completed previous receiver task without dropping the new incoming message.
		std::wstring completedStatus;
		(void)pollReceiver(&completedStatus);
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
			if (!m_receiverReady.load())
				return S_FALSE;
			if (offer.fileName != m_receiverOffer.fileName || offer.fileSize != m_receiverOffer.fileSize
				|| offer.sha256 != m_receiverOffer.sha256 || offer.kind != m_receiverOffer.kind
				|| offer.folder != m_receiverOffer.folder || offer.scope != m_receiverOffer.scope)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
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
		bool overwriteApproved = false;
		std::wstring targetPath;
		HRESULT approval = S_OK;
		const bool managed = offer.kind != RDSFileOfferKind::LegacyFileOfferKind;
		if (managed && m_fileProgress.requestId == requestId)
			m_fileProgress.totalBytes = offer.fileSize;
		if (managed)
		{
			const auto choose = m_managedDestination;
			approval = choose ? choose(requestId, offer, &targetPath) : E_ACCESSDENIED;
		}
		else
		{
			approval = runLocalApproval([&]()
			{
				targetPath = chooseTargetPath(offer, &overwriteApproved);
				return targetPath.empty() ? S_FALSE : S_OK;
			});
		}
		if (m_connection != connection || m_sessionId != sessionId || m_receiverRequestId != requestId)
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		if (FAILED(approval) || targetPath.empty())
		{
			m_receiverRequestId = 0;
			*status = L"Incoming file was denied by the local user.";
			finishManagedFile(requestId, false, *status);
			return sendCancel(requestId, L"receiver denied the file offer");
		}
		m_receiverOffer = offer;
		m_receiverConfirmedOffset.store(0);
		m_receiverReady.store(false);
		m_receiverStopping.store(false);
		m_receiverDone.store(false);
		m_receiverResult = S_OK;
		m_receiverVerified = false;
		m_receiverFinalizing = false;
		{
			std::lock_guard<std::mutex> lock(m_receiverMutex);
			m_receiveFinishRequested = false;
		}
		try
		{
			m_receiverWorker = std::thread(&RDSFileTaskController::receiveFileWorker, this,
				requestId, offer, std::move(targetPath), overwriteApproved);
		}
		catch (const std::system_error &)
		{
			m_sink.cancel(true);
			m_receiverRequestId = 0;
			finishManagedFile(requestId, false, L"Receiver could not start the file worker.");
			sendCancel(requestId, L"receiver could not start the file worker");
			return E_OUTOFMEMORY;
		}
		*status = L"Incoming file approved. Preparing the destination in the background.";
		if (m_fileProgress.requestId == requestId)
		{
			m_fileProgress.state = RDSFileProgressState::TransferringFileProgressState;
			m_fileProgress.totalBytes = offer.fileSize;
		}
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
		try
		{
			m_senderWorker = std::thread(&RDSFileTaskController::sendFileWorker, this, requestId, offset);
		}
		catch (const std::system_error &)
		{
			sendCancel(requestId, L"sender could not start the file worker");
			m_senderError.store(ERROR_OUTOFMEMORY);
			return E_OUTOFMEMORY;
		}
		if (m_fileProgress.requestId == requestId)
		{
			m_fileProgress.state = RDSFileProgressState::TransferringFileProgressState;
			m_fileProgress.totalBytes = m_source.offer().fileSize;
		}
		*status = L"Receiver approved the file; streaming from offset " + std::to_wstring(offset) + L".";
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileChunkRelayMessageType)
	{
		RDSFileChunk chunk;
		if (requestId != m_receiverRequestId || !m_receiverReady.load()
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
			finishManagedFile(requestId, false, L"Receiver queue capacity reached.");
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
		m_senderAckAvailable.notify_all();
		return S_OK;
	}
	if (messageType == RDSRelayMessageType::FileFinishRelayMessageType)
	{
		if (requestId != m_receiverRequestId || !m_receiverReady.load())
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
			|| !m_sourceReady.load()
			|| m_preparationStage != RDSPreparationStage::IdlePreparationStage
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
		finishManagedFile(requestId, verified, verified ? L"" : *status);
		m_stopRequested.store(true);
		m_senderAckAvailable.notify_all();
		m_senderRequestId = 0;
		if (m_senderWorker.joinable())
			m_senderWorker.join();
		m_senderError.store(ERROR_SUCCESS);
		closeSource();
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
			m_senderAckAvailable.notify_all();
			if (m_preparationWorker.joinable())
				m_preparationWorker.join();
			if (m_senderWorker.joinable())
				m_senderWorker.join();
			rememberPreparedFileSize();
			m_preparationStage = RDSPreparationStage::IdlePreparationStage;
			m_backupPlan = {};
			m_sourceReady.store(false);
			m_senderError.store(ERROR_SUCCESS);
			m_senderRequestId = 0;
			closeSource();
		}
		if (requestId == m_receiverRequestId)
		{
			stopReceiver();
			m_sink.cancel(true);
			m_receiverRequestId = 0;
		}
		*status = L"File task cancelled: " + reason;
		finishManagedFile(requestId, false, *status);
		AppendTaskAuditRecord(m_auditRole, L"file-cancelled", m_sessionId, requestId, L"cancelled");
		return S_OK;
	}
	return E_NOTIMPL;
}

void RDSFileTaskController::stopReceiver()
{
	m_receiverStopping.store(true);
	m_receiverReady.store(false);
	m_receiveAvailable.notify_all();
	if (m_receiverWorker.joinable())
	{
		CancelSynchronousIo(m_receiverWorker.native_handle());
		m_receiverWorker.join();
	}
	m_receiverReady.store(false);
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
	{
		const bool corruptPartial = result == HRESULT_FROM_WIN32(ERROR_CRC)
			|| (m_receiverFinalizing && result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
		m_sink.cancel(!corruptPartial);
	}
	if (m_receiverVerified && FAILED(m_sink.lastStagingCleanupResult()))
	{
		*status = L"Incoming file committed after SHA-256 verification (warning: staging cleanup failed, error "
			+ std::to_wstring(static_cast<unsigned long>(m_sink.lastStagingCleanupResult())) + L").";
		AppendTaskAuditRecord(m_auditRole, L"file-staging-cleanup-failed", m_sessionId, m_receiverRequestId, L"warning");
	}
	else
	{
		*status = result == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)
			? L"A file or folder already exists at the destination. Existing data was preserved."
			: m_receiverVerified
			? L"Incoming file committed after SHA-256 verification."
			: L"Incoming file task failed. Error " + std::to_wstring(static_cast<unsigned long>(result))
				+ L". Unfinished data is retained when valid.";
	}
	finishManagedFile(m_receiverRequestId, m_receiverVerified, m_receiverVerified ? L"" : *status);
	AppendTaskAuditRecord(m_auditRole, L"file-verified", m_sessionId, m_receiverRequestId,
		m_receiverVerified ? L"verified" : L"failed");
	m_receiverRequestId = 0;
	m_receiverOffer = RDSFileOffer();
	m_receiverDone.store(false);
	m_receiverReady.store(false);
	m_receiverFinalizing = false;
	{
		std::lock_guard<std::mutex> lock(m_receiverMutex);
		m_receiveQueue.clear();
		m_receiveQueuedBytes = 0;
	}
	return result;
}

void RDSFileTaskController::receiveFileWorker(std::uint64_t requestId, RDSFileOffer offer,
	std::wstring targetPath, bool overwriteApproved)
{
	try
	{
		m_receiverResult = m_sink.prepare(targetPath, offer, true, overwriteApproved);
		if (m_receiverStopping.load())
			return;
		if (FAILED(m_receiverResult))
		{
			sendCancel(requestId, m_receiverResult == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)
				? L"the destination already exists; existing data was preserved"
				: L"the receiver could not prepare the selected destination");
			m_receiverDone.store(true);
			return;
		}
		m_receiverConfirmedOffset.store(m_sink.confirmedOffset());
		m_receiverReady.store(true);
		std::vector<std::uint8_t> offsetPayload;
		EncodeTaskOffset(m_receiverConfirmedOffset.load(), &offsetPayload);
		const int acceptResult = m_connection->sendTaskMessage(RDSRelayMessageType::FileAcceptRelayMessageType,
			requestId, m_sessionId, offsetPayload);
		if (acceptResult != ERROR_SUCCESS)
		{
			m_receiverReady.store(false);
			m_receiverResult = HRESULT_FROM_WIN32(acceptResult);
			m_receiverDone.store(true);
			return;
		}
		AppendTaskAuditRecord(m_auditRole, L"file-accepted", m_sessionId, requestId, L"running");
		while (!m_receiverStopping.load())
		{
			RDSFileChunk chunk;
			bool finish = false;
			{
				std::unique_lock<std::mutex> lock(m_receiverMutex);
				const bool ready = m_receiveAvailable.wait_for(
					lock,
					std::chrono::seconds(60),
					[this]() {
						return m_receiverStopping.load() || !m_receiveQueue.empty() || m_receiveFinishRequested;
					});
				if (m_receiverStopping.load())
					return;
				if (!ready)
				{
					m_receiverResult = HRESULT_FROM_WIN32(WSAETIMEDOUT);
					m_receiverDone.store(true);
					sendCancel(requestId, L"file transfer timed out waiting for data");
					return;
				}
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
				m_receiverFinalizing = true;
				m_receiverResult = m_sink.finalize(&m_receiverStopping);
				m_receiverVerified = SUCCEEDED(m_receiverResult);
				if (m_receiverStopping.load())
					return;
				std::vector<std::uint8_t> payload;
				EncodeFileVerification(m_receiverVerified, offer.sha256, &payload);
				const int sent = m_connection->sendTaskMessage(RDSRelayMessageType::FileVerifyRelayMessageType,
					requestId, m_sessionId, payload);
				if (sent != ERROR_SUCCESS)
					m_receiverResult = HRESULT_FROM_WIN32(sent);
				m_receiverDone.store(true);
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
	const auto extension = std::filesystem::path(offer.fileName).extension().wstring();
	const bool isBackupArchive = _wcsicmp(extension.c_str(), L".rdsbackup") == 0;
	const std::wstring backupDirectory = isBackupArchive ? LoadBackupStorageDirectory() : std::wstring{};
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const auto title = (isBackupArchive
		? SessionUiText(instance, IDS_SESSION_BACKUP_RECEIVE, L"Confirm backup storage destination")
		: SessionUiText(instance, IDS_SESSION_FILE_RECEIVE_PROMPT, L"Choose where to save the incoming file"))
		+ L" (" + std::to_wstring(offer.fileSize) + L" " + SessionUiText(instance, IDS_SESSION_FILE_BYTES, L"bytes") + L")";
	std::wstring destination;
	if (!backupDirectory.empty())
	{
		const auto configuredTarget = (std::filesystem::path(backupDirectory) / offer.fileName).wstring();
		const auto prompt = configuredTarget + L"\n\n" + SessionUiText(instance, IDS_SESSION_BACKUP_USE_STORAGE,
			L"Use this backup destination? Existing files are preserved. Choose No to select a location manually.");
		const int decision = ShowSessionMessageBox(m_owner, prompt.c_str(), title.c_str(),
			MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON3);
		if (decision == IDYES)
			return configuredTarget;
		if (decision != IDNO)
			return {};
	}
	OPENFILENAMEW dialog = {};
	dialog.lStructSize = sizeof(dialog);
	dialog.hwndOwner = DialogOwner(m_owner);
	dialog.lpstrFile = path.data();
	dialog.lpstrInitialDir = backupDirectory.empty() ? nullptr : backupDirectory.c_str();
	dialog.nMaxFile = static_cast<DWORD>(path.size());
	dialog.lpstrFilter = L"All files\0*.*\0\0";
	dialog.Flags = OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	dialog.lpstrTitle = title.c_str();
	if (!GetSaveFileNameW(&dialog))
		return {};
	destination = path.data();
	const DWORD attributes = GetFileAttributesW(destination.c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES)
	{
		if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
			return std::wstring();
		const auto prompt = SessionUiText(instance, IDS_SESSION_FILE_REPLACE_PROMPT,
			L"Replace the existing file after verification?") + L"\n\n" + destination;
		const auto replaceTitle = SessionUiText(instance, IDS_SESSION_FILE_REPLACE_TITLE, L"Approve file replacement");
		if (ShowSessionMessageBox(m_owner, prompt.c_str(), replaceTitle.c_str(),
			MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
			return std::wstring();
		*overwriteApproved = true;
	}
	return destination;
}

void RDSFileTaskController::sendFileWorker(
	std::uint64_t requestId,
	std::uint64_t offset)
{
	constexpr std::uint64_t MAXIMUM_UNACKNOWLEDGED_BYTES = 512U * 1024U;
	constexpr std::size_t CHUNK_FRAMING_OVERHEAD = 64U;
	const std::uint32_t relayMaxPayload = m_connection != nullptr
		? m_connection->maximumPayload()
		: RELAY_DEFAULT_MAXIMUM_PAYLOAD;
	const std::size_t maxChunkBytes = relayMaxPayload > CHUNK_FRAMING_OVERHEAD
		? (std::min<std::size_t>)(TASK_MAXIMUM_FILE_CHUNK_BYTES, relayMaxPayload - CHUNK_FRAMING_OVERHEAD)
		: 1024U;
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
			std::unique_lock<std::mutex> lock(m_senderAckMutex);
			m_senderAckAvailable.wait_for(
				lock,
				std::chrono::milliseconds(500),
				[this, offset]() {
					return m_stopRequested.load()
						|| offset - m_senderConfirmedOffset.load() < MAXIMUM_UNACKNOWLEDGED_BYTES;
				});
			continue;
		}
		RDSFileChunk chunk;
		const auto capacity = static_cast<std::size_t>(MAXIMUM_UNACKNOWLEDGED_BYTES - (offset - confirmed));
		if (FAILED(m_source.readChunk(offset, (std::min)(maxChunkBytes, capacity), &chunk)))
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
