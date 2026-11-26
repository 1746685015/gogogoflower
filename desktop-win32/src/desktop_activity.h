/*
 * File: desktop_activity.h
 * Created by: Codex
 * Created on: 2026-11-25
 * Purpose: Manage favorite devices and the local outgoing connection history.
 * SPDX-License-Identifier: MIT
 */

#ifndef DESKTOP_WIN32_DESKTOP_ACTIVITY_H_
#define DESKTOP_WIN32_DESKTOP_ACTIVITY_H_

#include <windows.h>

#include <string>
#include <vector>

namespace remote
{
struct RDSRecentTarget
{
	std::wstring code;
	bool files = false;
};

class RDSDesktopActivity
{
public:
	void init(const wchar_t *settingsPath);
	void beginConnection(const RDSRecentTarget &target);
	void updateConnection(bool active, bool authenticated, bool everAuthenticated);
	bool pickTarget(HWND owner, HINSTANCE instance, const RDSRecentTarget &current, RDSRecentTarget *selected);

private:
	enum class RDSHistoryState : wchar_t
	{
		ConnectingHistoryState = L'0',
		ConnectedHistoryState,
		EndedHistoryState,
		FailedHistoryState
	};

	struct RDSHistoryEntry
	{
		RDSRecentTarget target;
		std::wstring started;
		RDSHistoryState state = RDSHistoryState::ConnectingHistoryState;
	};

	static INT_PTR CALLBACK dialogProcedure(HWND dialog, UINT message, WPARAM word, LPARAM parameter);
	void refreshLists(HWND dialog) const;
	bool save() const;

	std::wstring m_settingsPath;
	std::vector<RDSRecentTarget> m_favorites;
	std::vector<RDSHistoryEntry> m_history;
	bool m_tracking = false;
};
}

#endif // DESKTOP_WIN32_DESKTOP_ACTIVITY_H_
