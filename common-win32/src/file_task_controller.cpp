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
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "remote/task_audit.h"
#include "remote/task_protocol.h"
#include "remote/remote_file_browser.h"
#include "remote/dialog_owner.h"
#include "remote/persistent_config.h"
#include "remote/session_ui_text.h"
#include "remote/shell_path.h"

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

std::wstring FormatByteSize(std::uint64_t bytes)
{
	std::wostringstream out;
	out << std::fixed << std::setprecision(1);
	if (bytes >= 1024ULL * 1024ULL * 1024ULL)
		out << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << L" GB";
	else if (bytes >= 1024ULL * 1024ULL)
		out << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << L" MB";
	else if (bytes >= 1024ULL)
		out << (static_cast<double>(bytes) / 1024.0) << L" KB";
	else
		return std::to_wstring(bytes) + L" B";
	return out.str();
}

std::wstring FormatHexHresult(HRESULT hr)
{
	std::wostringstream out;
	out << L"0x" << std::uppercase << std::hex << std::setw(8) << std::setfill(L'0')
		<< static_cast<unsigned long>(hr);
	return out.str();
}

std::wstring FormatReceiverCancelReason(HRESULT hr, bool preparing)
{
	if (preparing && hr == HRESULT_FROM_WIN32(ERROR_FILE_EXISTS))
		return L"the destination already exists; existing data was preserved";
	const DWORD win32 = (hr == E_ACCESSDENIED)
		? ERROR_ACCESS_DENIED
		: (HRESULT_FACILITY(hr) == FACILITY_WIN32 ? static_cast<DWORD>(HRESULT_CODE(hr)) : 0UL);
	if (win32 == ERROR_ACCESS_DENIED || win32 == ERROR_PRIVILEGE_NOT_HELD)
		return L"receiver access denied writing destination (win32=5)";
	if (win32 == ERROR_DISK_FULL || win32 == ERROR_HANDLE_DISK_FULL)
		return L"receiver disk full (win32=112)";
	if (win32 == ERROR_WRITE_PROTECT)
		return L"receiver drive is write-protected (win32=19)";
	if (win32 == ERROR_SHARING_VIOLATION || win32 == ERROR_LOCK_VIOLATION)
		return L"receiver target file is in use (win32=32)";
	if (win32 == ERROR_PATH_NOT_FOUND || win32 == ERROR_FILE_NOT_FOUND)
		return L"receiver destination folder not found (win32=3)";
	if (win32 == ERROR_NOT_READY || win32 == ERROR_DEVICE_NOT_CONNECTED)
		return L"receiver drive is not ready (win32=21)";
	if (win32 == ERROR_FILENAME_EXCED_RANGE)
		return L"receiver path too long (win32=206)";
	if (win32 == ERROR_INVALID_NAME || win32 == ERROR_BAD_PATHNAME)
		return L"receiver destination path is invalid (win32=123)";
	return (preparing
		? L"the receiver could not prepare the selected destination (hr="
		: L"invalid chunk offset or file write failure (hr=")
		+ FormatHexHresult(hr) + L")";
}

