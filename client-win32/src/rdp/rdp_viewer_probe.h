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
#include <wrl/client.h>

#include <string>

namespace remote
{
class RDSViewerProbe
{
public:
	RDSViewerProbe();
	~RDSViewerProbe();

	HRESULT init();
	HRESULT initHosted(HWND parentWindow);
	HRESULT connect(const std::wstring &connectionString);
	HRESULT setTransportStream(IRDPSRAPITransportStream *stream);
	HRESULT connectUsingTransportStream(
		IRDPSRAPITransportStream *stream,
		const std::wstring &connectionString,
		const std::wstring &viewerName);
	void resize(int width, int height);
	void disconnect();
	bool isConnected() const;

private:
	RDSViewerProbe(const RDSViewerProbe &) = delete;
	RDSViewerProbe &operator=(const RDSViewerProbe &) = delete;

	Microsoft::WRL::ComPtr<IRDPSRAPIViewer> m_viewer;
	HMODULE m_atlModule;
	HWND m_hostWindow;
	bool m_isConnected;
};
}

#endif // CLIENT_WIN32_RDP_VIEWER_PROBE_H_
