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
#include <vector>

#include "rdp/rdp_viewer_events.h"
#include "remote/rdp_display_options_channel.h"
#include "remote/rdp_whiteboard_channel.h"
#include "remote/relay_app_controller.h"

namespace remote
{
enum class RDSHostCursorKind
{
	UnknownHostCursorKind = 0,
	ArrowHostCursorKind,
	IBeamHostCursorKind,
	HandHostCursorKind,
	SizeWEHostCursorKind,
	SizeNSHostCursorKind,
	SizeNWSEHostCursorKind,
	SizeNESWHostCursorKind,
	WaitHostCursorKind,
	SizeAllHostCursorKind,
	CrossHostCursorKind,
	OtherHostCursorKind
};

struct RDSViewerCursorSharedState;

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
	HRESULT enableDisplayOptions(RDSRdpDisplayOptionsChannel::Receive receive,
		RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch);
	HRESULT sendDisplayOption(RDSDisplayOptionOperation operation);
	HRESULT sendBatch(const RDSRdpBatchMessage &message);
	HRESULT requestColorDepth(long bitsPerPixel);
	long colorDepth() const;
	void setCursorMode(RDSViewerCursorMode mode);
	RDSViewerCursorMode cursorMode() const;
	void setHostCursorKind(RDSHostCursorKind kind);
	RDSHostCursorKind hostCursorKind() const;
	void setHostCursorHidden(bool hidden);
	bool isHostCursorHidden() const;
	void focusViewer();
	void setDotCursorEnabled(bool enabled);
	bool isDotCursorEnabled() const;
	void refreshCursorHooks();
	RDSViewerConnectionState connectionState() const;
	HRESULT lastConnectionError() const;

private:
	RDSViewerProbe(const RDSViewerProbe &) = delete;
	RDSViewerProbe &operator=(const RDSViewerProbe &) = delete;
	HRESULT configureViewer();
	void layoutViewer();
	void ensureCustomCursors();
	void attachCursorSubclassToChildren();
	void resetCursorState();
	void notifyChildCursorRefresh();
	static BOOL CALLBACK attachCursorChildCallback(HWND child, LPARAM parameter);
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
	bool m_smartSizingEnabled;
	long m_colorDepth;
	RDSViewerCursorMode m_cursorMode;
	RDSHostCursorKind m_hostCursorKind;
	bool m_hostCursorHidden;
	int m_cursorPixelSize;
	HCURSOR m_dotCursor;
	HCURSOR m_hiddenCursor;
	std::vector<HCURSOR> m_retiredCursors;
	std::vector<HWND> m_subclassedChildren;
	RDSViewerCursorSharedState *m_cursorState;
	RDSRdpWhiteboardChannel m_whiteboardChannel;
	RDSRdpDisplayOptionsChannel m_displayOptionsChannel;
};
}

#endif // CLIENT_WIN32_RDP_VIEWER_PROBE_H_
