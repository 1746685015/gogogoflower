/*
 * File: client_session_controller.h
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Connect the Client Viewer to the Relay-backed RDP transport.
 * SPDX-License-Identifier: MIT
 */

#ifndef CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_
#define CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_

#include <windows.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "rdp/rdp_viewer_probe.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_app_controller.h"

namespace remote
{
class RDSClientSessionController final : public IRDSRelayApplicationController
{
public:
	RDSClientSessionController();
	virtual ~RDSClientSessionController() override;

	virtual HRESULT initialize(HWND sessionHost) override;
	virtual HRESULT onPaired(RDSRelayConnection *connection) override;
	virtual HRESULT onInvitation(
		RDSRelayConnection *connection,
		const std::vector<std::uint8_t> &invitation) override;
	virtual void stop() override;
	virtual void resize(int width, int height) override;
	virtual bool supportsControlToggle() const override;
	virtual HRESULT toggleControl(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;

private:
	RDSClientSessionController(const RDSClientSessionController &) = delete;
	RDSClientSessionController &operator=(const RDSClientSessionController &) = delete;

	HWND m_sessionHost;
	RDSRelayConnection *m_connection;
	RDSViewerProbe m_viewer;
	Microsoft::WRL::ComPtr<RDSRdpTransportStream> m_stream;
};
}

#endif // CLIENT_WIN32_APP_CLIENT_SESSION_CONTROLLER_H_
