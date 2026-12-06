/*
 * File: remote_files_panel.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Display authorized remote files using the existing file task protocol.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_REMOTE_FILES_PANEL_H_
#define REMOTE_REMOTE_FILES_PANEL_H_

#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "remote/file_queue_store.h"

namespace remote
{
struct RDSRemoteFileActions
{
	std::function<HRESULT(const std::wstring &, std::wstring *)> browse;
	std::function<HRESULT(const std::wstring &, std::wstring *)> download;
	std::function<HRESULT(const std::wstring &, std::wstring *)> send;
	std::function<HRESULT(std::wstring *)> cancel;
	std::function<HRESULT(const RDSFileJob &, std::uint64_t *, std::wstring *)> beginJob;
	std::function<RDSFileProgress()> progress;
	std::function<void()> disconnect;
	std::function<void()> details;
};

class RDSRemoteFilesPanel
{
public:
	RDSRemoteFilesPanel() = default;
	~RDSRemoteFilesPanel();

	bool init(HWND parent, const std::wstring &queueKey, const std::wstring &peerCode, RDSRemoteFileActions actions,
		const std::wstring &initialLocalDirectory = {});
	void resize();
	void setDpi(int dpi);
	void setRequireHostAuth(bool requireHostAuth);
	void setCloseWindowOnly(bool closeWindowOnly);
	void handleShellDrop(HWND receiver, HDROP drop);
	void setReady(bool ready, bool managed);
	void setStatus(const std::wstring &status);
	void showListing(const std::wstring &rawListing);
	void requestFailed(const std::wstring &status);
	void tick();

private:
	struct RDSFileEntry
	{
		std::wstring name;
		std::wstring size;
		bool directory = false;
	};

	struct RDSLocalListing
	{
		std::vector<RDSFileEntry> entries;
		bool complete = false;
	};

	struct RDSFilePane
	{
		HWND title = nullptr;
		HWND combo = nullptr;
		HWND choose = nullptr;
		HWND up = nullptr;
		HWND refresh = nullptr;
		HWND path = nullptr;
		HWND list = nullptr;
		std::wstring directory;
		std::vector<RDSFileEntry> entries;
		std::vector<std::wstring> comboPaths;
	};

	struct RDSQueuedFile
	{
		RDSFileJob job;
		RDSFileProgress progress;
	};

	RDSRemoteFilesPanel(const RDSRemoteFilesPanel &) = delete;
	RDSRemoteFilesPanel &operator=(const RDSRemoteFilesPanel &) = delete;

	static LRESULT CALLBACK windowProcedure(HWND window, UINT message, WPARAM word, LPARAM parameter);
	LRESULT handleMessage(UINT message, WPARAM word, LPARAM parameter);
	bool createControls();
	HWND createControl(const wchar_t *type, UINT resource, DWORD style, int identifier);
	bool addColumns(HWND list, const std::vector<UINT> &headers);
	void layout(int width, int height);
	void switchTab(int tabIndex);
	void updateTabLabels();
	void populateLocalCombo();
	void populateRemoteCombo();
	void handleLocalComboSelection();
	void handleRemoteComboSelection();
	void paintPanelBackground(HDC context) const;
	void drawActionButton(const DRAWITEMSTRUCT &item) const;
	void updateControls();
	void updateProgressBar();
	void chooseLocalFolder();
	void pasteLocalPath();
	void pasteRemotePath();
	void selectAllEntries(RDSFilePane &pane);
	void enqueueCurrentLocalFolder();
	void refreshLocal(const std::wstring &path);
	static RDSLocalListing readLocalDirectory(const std::wstring &path, const std::atomic<bool> &cancelled);
	void pollLocalDirectory();
	void browse(const std::wstring &path);
	void browsePage(const std::wstring &path, const std::wstring &after, bool automatic);
	void browseUp(RDSFilePane &pane);
	void openSelectedFolder(RDSFilePane &pane);
	void openSelectedUploadRemoteFolder();
	void populateUploadRemoteFolders();
	void enqueueSelected(bool upload);
	std::vector<RDSFileJob> selectedJobs(bool upload) const;
	void enqueueJobs(std::vector<RDSFileJob> jobs, const std::wstring &directory);
	bool canDrop() const;
	bool isTransferDropTarget(bool upload, POINT point) const;
	void setDropTargetHovered(bool hovered);
	void beginDrag(bool upload);
	void endDrag();
	void acceptDrop(POINT point);
	void acceptShellDrop(HDROP drop, POINT point);
	bool reviewShellDrop(const std::vector<std::wstring> &paths, const std::wstring &directory);
	bool saveQueue() const;
	void updateQueueList();
	void updateQueueRow(std::size_t row);
	int selectedFailedJob() const;
	void resumeQueue(bool retrySelected);
	void finishQueueJob(std::size_t row, const RDSFileProgress &progress);
	void pauseQueue();
	void removeSelectedJob();
	void showEntries(RDSFilePane &pane);
	void handleActionResult(HRESULT result, const std::wstring &status);
	std::wstring formatRemoteDisplayPath(const std::wstring &relativePath) const;
	std::wstring buildTargetHintText() const;
	void updateTargetPrompt();
	void updateTargetHint();
	bool parseListing(const std::wstring &raw, std::wstring *path,
		std::wstring *scope, std::wstring *next, std::vector<RDSFileEntry> *entries,
		bool *limited, bool *allDrivesMode) const;
	std::wstring text(UINT resource) const;

	HWND m_window = nullptr;
	HINSTANCE m_instance = nullptr;
	HFONT m_font = nullptr;
	HFONT m_boldFont = nullptr;
	HBRUSH m_canvasBrush = nullptr;
	HBRUSH m_cardBrush = nullptr;
	HWND m_tabControl = nullptr;
	HWND m_targetTitle = nullptr;
	HWND m_targetHint = nullptr;
	HWND m_uploadRemoteList = nullptr;
	std::vector<RDSFileEntry> m_uploadRemoteFolders;
	std::wstring m_lastTargetHint;
	HWND m_progressBar = nullptr;
	RECT m_cardRect{};
	std::wstring m_directoryLabel;
	std::wstring m_fileLabel;
	int m_activeTab = 0;
	bool m_updatingCombos = false;
	std::future<RDSLocalListing> m_localScan;
	std::shared_ptr<std::atomic<bool>> m_cancelLocalScan;
	std::wstring m_requestedLocalDirectory;
	std::wstring m_refreshLocalDirectory;
	RDSFilePane m_local{};
	RDSFilePane m_remote{};
	HWND m_localPastePath = nullptr;
	HWND m_localSelectAll = nullptr;
	HWND m_remotePastePath = nullptr;
	HWND m_remoteSelectAll = nullptr;
	HWND m_uploadFolderButton = nullptr;
	HWND m_nextPage = nullptr;
	HWND m_queueList = nullptr;
	HWND m_queueTitle = nullptr;
	HWND m_downloadButton = nullptr;
	HWND m_sendButton = nullptr;
	HWND m_resumeButton = nullptr;
	HWND m_cancelButton = nullptr;
	HWND m_removeButton = nullptr;
	HWND m_detailsButton = nullptr;
	HWND m_historyButton = nullptr;
	HWND m_disconnectButton = nullptr;
	HWND m_statusLabel = nullptr;
	RDSRemoteFileActions m_actions{};
	std::wstring m_peerCode;
	std::wstring m_requestedPath;
	std::wstring m_requestedCursor;
	std::wstring m_remoteScope;
	std::wstring m_pageCursor;
	std::wstring m_nextCursor;
	RDSFileQueueStore m_store;
	std::vector<RDSQueuedFile> m_queue;
	std::vector<RDSFileJob> m_dragJobs;
	bool m_dropTargetHovered = false;
	std::size_t m_activeRow = 0;
	std::uint64_t m_activeId = 0;
	int m_dpi = 96;
	bool m_ready = false;
	bool m_managed = false;
	bool m_canSaveQueue = false;
	bool m_queueRunning = false;
	bool m_hasListing = false;
	bool m_browsePending = false;
	bool m_automaticBrowse = false;
	bool m_refreshRemoteListing = false;
	bool m_elevatedDropReview = false;
	bool m_dropReviewPending = false;
	bool m_historyWriteFailed = false;
	bool m_requireHostAuth = true;
	bool m_closeWindowOnly = false;
	bool m_allDrivesMode = false;
	bool m_initialDriveAutoEnterPending = false;
	std::vector<std::wstring> m_remoteDrives;
};
}

#endif // REMOTE_REMOTE_FILES_PANEL_H_
