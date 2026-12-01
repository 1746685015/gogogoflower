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

#include <functional>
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

	bool init(HWND parent, const std::wstring &queueKey, const std::wstring &peerCode, RDSRemoteFileActions actions);
	void resize();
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
	void refreshLocal(const std::wstring &path);
	void browse(const std::wstring &path);
	void browsePage(const std::wstring &path, const std::wstring &after, bool automatic);
	void browseUp(RDSFilePane &pane);
	void openSelectedFolder(RDSFilePane &pane);
	void enqueueSelected(bool upload);
	std::vector<RDSFileJob> selectedJobs(bool upload) const;
	void enqueueJobs(std::vector<RDSFileJob> jobs, const std::wstring &directory);
	bool canDrop() const;
	bool dropDirectory(const RDSFilePane &pane, POINT point, std::wstring *directory, int *folderRow) const;
	void highlightDropTarget(HWND list, int row);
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
	bool parseListing(const std::wstring &raw, std::wstring *path,
		std::wstring *scope, std::wstring *next, std::vector<RDSFileEntry> *entries, bool *limited) const;
	std::wstring text(UINT resource) const;

	HWND m_window = nullptr;
	HINSTANCE m_instance = nullptr;
	HFONT m_font = nullptr;
	HFONT m_boldFont = nullptr;
	HBRUSH m_canvasBrush = nullptr;
	HBRUSH m_cardBrush = nullptr;
	HWND m_tabControl = nullptr;
	HWND m_targetTitle = nullptr;
	HWND m_progressBar = nullptr;
	int m_activeTab = 0;
	bool m_updatingCombos = false;
	RDSFilePane m_local{};
	RDSFilePane m_remote{};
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
	HWND m_dropHighlightList = nullptr;
	int m_dropHighlightRow = -1;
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
};
}

#endif // REMOTE_REMOTE_FILES_PANEL_H_
