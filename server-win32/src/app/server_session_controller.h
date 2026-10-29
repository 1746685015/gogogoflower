/*
 * File: server_session_controller.h
 * Created by: Codex
 * Created on: 2026-10-29
 * Purpose: Connect the Server sharing session to the Relay-backed RDP transport.
 * SPDX-License-Identifier: MIT
 */

#ifndef SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_
#define SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_

#include <windows.h>
#include <wrl/client.h>

#include <string>
#include <vector>

#include "rdp/rdp_sharing_probe.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_app_controller.h"

namespace remote
{
class RDSServerSessionController final : public IRDSRelayApplicationController
{
public:
	RDSServerSessionController();
	virtual ~RDSServerSessionController() override;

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
	RDSServerSessionController(const RDSServerSessionController &) = delete;
	RDSServerSessionController &operator=(const RDSServerSessionController &) = delete;

	RDSRelayConnection *m_connection;
	RDSSharingProbe m_sharing;
	Microsoft::WRL::ComPtr<RDSRdpTransportStream> m_stream;
	bool m_controlGranted;
};
}

#endif // SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_