std::wstring LocalizeFileCancelReason(const std::wstring &reason)
{
	if (reason.empty())
		return L"传输已取消";
	if (reason == L"receiver denied the file offer")
		return L"接收端拒绝或取消了本次上传授权";
	if (reason == L"select a target drive folder before uploading")
		return L"请先选择一个远程磁盘目录（如 D:\\ 或 C:\\）后再上传";
	if (reason == L"cancelled by the local user")
		return L"对方已主动取消传输";
	if (reason == L"paused by the local user")
		return L"传输已暂停（已保留断点续传数据）";
	if (reason == L"another incoming file task is active")
		return L"对方正在接收另一个文件，请稍后重试";
	if (reason == L"the destination already exists; existing data was preserved")
		return L"目标位置已存在同名文件，原有数据已保留";
	if (reason == L"receiver access denied writing destination (win32=5)")
	{
		return L"接收端无权限写入该目录（拒绝访问 Win32=5）：被控端为标准权限时写入 C:\\Program Files 等系统目录会被 UAC 拦截；请改传到桌面/文档等用户目录，或以管理员身份重启被控端";
	}
	if (reason == L"receiver disk full (win32=112)")
		return L"接收端目标磁盘空间不足（Win32=112），请清理磁盘空间或更换保存盘符后重试";
	if (reason == L"receiver drive is write-protected (win32=19)")
		return L"接收端目标磁盘为只读/写保护状态（Win32=19），无法写入";
	if (reason == L"receiver target file is in use (win32=32)")
		return L"接收端目标文件正被其他程序占用（Win32=32），请关闭占用程序后重试";
	if (reason == L"receiver destination folder not found (win32=3)")
		return L"接收端目标文件夹不存在或已被移动（Win32=3），请刷新远程目录后重试";
	if (reason == L"receiver drive is not ready (win32=21)")
		return L"接收端目标驱动器未就绪（Win32=21，可能是空光驱或已拔出的移动设备）";
	if (reason == L"receiver path too long (win32=206)")
		return L"接收端目标路径过长（Win32=206），请改选更浅的目录后重试";
	if (reason == L"receiver destination path is invalid (win32=123)")
		return L"接收端目标路径或文件名无效（Win32=123）";
	if (reason == L"the receiver could not prepare the selected destination")
	{
		return L"接收端无法写入所选保存路径（若为 C:\\Program Files 等系统目录，可能被 UAC 拒绝；请改传到桌面/文档或以管理员身份重启被控端）";
	}
	constexpr std::wstring_view PREPARE_PREFIX = L"the receiver could not prepare the selected destination (";
	if (reason.size() > PREPARE_PREFIX.size() && reason.compare(0, PREPARE_PREFIX.size(), PREPARE_PREFIX) == 0
		&& reason.back() == L')')
	{
		const std::wstring code = reason.substr(PREPARE_PREFIX.size(), reason.size() - PREPARE_PREFIX.size() - 1U);
		return L"接收端无法写入所选保存路径（" + code + L"），请检查目录权限与磁盘空间";
	}
	if (reason == L"file transfer timed out waiting for data")
		return L"等待文件数据超时";
	if (reason == L"invalid chunk offset or file write failure")
		return L"文件写入失败或分块偏移异常";
	constexpr std::wstring_view WRITE_PREFIX = L"invalid chunk offset or file write failure (";
	if (reason.size() > WRITE_PREFIX.size() && reason.compare(0, WRITE_PREFIX.size(), WRITE_PREFIX) == 0
		&& reason.back() == L')')
	{
		const std::wstring code = reason.substr(WRITE_PREFIX.size(), reason.size() - WRITE_PREFIX.size() - 1U);
		return L"接收端写入文件数据失败（" + code + L"），请检查磁盘空间与权限";
	}
	return reason;
}

std::wstring DefaultSessionReceiveDirectory()
{
	PWSTR knownPath = nullptr;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &knownPath)) && knownPath != nullptr)
	{
		const std::wstring base(knownPath);
		CoTaskMemFree(knownPath);
		return (std::filesystem::path(base) / L"RemoteDesktopReceived").wstring();
	}
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &knownPath)) && knownPath != nullptr)
	{
		const std::wstring base(knownPath);
		CoTaskMemFree(knownPath);
		return (std::filesystem::path(base) / L"RemoteDesktopReceived").wstring();
	}
	std::array<wchar_t, MAX_PATH> tempDir{};
	if (GetTempPathW(static_cast<DWORD>(tempDir.size()), tempDir.data()) != 0)
		return (std::filesystem::path(tempDir.data()) / L"RemoteDesktopReceived").wstring();
	return {};
}

