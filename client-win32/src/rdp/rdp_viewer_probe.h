/*
 * File: rdp_viewer_probe.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Exercise the Windows RDP Viewer COM APIs.
 * SPDX-License-Identifier: MIT
 */

#ifndef CLIENT_WIN32_RDP_VIEWER_PROBE_H_
#define CLIENT_WIN32_RDP_VIEWER_PROBE_H_

#include <windows.h>
#include <rdpencomapi.h>
#include <ocidl.h>
#include <wrl/client.h>

#include <string>

#include "rdp/rdp_viewer_events.h"
#include "remote/rdp_whiteboard_channel.h"

namespace remote
{
RECT FitViewerToViewport(const SIZE &viewport, const SIZE &desktop);

class RDSViewerProbe
{
public:
	RDSViewerProbe();
	~RDSViewerProbe();

	HRESULT init();
	HRESULT initHosted(HWND parentWindow);
	HRESULT connect(const std::wstring &connectionString);
	HRESULT connect(const std::wstring &connectionString, const std::wstring &viewerName);
	HRESULT setTransportStream(IRDPSRAPITransportStream *stream);
	HRESULT connectUsingTransportStream(
		IRDPSRAPITransportStream *stream,
		const std::wstring &connectionString,
		const std::wstring &viewerName);
	void resize(int width, int height);
	void disconnect();
	bool isConnected() const;
	HWND surfaceWindow() const;
	HRESULT enableWhiteboard(RDSRdpWhiteboardChannel::Receive receive);
	HRESULT sendWhiteboard(const RDSWhiteboardMessage &message);
	RDSViewerConnectionState connectionState() const;
	HRESULT lastConnectionError() const;

private:
	RDSViewerProbe(const RDSViewerProbe &) = delete;
	RDSViewerProbe &operator=(const RDSViewerProbe &) = delete;
	HRESULT configureViewer();
	void layoutViewer();
	static LRESULT CALLBACK viewerHostProcedure(
		HWND window, UINT message, WPARAM wordParameter, LPARAM longParameter,
		UINT_PTR subclassId, DWORD_PTR referenceData);

	Microsoft::WRL::ComPtr<IRDPSRAPIViewer> m_viewer;
	Microsoft::WRL::ComPtr<IConnectionPoint> m_connectionPoint;
	Microsoft::WRL::ComPtr<RDSViewerEvents> m_events;
	DWORD m_eventCookie;
	HMODULE m_atlModule;
	HWND m_hostWindow;
	bool m_isConnected;
	RDSRdpWhiteboardChannel m_whiteboardChannel;
};
}

#endif // CLIENT_WIN32_RDP_VIEWER_PROBE_H_
