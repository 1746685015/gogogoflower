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

#include <cstdint>
#include <string>
#include <vector>

#include "rdp/rdp_viewer_events.h"
#include "remote/rdp_audio_channel.h"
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
		RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch,
		RDSRdpDisplayOptionsChannel::ReceiveTelemetry receiveTelemetry = {});
	HRESULT sendDisplayOption(RDSDisplayOptionOperation operation);
	HRESULT sendDisplayTelemetry(const RDSDisplayTelemetryMessage &message);
	HRESULT sendBatch(const RDSRdpBatchMessage &message);
	HRESULT enableAudio(RDSRdpAudioChannel::Receive receive);
	HRESULT sendAudioControl(RDSAudioChannelMessageKind kind);
	HRESULT requestColorDepth(long bitsPerPixel);
	long colorDepth() const;
	void setCursorMode(RDSViewerCursorMode mode);
	RDSViewerCursorMode cursorMode() const;
	void setControlGranted(bool granted);
	bool isControlGranted() const;
	void setHostCursorKind(RDSHostCursorKind kind);
	RDSHostCursorKind hostCursorKind() const;
	void setHostCursorHidden(bool hidden);
	bool isHostCursorHidden() const;
	void focusViewer();
	void setDotCursorEnabled(bool enabled);
	bool isDotCursorEnabled() const;
	void setScaleMode(RDSViewerScaleMode mode);
	RDSViewerScaleMode scaleMode() const;
	void setAvoidSmallUpscale(bool avoid);
	void setWheelCoalescing(bool enabled, UINT windowMs = 45U);
	std::uint64_t paintFrameCount() const;
	bool hasPaintCounter() const;
	bool isHardwareModeEnabled() const;
	bool supportsGfxDecoding() const;
	bool supportsAvcDecoding() const;
	bool isSmartSizingActive() const;
	ULONG appliedZoomLevel() const;
	bool isViewportSmallerThanDesktop() const;
	bool queryWhiteboardGeometry(RECT *clipBounds, RECT *desktopBounds) const;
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
	bool m_innerHardwareModeApplied = false;
	bool m_innerLegacySettingsApplied = false;
	bool m_wheelCoalescingEnabled = false;
	UINT m_wheelCoalesceMs = 45U;
	bool m_avoidSmallUpscale = false;
	ULONG m_appliedZoomLevel = 100UL;
	bool m_zoomLevelUnsupported = false;
	SIZE m_zoomBaseSize{};
	SIZE m_lastReportedDesktop{};
	RECT m_lastHostBounds{};
	long m_colorDepth;
	RDSViewerCursorMode m_cursorMode;
	RDSViewerScaleMode m_scaleMode = RDSViewerScaleMode::SmartFillScaleMode;
	bool m_controlGranted;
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
	RDSRdpAudioChannel m_audioChannel;
};
}

#endif // CLIENT_WIN32_RDP_VIEWER_PROBE_H_
