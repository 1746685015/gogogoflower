/*
 * File: rdp_viewer_events.h
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Track actual RDP Viewer connection events independently of Connect acceptance.
 * SPDX-License-Identifier: MIT
 */

#ifndef CLIENT_WIN32_RDP_RDP_VIEWER_EVENTS_H_
#define CLIENT_WIN32_RDP_RDP_VIEWER_EVENTS_H_

#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/implements.h>

#include <atomic>

namespace remote
{
constexpr UINT VIEWER_DESKTOP_SIZE_MESSAGE = WM_APP + 0x52U;

enum class RDSViewerConnectionState
{
	IdleViewerConnectionState = 0,
	ConnectingViewerConnectionState,
	EstablishedViewerConnectionState,
	AuthenticatedViewerConnectionState,
	FailedViewerConnectionState,
	ClosedViewerConnectionState
};

class RDSViewerEvents final
	: public Microsoft::WRL::RuntimeClass<
		Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, _IRDPSessionEvents>
{
public:
	explicit RDSViewerEvents(HWND layoutWindow);
	void beginConnection();
	RDSViewerConnectionState state() const;
	HRESULT lastError() const;
	SIZE desktopSize() const;
	virtual HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *count) override;
	virtual HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT index, LCID locale, ITypeInfo **typeInfo) override;
	virtual HRESULT STDMETHODCALLTYPE GetIDsOfNames(
		REFIID interfaceId, LPOLESTR *names, UINT count, LCID locale, DISPID *identifiers) override;
	virtual HRESULT STDMETHODCALLTYPE Invoke(
		DISPID identifier, REFIID interfaceId, LCID locale, WORD flags, DISPPARAMS *parameters,
		VARIANT *result, EXCEPINFO *exception, UINT *argumentError) override;

private:
	void updateDesktopSize(const SIZE &size);

	const HWND m_layoutWindow;
	std::atomic<RDSViewerConnectionState> m_state;
	std::atomic<HRESULT> m_lastError;
	std::atomic<SIZE> m_desktopSize;
};
}

#endif // CLIENT_WIN32_RDP_RDP_VIEWER_EVENTS_H_
