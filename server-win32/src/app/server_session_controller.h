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

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "command/command_task_runner.h"
#include "rdp/rdp_sharing_probe.h"
#include "remote/file_task_controller.h"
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
	virtual HRESULT onPaired(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId) override;
	virtual bool onParticipantDisconnected(
		const RDSRelaySessionId &sessionId) override;
	virtual HRESULT onInvitation(
		RDSRelayConnection *connection,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) override;
	virtual HRESULT onControlMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId,
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual HRESULT onTaskMessage(
		RDSRelayConnection *connection,
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload,
		std::wstring *status) override;
	virtual void stop() override;
	virtual void resize(int width, int height) override;
	virtual bool supportsControlToggle() const override;
	virtual HRESULT toggleControl(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual HRESULT updateControlLease(
		std::wstring *status,
		std::wstring *nextButtonLabel) override;
	virtual bool supportsCommandSubmission() const override;
	virtual HRESULT submitCommand(
		const std::wstring &command,
		std::wstring *status) override;
	virtual HRESULT offerFile(
		const std::wstring &path,
		std::wstring *status) override;

private:
	RDSServerSessionController(const RDSServerSessionController &) = delete;
	RDSServerSessionController &operator=(const RDSServerSessionController &) = delete;
	struct RDSServerParticipant
	{
		std::wstring name;
		Microsoft::WRL::ComPtr<RDSRdpTransportStream> stream;
		std::unique_ptr<RDSFileTaskController> fileTasks;
		bool controlPending;
	};
	void runCommandTask(
		RDSRelaySessionId sessionId,
		std::uint64_t requestId,
		RDSCommandOffer offer);

	HWND m_sessionHost;
	RDSRelayConnection *m_connection;
	RDSSharingProbe m_sharing;
	std::map<RDSRelaySessionId, RDSServerParticipant> m_participants;
	RDSRelaySessionId m_controllerSessionId;
	std::chrono::seconds m_controlLeaseDuration;
	std::chrono::steady_clock::time_point m_controlLeaseExpires;
	RDSCommandTaskRunner m_commandRunner;
	std::thread m_commandWorker;
	std::atomic<bool> m_commandCancelRequested;
	std::atomic<bool> m_commandCanReply;
	std::mutex m_commandMutex;
	RDSRelaySessionId m_commandSessionId;
	std::uint64_t m_commandRequestId;
	bool m_commandActive;
	std::map<RDSRelaySessionId, std::set<std::uint64_t>> m_seenTaskIds;
};
}

#endif // SERVER_WIN32_APP_SERVER_SESSION_CONTROLLER_H_
