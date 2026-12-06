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
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "remote/file_transfer.h"
#include "remote/backup_archive.h"
#include "remote/managed_files.h"
#include "remote/relay_connection.h"

namespace remote
{
enum class RDSFileBannerStage
{
	NoneFileBannerStage = 0,
	PreparingFileBannerStage,
	WaitingApprovalFileBannerStage,
	TransferringFileBannerStage,
	VerifyingFileBannerStage,
	CompletedFileBannerStage,
	FailedFileBannerStage
};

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
	HRESULT offerFile(const std::wstring &path, std::wstring *status, std::uint64_t pullRequestId = 0);
	HRESULT offerManagedFile(const std::wstring &path, const RDSFileOffer &placement, std::uint64_t pullRequestId,
		std::uint64_t *requestId, std::wstring *status);
	void setManagedDestination(std::function<HRESULT(std::uint64_t, const RDSFileOffer &, std::wstring *)> choose);
	void setLocalApproval(std::function<HRESULT(const std::function<HRESULT()> &)> approve);
	void setReceiveFolderCallback(std::function<void(const std::wstring &)> onAuthorizedFolder);
	void expectManagedFile(std::uint64_t requestId);
	HRESULT cancelManagedFile(std::wstring *status);
	RDSFileProgress fileProgress() const;
	bool isWaitingForApproval() const;
	std::wstring pendingOfferName() const;
	RDSFileBannerStage bannerStage() const;
	std::wstring bannerSummary(const std::wstring &remoteFolderLabel) const;
	bool isCancelled(std::uint64_t requestId) const;
	HRESULT offerBackup(const std::wstring &source, const std::wstring &archive, std::wstring *status);
	HRESULT pollPreparation(std::wstring *status);
	HRESULT cancel(std::wstring *status);
	std::uint64_t pendingWriteBytes() const;
	HRESULT handleMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status);

private:
	enum class RDSPreparationStage
	{
		IdlePreparationStage = 0,
		ScanningPreparationStage,
		OfferingPreparationStage
	};

	RDSFileTaskController(const RDSFileTaskController &) = delete;
	RDSFileTaskController &operator=(const RDSFileTaskController &) = delete;

	std::wstring chooseTargetPath(const RDSFileOffer &offer, bool *overwriteApproved);
	HRESULT runLocalApproval(const std::function<HRESULT()> &action) const;
	void sendFileWorker(std::uint64_t requestId, std::uint64_t offset);
	HRESULT sendCancel(std::uint64_t requestId, const std::wstring &reason);
	HRESULT startPreparation(bool scan);
	HRESULT prepareOffer(const std::wstring &path, const RDSFileOffer &placement,
		std::uint64_t pullRequestId, std::uint64_t *requestId, std::wstring *status);
	void prepareFileWorker(bool scan, std::uint64_t requestId);
	void receiveFileWorker(std::uint64_t requestId, RDSFileOffer offer, std::wstring targetPath, bool overwriteApproved);
	void stopReceiver();
	HRESULT pollReceiver(std::wstring *status);
	void finishManagedFile(std::uint64_t requestId, bool success, const std::wstring &error);
	void rememberPreparedFileSize();
	void closeSource();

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
	bool m_awaitingOfferApproval = false;
	std::wstring m_pendingOfferName;
	RDSFileBannerStage m_bannerStage = RDSFileBannerStage::NoneFileBannerStage;
	std::wstring m_bannerFileName;
	std::uint64_t m_bannerTotalBytes = 0;
	std::wstring m_bannerDetail;
	std::chrono::steady_clock::time_point m_bannerExpiresAt{};
	std::atomic<bool> m_senderVerifying{false};
	std::wstring m_authorizedReceiveDir;
	bool m_correlatedOffer;
	RDSFileOffer m_senderPlacement;
	std::wstring m_senderArchive;
	RDSFileProgress m_fileProgress;
	std::function<HRESULT(std::uint64_t, const RDSFileOffer &, std::wstring *)> m_managedDestination;
	std::function<HRESULT(const std::function<HRESULT()> &)> m_localApproval;
	std::function<void(const std::wstring &)> m_receiveFolderCallback;
	std::atomic<std::uint64_t> m_senderConfirmedOffset;
	std::atomic<std::uint64_t> m_senderSubmittedOffset;
	std::atomic<int> m_senderError;
	std::mutex m_senderAckMutex;
	std::condition_variable m_senderAckAvailable;
	std::uint64_t m_reportedOffset;
	std::uint64_t m_receiverRequestId;
	RDSFileOffer m_receiverOffer;
	std::thread m_preparationWorker;
	std::atomic<bool> m_preparationDone;
	std::atomic<bool> m_sourceReady;
	RDSPreparationStage m_preparationStage;
	HRESULT m_preparationResult;
	std::wstring m_preparationPath;
	std::wstring m_backupRoot;
	RDSBackupPlan m_backupPlan;
	std::deque<std::uint64_t> m_cancelledRequests;
	std::thread m_receiverWorker;
	std::mutex m_receiverMutex;
	std::condition_variable m_receiveAvailable;
	std::deque<RDSFileChunk> m_receiveQueue;
	std::size_t m_receiveQueuedBytes;
	bool m_receiveFinishRequested;
	std::atomic<bool> m_receiverStopping;
	std::atomic<bool> m_receiverDone;
	std::atomic<bool> m_receiverReady{false};
	std::atomic<std::uint64_t> m_receiverConfirmedOffset;
	HRESULT m_receiverResult;
	bool m_receiverVerified;
	bool m_receiverFinalizing;
};
}

#endif // REMOTE_FILE_TASK_CONTROLLER_H_