bool IsUsableReceiveDirectory(const std::wstring &directory)
{
	if (directory.empty())
		return false;
	const DWORD attributes = GetFileAttributesW(directory.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES
		&& (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
		&& (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
		&& remote::HasSafePathComponents(directory, false);
}

std::wstring ResolveNonOverwritingPath(const std::wstring &directory, const std::wstring &fileName)
{
	const std::filesystem::path baseDir(directory);
	const std::filesystem::path direct = baseDir / fileName;
	if (GetFileAttributesW(direct.c_str()) == INVALID_FILE_ATTRIBUTES)
		return direct.wstring();
	const std::filesystem::path original(fileName);
	const std::wstring stem = original.stem().wstring();
	const std::wstring ext = original.extension().wstring();
	for (unsigned int index = 1U; index <= 999U; ++index)
	{
		const std::filesystem::path candidate = baseDir / (stem + L" (" + std::to_wstring(index) + L")" + ext);
		if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES)
			return candidate.wstring();
	}
	return {};
}

std::wstring FolderDisplayName(const std::wstring &directory)
{
	const std::filesystem::path path(directory);
	std::wstring leaf = path.filename().wstring();
	if (leaf.empty())
		leaf = directory;
	if (leaf.size() > 64U)
		leaf.resize(64U);
	return leaf;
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
	m_awaitingOfferApproval = false;
	m_pendingOfferName.clear();
	m_bannerStage = RDSFileBannerStage::NoneFileBannerStage;
	m_bannerFileName.clear();
	m_bannerTotalBytes = 0;
	m_bannerDetail.clear();
	m_bannerExpiresAt = {};
	m_senderVerifying.store(false);
	m_authorizedReceiveDir.clear();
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
	m_receiveFolderCallback = {};
}

void RDSFileTaskController::setLocalApproval(std::function<HRESULT(const std::function<HRESULT()> &)> approve)
{
	m_localApproval = std::move(approve);
}

void RDSFileTaskController::setReceiveFolderCallback(std::function<void(const std::wstring &)> onAuthorizedFolder)
{
	m_receiveFolderCallback = std::move(onAuthorizedFolder);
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
	m_awaitingOfferApproval = false;
	m_pendingOfferName = std::filesystem::path(path).filename().wstring();
	m_bannerStage = RDSFileBannerStage::PreparingFileBannerStage;
	m_bannerFileName = m_pendingOfferName;
	m_bannerTotalBytes = 0;
	m_bannerDetail.clear();
	m_bannerExpiresAt = {};
	m_senderVerifying.store(false);
	m_backupRoot.clear();
	m_backupPlan = {};
	*status = L"正在准备文件「" + m_pendingOfferName + L"」并计算 SHA-256 校验值…";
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

bool RDSFileTaskController::isWaitingForApproval() const
{
	return m_senderRequestId != 0 && m_awaitingOfferApproval;
}

std::wstring RDSFileTaskController::pendingOfferName() const
{
	return m_pendingOfferName;
}

RDSFileBannerStage RDSFileTaskController::bannerStage() const
{
	if (m_bannerStage == RDSFileBannerStage::TransferringFileBannerStage && m_senderVerifying.load())
		return RDSFileBannerStage::VerifyingFileBannerStage;
	if ((m_bannerStage == RDSFileBannerStage::CompletedFileBannerStage
			|| m_bannerStage == RDSFileBannerStage::FailedFileBannerStage)
		&& m_bannerExpiresAt != std::chrono::steady_clock::time_point{}
		&& std::chrono::steady_clock::now() >= m_bannerExpiresAt)
	{
		return RDSFileBannerStage::NoneFileBannerStage;
	}
	return m_bannerStage;
}

std::wstring RDSFileTaskController::bannerSummary(const std::wstring &remoteFolderLabel) const
{
	const RDSFileBannerStage stage = bannerStage();
	const std::wstring targetSuffix = remoteFolderLabel.empty()
		? std::wstring{}
		: L" → 被控端「" + remoteFolderLabel + L"」";
	switch (stage)
	{
	case RDSFileBannerStage::PreparingFileBannerStage:
		return L"正在准备文件「" + m_bannerFileName + L"」并计算 SHA-256 校验值…";
	case RDSFileBannerStage::WaitingApprovalFileBannerStage:
		return L"等待被控端本机授权接收目录以保存「" + m_bannerFileName + L"」（"
			+ FormatByteSize(m_bannerTotalBytes)
			+ L"）——确认期间远程键鼠已暂停，首次授权后本会话后续文件自动保存。";
	case RDSFileBannerStage::TransferringFileBannerStage:
	{
		const std::uint64_t confirmed = m_senderConfirmedOffset.load();
		const unsigned int percent = m_bannerTotalBytes > 0
			? static_cast<unsigned int>((std::min<std::uint64_t>)(100ULL, (confirmed * 100ULL) / m_bannerTotalBytes))
			: 100U;
		return L"文件上传中：「" + m_bannerFileName + L"」" + std::to_wstring(percent) + L"%（"
			+ FormatByteSize(confirmed) + L" / " + FormatByteSize(m_bannerTotalBytes) + L"）"
			+ targetSuffix;
	}
	case RDSFileBannerStage::VerifyingFileBannerStage:
		return L"文件上传完成，正在等待被控端完成 SHA-256 完整性校验：「" + m_bannerFileName + L"」…";
	case RDSFileBannerStage::CompletedFileBannerStage:
		return L"✓ 文件传输完成：「" + m_bannerFileName + L"」（"
			+ FormatByteSize(m_bannerTotalBytes) + L"，SHA-256 校验通过）" + targetSuffix;
	case RDSFileBannerStage::FailedFileBannerStage:
		return L"✕ 文件传输未完成"
			+ (m_bannerFileName.empty() ? std::wstring{} : L"（「" + m_bannerFileName + L"」）")
			+ (m_bannerDetail.empty() ? L"。" : L"：" + m_bannerDetail);
	case RDSFileBannerStage::NoneFileBannerStage:
	default:
		return {};
	}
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
		*status = L"文件传输中断（错误码 " + std::to_wstring(senderError) + L"）。";
		m_bannerStage = RDSFileBannerStage::FailedFileBannerStage;
		m_bannerDetail = L"传输连接中断（错误码 " + std::to_wstring(senderError) + L"）";
		m_bannerExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		m_senderVerifying.store(false);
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
			const std::uint64_t total = m_source.offer().fileSize;
			const unsigned int percent = total > 0
				? static_cast<unsigned int>((std::min<std::uint64_t>)(100ULL, (confirmed * 100ULL) / total))
				: 100U;
			*status = L"文件上传中：「" + m_source.offer().fileName + L"」"
				+ std::to_wstring(percent) + L"%（" + FormatByteSize(confirmed)
				+ L" / " + FormatByteSize(total) + L"）";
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
		*status = L"文件准备失败（错误码 " + std::to_wstring(static_cast<unsigned long>(m_preparationResult)) + L"）。";
		m_bannerStage = RDSFileBannerStage::FailedFileBannerStage;
		m_bannerDetail = L"读取本地文件或校验计算失败";
		m_bannerExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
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
	m_awaitingOfferApproval = true;
	m_pendingOfferName = m_source.offer().fileName;
	m_bannerStage = RDSFileBannerStage::WaitingApprovalFileBannerStage;
	m_bannerFileName = m_source.offer().fileName;
	m_bannerTotalBytes = m_source.offer().fileSize;
	m_bannerDetail.clear();
	m_bannerExpiresAt = {};
	*status = L"已发送文件请求「" + m_source.offer().fileName + L"」（"
		+ FormatByteSize(m_source.offer().fileSize)
		+ L"），等待被控端确认接收目录（首次授权后本会话后续文件自动保存，不覆盖同名文件）。";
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
	m_awaitingOfferApproval = false;
	m_pendingOfferName.clear();
	m_bannerStage = RDSFileBannerStage::FailedFileBannerStage;
	m_bannerDetail = L"已在本地取消传输";
	m_bannerExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	m_senderVerifying.store(false);
	m_receiverRequestId = 0;
	m_senderSubmittedOffset.store(0);
	m_senderConfirmedOffset.store(0);
	m_senderError.store(ERROR_SUCCESS);
	m_preparationStage = RDSPreparationStage::IdlePreparationStage;
	m_sourceReady.store(false);
	*status = L"已取消文件／备份传输任务（未完成接收的断点数据已保留）。";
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
			const auto ext = std::filesystem::path(offer.fileName).extension().wstring();
			const bool reuseAuthorizedDir = _wcsicmp(ext.c_str(), L".rdsbackup") != 0
				&& IsUsableReceiveDirectory(m_authorizedReceiveDir);
			if (reuseAuthorizedDir)
			{
				targetPath = chooseTargetPath(offer, &overwriteApproved);
				approval = targetPath.empty() ? S_FALSE : S_OK;
			}
			else
			{
				approval = runLocalApproval([&]()
				{
					targetPath = chooseTargetPath(offer, &overwriteApproved);
					return targetPath.empty() ? S_FALSE : S_OK;
				});
			}
		}
		if (m_connection != connection || m_sessionId != sessionId || m_receiverRequestId != requestId)
			return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
		if (FAILED(approval) || targetPath.empty())
		{
			m_receiverRequestId = 0;
			const bool missingDriveDir = approval == HRESULT_FROM_WIN32(ERROR_DIRECTORY);
			*status = missingDriveDir
				? L"上传已取消：请先选择一个远程磁盘目录。"
				: L"本机已取消或拒绝接收文件「" + offer.fileName + L"」。";
			finishManagedFile(requestId, false, *status);
			return sendCancel(requestId, missingDriveDir
				? L"select a target drive folder before uploading"
				: L"receiver denied the file offer");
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
		*status = L"已确认接收文件「" + offer.fileName + L"」（" + FormatByteSize(offer.fileSize) + L"），正在后台写入…";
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
		m_awaitingOfferApproval = false;
		m_bannerStage = RDSFileBannerStage::TransferringFileBannerStage;
		m_bannerFileName = m_source.offer().fileName;
		m_bannerTotalBytes = m_source.offer().fileSize;
		m_bannerDetail.clear();
		m_bannerExpiresAt = {};
		m_senderVerifying.store(false);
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
		*status = L"对方已确认接收「" + m_source.offer().fileName + L"」（共 "
			+ FormatByteSize(m_source.offer().fileSize) + L"），正在上传…";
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
		m_bannerStage = verified
			? RDSFileBannerStage::CompletedFileBannerStage
			: RDSFileBannerStage::FailedFileBannerStage;
		m_bannerFileName = m_source.offer().fileName;
		m_bannerTotalBytes = m_source.offer().fileSize;
		m_bannerDetail = verified ? L"" : L"SHA-256 校验未通过，请重试";
		m_bannerExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
		m_senderVerifying.store(false);
		*status = verified
			? L"文件传输完成：「" + m_source.offer().fileName + L"」（"
				+ FormatByteSize(m_source.offer().fileSize) + L"，SHA-256 校验通过）。"
			: L"文件「" + m_source.offer().fileName + L"」校验失败，请重试传输。";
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
		m_awaitingOfferApproval = false;
		m_pendingOfferName.clear();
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
			m_awaitingOfferApproval = false;
			m_bannerStage = RDSFileBannerStage::FailedFileBannerStage;
			m_bannerDetail = LocalizeFileCancelReason(reason);
			m_bannerExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(6);
			m_senderVerifying.store(false);
			m_pendingOfferName.clear();
			closeSource();
		}
		if (requestId == m_receiverRequestId)
		{
			stopReceiver();
			m_sink.cancel(true);
			m_receiverRequestId = 0;
		}
		*status = L"文件传输已中止：" + LocalizeFileCancelReason(reason) + L"。";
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
			? L"目标位置已存在同名文件或文件夹，原有数据已保留。"
			: m_receiverVerified
			? L"文件接收完成（SHA-256 校验通过）。"
			: L"文件接收失败：" + LocalizeFileCancelReason(FormatReceiverCancelReason(result, !m_receiverReady.load()))
				+ L"（" + FormatHexHresult(result) + L"）。";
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
			sendCancel(requestId, FormatReceiverCancelReason(m_receiverResult, true));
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
				sendCancel(requestId, FormatReceiverCancelReason(m_receiverResult, false));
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

std::wstring RDSFileTaskController::chooseTargetPath(const RDSFileOffer &offer, bool *overwriteApproved)
{
	*overwriteApproved = false;
#if defined(RDS_FILE_TASK_TEST_FIXTURE)
	if (AutoApproveTasks())
	{
		*overwriteApproved = true;
		return AutomaticReceivePath(offer);
	}
#endif
	const auto extension = std::filesystem::path(offer.fileName).extension().wstring();
	const bool isBackupArchive = _wcsicmp(extension.c_str(), L".rdsbackup") == 0;
	if (!isBackupArchive)
	{
		// Session-scoped authorized receive folder: authorize ONCE per session, then auto-save
		// subsequent files with safe non-overwriting duplicate naming ("name (1).ext") so
		// neither repeated save dialogs nor two-layer overwrite popups interrupt workflow.
		if (!IsUsableReceiveDirectory(m_authorizedReceiveDir))
		{
			m_authorizedReceiveDir.clear();
			const std::wstring defaultDir = DefaultSessionReceiveDirectory();
			const std::wstring title = L"授权本次会话的文件接收目录";
			const std::wstring prompt = L"远控端请求发送文件：「" + offer.fileName + L"」（"
				+ FormatByteSize(offer.fileSize) + L"）\n\n"
				+ L"默认接收目录：\n" + defaultDir + L"\n\n"
				+ L"• 点击「是」：授权该目录，本次会话后续发送的文件将自动保存并自动重命名同名文件（绝不覆盖原文件），无需重复确认。\n"
				+ L"• 点击「否」：手动选择其他接收目录（本次会话同样自动复用）。\n"
				+ L"• 点击「取消」：拒绝接收此文件。";
			const int decision = ShowSessionMessageBox(
				m_owner,
				prompt.c_str(),
				title.c_str(),
				MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1);
			std::wstring chosenDir;
			if (decision == IDYES)
			{
				std::error_code ec;
				std::filesystem::create_directories(defaultDir, ec);
				chosenDir = defaultDir;
			}
			else if (decision == IDNO)
			{
				if (!ChooseFileSystemFolder(DialogOwner(m_owner), L"选择本次会话的文件接收目录", &chosenDir))
					return {};
			}
			else
			{
				return {};
			}
			if (!IsUsableReceiveDirectory(chosenDir))
				return {};
			m_authorizedReceiveDir = chosenDir;
			if (m_receiveFolderCallback)
				m_receiveFolderCallback(FolderDisplayName(m_authorizedReceiveDir));
		}
		return ResolveNonOverwritingPath(m_authorizedReceiveDir, offer.fileName);
	}

	std::vector<wchar_t> path(32768, L'\0');
	if (offer.fileName.size() >= path.size())
		return std::wstring();
	std::copy(offer.fileName.begin(), offer.fileName.end(), path.begin());
	const std::wstring backupDirectory = LoadBackupStorageDirectory();
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	const auto title = SessionUiText(instance, IDS_SESSION_BACKUP_RECEIVE, L"Confirm backup storage destination")
		+ L" (" + FormatByteSize(offer.fileSize) + L")";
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
		m_senderVerifying.store(true);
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
