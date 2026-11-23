/*
 * File: rdp_transport_probe.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify RDP Sharing can exchange protocol bytes through the Relay transport stream.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "rdp/rdp_sharing_probe.h"
#include "rdp/rdp_viewer_probe.h"
#include "remote/com_apartment.h"
#include "remote/file_task_controller.h"
#include "remote/invitation_xml.h"
#include "remote/kcp_udp_session.h"
#include "remote/loopback_bridge.h"
#include "remote/rdp_transport_stream.h"
#include "remote/relay_connection.h"
#include "remote/transport_readiness.h"

namespace
{
class RDSRdpRelayObserver final
	: public remote::IRDSRelayConnectionObserver
	, public remote::IRDSRelayInvitationObserver
	, public remote::IRDSRelayDataOfferObserver
	, public remote::IRDSRelayTaskObserver
{
public:
	RDSRdpRelayObserver();
	virtual ~RDSRdpRelayObserver() override;

	virtual void onRelayEvent(const remote::RDSRelayEvent &event) override;
	virtual void onRelayInvitation(
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation) override;
	virtual void onRelayDataOffer(
		const remote::RDSRelaySessionId &sessionId,
		const remote::RDSDataOffer &offer) override;
	virtual void onRelayTaskMessage(
		remote::RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const remote::RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload) override;
	bool getDataOffer(remote::RDSDataOffer *offer) const;
	std::vector<std::uint8_t> readyMessage(remote::RDSRelayMessageType type) const;
	bool isPaired() const;
	bool hasFailed() const;
	bool hasInvitation() const;
	unsigned int resetCount() const;
	remote::RDSRelaySessionId sessionId() const;
	std::vector<std::uint8_t> takeInvitation();
	void attachFiles(remote::RDSFileTaskController *files);
	void stopFiles();
	HRESULT offerFile(const std::wstring &path);
	HRESULT pollFiles();
	bool outgoingFileVerified() const;

private:
	std::atomic<bool> m_paired;
	std::atomic<bool> m_failed;
	std::atomic<unsigned int> m_resets;
	mutable std::mutex m_mutex;
	std::vector<std::uint8_t> m_invitation;
	remote::RDSRelaySessionId m_sessionId;
	remote::RDSDataOffer m_offer;
	bool m_hasOffer;
	std::map<remote::RDSRelayMessageType, std::vector<std::uint8_t>> m_readyMessages;
	std::mutex m_fileMutex;
	remote::RDSFileTaskController *m_files;
	std::atomic<bool> m_outgoingFileVerified;
};

RDSRdpRelayObserver::RDSRdpRelayObserver()
	: m_paired(false)
	, m_failed(false)
	, m_resets(0)
	, m_mutex()
	, m_invitation()
	, m_sessionId()
	, m_offer()
	, m_hasOffer(false)
	, m_readyMessages()
	, m_fileMutex()
	, m_files(nullptr)
	, m_outgoingFileVerified(false)
{
}

void RDSRdpRelayObserver::onRelayInvitation(
	const remote::RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (sessionId == m_sessionId)
		m_invitation = invitation;
}

RDSRdpRelayObserver::~RDSRdpRelayObserver() = default;

void RDSRdpRelayObserver::onRelayDataOffer(
	const remote::RDSRelaySessionId &sessionId,
	const remote::RDSDataOffer &offer)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_sessionId = sessionId;
	m_offer = offer;
	m_hasOffer = true;
}

void RDSRdpRelayObserver::onRelayTaskMessage(
	remote::RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const remote::RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	const bool fileMessage = messageType == remote::RDSRelayMessageType::FileOfferRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileAcceptRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileChunkRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileAckRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileFinishRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileVerifyRelayMessageType
		|| messageType == remote::RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == remote::RDSRelayMessageType::TaskErrorRelayMessageType;
	if (fileMessage)
	{
		std::lock_guard<std::mutex> fileLock(m_fileMutex);
		std::wstring status;
		const HRESULT result = m_files != nullptr && sessionId == this->sessionId()
			? m_files->handleMessage(messageType, requestId, payload, &status) : E_UNEXPECTED;
		if (FAILED(result))
		{
			std::wcerr << L"Concurrent file message failed, type=" << static_cast<int>(messageType)
				<< L", HRESULT=" << static_cast<unsigned long>(result) << L".\n";
			m_failed.store(true);
		}
		else if (messageType == remote::RDSRelayMessageType::FileVerifyRelayMessageType)
		{
			m_outgoingFileVerified.store(true);
		}
		return;
	}
	std::lock_guard<std::mutex> lock(m_mutex);
	if ((messageType != remote::RDSRelayMessageType::TransportReadyRelayMessageType
			&& messageType != remote::RDSRelayMessageType::ViewerReadyRelayMessageType
			&& messageType != remote::RDSRelayMessageType::StreamingRelayMessageType
			&& messageType != remote::RDSRelayMessageType::DataLeaseRelayMessageType)
		|| (messageType != remote::RDSRelayMessageType::DataLeaseRelayMessageType
			&& requestId != remote::TRANSPORT_READY_REQUEST_ID) || sessionId != m_sessionId)
	{
		m_failed.store(true);
		return;
	}
	m_readyMessages[messageType] = payload;
}

void RDSRdpRelayObserver::attachFiles(remote::RDSFileTaskController *files)
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	m_files = files;
}

void RDSRdpRelayObserver::stopFiles()
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	if (m_files != nullptr)
		m_files->stop();
	m_files = nullptr;
}

HRESULT RDSRdpRelayObserver::offerFile(const std::wstring &path)
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	std::wstring status;
	return m_files != nullptr ? m_files->offerFile(path, &status) : E_UNEXPECTED;
}

HRESULT RDSRdpRelayObserver::pollFiles()
{
	std::lock_guard<std::mutex> lock(m_fileMutex);
	std::wstring status;
	return m_files != nullptr ? m_files->pollPreparation(&status) : S_FALSE;
}

bool RDSRdpRelayObserver::outgoingFileVerified() const
{
	return m_outgoingFileVerified.load();
}

class RDSProbeFileScope final
{
public:
	explicit RDSProbeFileScope(RDSRdpRelayObserver *observer)
		: m_observer(observer)
	{
	}

	~RDSProbeFileScope()
	{
		m_observer->stopFiles();
	}

private:
	RDSProbeFileScope(const RDSProbeFileScope &) = delete;
	RDSProbeFileScope &operator=(const RDSProbeFileScope &) = delete;
	RDSRdpRelayObserver *m_observer;
};

bool WriteProbeFile(const std::wstring &path, std::uint64_t length, std::uint8_t seed)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	std::array<std::uint8_t, 64 * 1024> buffer{};
	for (std::size_t index = 0; index < buffer.size(); ++index)
		buffer[index] = static_cast<std::uint8_t>(index * 17 + seed);
	bool success = true;
	while (length != 0)
	{
		const DWORD count = static_cast<DWORD>((std::min<std::uint64_t>)(length, buffer.size()));
		DWORD written = 0;
		if (!WriteFile(file, buffer.data(), count, &written, nullptr) || written != count)
		{
			success = false;
			break;
		}
		length -= written;
	}
	CloseHandle(file);
	return success;
}

bool RDSRdpRelayObserver::getDataOffer(remote::RDSDataOffer *offer) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (offer == nullptr || !m_hasOffer)
		return false;
	*offer = m_offer;
	return true;
}

std::vector<std::uint8_t> RDSRdpRelayObserver::readyMessage(remote::RDSRelayMessageType type) const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	const auto message = m_readyMessages.find(type);
	return message == m_readyMessages.end() ? std::vector<std::uint8_t>() : message->second;
}

void RDSRdpRelayObserver::onRelayEvent(const remote::RDSRelayEvent &event)
{
	if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_sessionId = event.sessionId;
		m_paired.store(true);
	}
	else if (event.type == remote::RDSRelayEventType::SessionResetRelayEventType)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_invitation.clear();
		m_readyMessages.clear();
		m_hasOffer = false;
		m_paired.store(false);
		m_resets.fetch_add(1);
	}
	else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
	{
		std::wcerr << L"Relay reported a probe error: " << event.message << L"\n";
		m_failed.store(true);
	}
	else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType
		&& !m_paired.load())
		m_failed.store(true);
}

bool RDSRdpRelayObserver::isPaired() const
{
	return m_paired.load();
}

bool RDSRdpRelayObserver::hasFailed() const
{
	return m_failed.load();
}

bool RDSRdpRelayObserver::hasInvitation() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return !m_invitation.empty();
}

unsigned int RDSRdpRelayObserver::resetCount() const
{
	return m_resets.load();
}

remote::RDSRelaySessionId RDSRdpRelayObserver::sessionId() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_sessionId;
}

std::vector<std::uint8_t> RDSRdpRelayObserver::takeInvitation()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	std::vector<std::uint8_t> invitation;
	invitation.swap(m_invitation);
	return invitation;
}

bool ParsePort(const wchar_t *text, std::uint16_t *port)
{
	if (text == nullptr || port == nullptr)
		return false;
	wchar_t *end = nullptr;
	const unsigned long parsedPort = std::wcstoul(text, &end, 10);
	if (end == text || *end != L'\0' || parsedPort == 0 || parsedPort > 65535)
		return false;
	*port = static_cast<std::uint16_t>(parsedPort);
	return true;
}

bool WaitWithMessages(
	const std::function<bool()> &completed,
	const std::function<bool()> &failed,
	std::chrono::seconds timeout)
{
	const std::chrono::steady_clock::time_point deadline =
		std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (completed())
			return true;
		if (failed())
			return false;

		MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
		MSG message = {};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
	}
	return completed();
}

void PrintFailure(const wchar_t *operation, HRESULT result)
{
	std::wcerr << operation << L" failed with HRESULT 0x"
		<< std::hex << std::uppercase << static_cast<unsigned long>(result) << L"\n";
}

bool WideToUtf8(const std::wstring &value, std::vector<std::uint8_t> *utf8Value)
{
	if (utf8Value == nullptr || value.empty())
		return false;
	const int requiredSize = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		nullptr,
		0,
		nullptr,
		nullptr);
	if (requiredSize <= 0)
		return false;
	utf8Value->resize(static_cast<std::size_t>(requiredSize));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		reinterpret_cast<char *>(utf8Value->data()),
		requiredSize,
		nullptr,
		nullptr) == requiredSize;
}

bool Utf8ToWide(const std::vector<std::uint8_t> &value, std::wstring *wideValue)
{
	if (wideValue == nullptr || value.empty())
		return false;
	const char *text = reinterpret_cast<const char *>(value.data());
	const int textSize = static_cast<int>(value.size());
	const int requiredSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textSize,
		nullptr,
		0);
	if (requiredSize <= 0)
		return false;
	wideValue->resize(static_cast<std::size_t>(requiredSize));
	return MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textSize,
		wideValue->data(),
		requiredSize) == requiredSize;
}

void ClearSensitiveBytes(std::vector<std::uint8_t> *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size());
	value->clear();
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr || value->empty())
		return;
	SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
	value->clear();
}

bool StartTestKcpTransport(
	remote::RDSRelayConnection *connection,
	RDSRdpRelayObserver *observer,
	const remote::RDSDataOffer &offer,
	bool withholdReady,
	remote::RDSTransportReadiness *readiness,
	remote::RDSKcpUdpSession *session)
{
	// Fixed fixture secrets are restricted to this probe; production uses authenticated ephemeral ECDH.
	std::array<std::uint8_t, 32> sharedSecret = {};
	std::array<std::uint8_t, 32> transcriptHash = {};
	sharedSecret.fill(0xA1);
	transcriptHash.fill(0xB2);
	const auto sessionId = observer->sessionId();
	remote::RDSAeadKeyMaterial keys;
	if (remote::DeriveAeadKeyMaterial(
		sharedSecret.data(), sharedSecret.size(), transcriptHash.data(), transcriptHash.size(),
		sessionId, offer.routeId, offer.generation, offer.conversationId, offer.role, 1, &keys)
			!= remote::RDSAeadResult::SuccessAeadResult
		|| !readiness->init(sessionId, offer, keys.keyEpoch())
		|| session->start(offer, std::move(keys)) != ERROR_SUCCESS)
	{
		return false;
	}
	const bool active = WaitWithMessages(
		[session]() { return session->state() == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState; },
		[session, observer, sessionId]() {
			return observer->hasFailed()
				|| observer->sessionId() != sessionId
				|| session->state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
		},
		std::chrono::seconds(remote::TRANSPORT_READY_TIMEOUT_SECONDS));
	std::vector<std::uint8_t> payload;
	if (!active)
	{
		return false;
	}
	if (!withholdReady && (!readiness->markLocalReady(&payload)
		|| connection->sendTaskMessage(remote::RDSRelayMessageType::TransportReadyRelayMessageType,
			remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS))
	{
		return false;
	}
	return WaitWithMessages(
		[observer, readiness]() {
			return readiness->receivePeerReady(observer->readyMessage(
				remote::RDSRelayMessageType::TransportReadyRelayMessageType));
		},
		[observer, sessionId]() {
			return observer->hasFailed() || !observer->isPaired() || observer->sessionId() != sessionId;
		},
		std::chrono::seconds(remote::TRANSPORT_READY_TIMEOUT_SECONDS)) && readiness->isReady();
}
}

int wmain(int argumentCount, wchar_t *arguments[])
{
	if (argumentCount != 5 && argumentCount != 6)
	{
		std::wcerr << L"Usage: rdp_transport_probe <server|client> <host> <port> <test-key> "
			L"[--withhold-ready|--withhold-viewer-ready|--fallback-ready|--fallback-ack=proxy-port|--lease-hold=seconds]\n";
		return 1;
	}
	const bool withholdReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--withhold-ready";
	const bool withholdViewerReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--withhold-viewer-ready";
	const bool fallbackReady = argumentCount == 6 && std::wstring(arguments[5]) == L"--fallback-ready";
	const std::wstring option = argumentCount == 6 ? arguments[5] : L"";
	const std::wstring ackPrefix = L"--fallback-ack=";
	const bool fallbackAck = option.compare(0, ackPrefix.size(), ackPrefix) == 0;
	const std::wstring leasePrefix = L"--lease-hold=";
	const bool testLease = option.compare(0, leasePrefix.size(), leasePrefix) == 0;
	std::uint16_t leaseHoldSeconds = 0;
	if (testLease && (!ParsePort(option.c_str() + leasePrefix.size(), &leaseHoldSeconds) || leaseHoldSeconds > 120))
		return 1;
	std::uint16_t proxyPort = 0;
	if (fallbackAck && !ParsePort(option.c_str() + ackPrefix.size(), &proxyPort))
		return 1;
	if (argumentCount == 6 && !withholdReady && !withholdViewerReady && !fallbackReady && !fallbackAck && !testLease)
		return 1;

	remote::RDSRelayRole role;
	const std::wstring roleText(arguments[1]);
	if (roleText == L"server")
		role = remote::RDSRelayRole::ServerRelayRole;
	else if (roleText == L"client")
		role = remote::RDSRelayRole::ClientRelayRole;
	else
		return 2;

	std::uint16_t port = 0;
	if (!ParsePort(arguments[3], &port))
		return 3;

	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	bool loopback = false;
	if (!remote::LoadLoopbackBackend(&loopback))
		return 1;
	if (!apartment.isInitialized())
	{
		PrintFailure(L"CoInitializeEx", apartment.result());
		return 4;
	}

	RDSRdpRelayObserver observer;
	remote::RDSRelayConnection connection(&observer);
	remote::RDSFileTaskController files(L"rdp-file-probe", role == remote::RDSRelayRole::ServerRelayRole);
	RDSProbeFileScope fileScope(&observer);
	connection.setInvitationObserver(&observer);
	connection.setDataOfferObserver(&observer);
	connection.setTaskObserver(&observer);
	const auto connectionStarted = std::chrono::steady_clock::now();
	const int startResult = connection.start(role, arguments[2], port, arguments[4]);
	if (startResult != ERROR_SUCCESS)
		return 8;

	const bool paired = WaitWithMessages(
		[&observer]() { return observer.isPaired(); },
		[&observer]() { return observer.hasFailed(); },
		std::chrono::seconds(10));
	if (!paired)
	{
		connection.stop();
		return 9;
	}
	const auto connectionPaired = std::chrono::steady_clock::now();
	remote::RDSRelaySessionId sessionId = observer.sessionId();
	wchar_t fileRoot[32768] = {};
	GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_DIRECTORY", fileRoot, 32768);
	wchar_t fileSizeValue[16] = {};
	std::uint16_t fileMiB = 0;
	if (GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_MIB", fileSizeValue, 16) != 0)
	{
		if (!ParsePort(fileSizeValue, &fileMiB) || fileMiB > 1024
			|| GetEnvironmentVariableW(L"RDS_TEST_STREAM_FILE_DIRECTORY", fileRoot, 32768) == 0)
		{
			return 19;
		}
		SetEnvironmentVariableW(L"RDS_TASK_AUTO_APPROVE", L"1");
		SetEnvironmentVariableW(L"RDS_TASK_RECEIVE_DIRECTORY", fileRoot);
		files.initialize(nullptr, &connection, sessionId);
		observer.attachFiles(&files);
	}
	remote::RDSDataOffer offer;
	remote::RDSKcpUdpSessionConfiguration kcpConfiguration;
	const bool testKeyRotation = GetEnvironmentVariableW(L"RDS_TEST_KEY_ROTATION", nullptr, 0) != 0;
	if (testKeyRotation)
		kcpConfiguration.keyUpdateIntervalMilliseconds = 5000;
	if (fallbackAck)
		kcpConfiguration.acknowledgementTimeoutMilliseconds = 1000;
	remote::RDSKcpUdpSession kcpSession(kcpConfiguration);
	remote::RDSTransportReadiness readiness;
	remote::RDSLoopbackBridge bridge;
	Microsoft::WRL::ComPtr<remote::RDSRdpTransportStream> stream;
	bool usesKcp = false;
	if (observer.getDataOffer(&offer))
	{
		wchar_t testProxy[16] = {};
		if (role == remote::RDSRelayRole::ClientRelayRole
			&& GetEnvironmentVariableW(L"RDS_TEST_UDP_PROXY", testProxy, 16) != 0)
		{
			std::uint16_t testPort = 0;
			if (!ParsePort(testProxy, &testPort))
				return 9;
			offer.address = "127.0.0.1:" + std::to_string(testPort);
		}
		if (fallbackAck && role == remote::RDSRelayRole::ClientRelayRole)
			offer.address = "127.0.0.1:" + std::to_string(proxyPort);
		const bool suppressReady = withholdReady || (fallbackReady && role == remote::RDSRelayRole::ClientRelayRole);
		bool transportReady = StartTestKcpTransport(
			&connection, &observer, offer, suppressReady, &readiness, &kcpSession);
		if (transportReady && testLease)
		{
			bool renewed = false;
			bool leaseFailed = false;
			const auto holdDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(leaseHoldSeconds);
			if (!WaitWithMessages([&]() {
				const auto lease = observer.readyMessage(remote::RDSRelayMessageType::DataLeaseRelayMessageType);
				if (!lease.empty())
				{
					leaseFailed = kcpSession.renewLease(lease) != ERROR_SUCCESS;
					renewed = !leaseFailed;
				}
				return std::chrono::steady_clock::now() >= holdDeadline && renewed && !leaseFailed;
			}, [&]() {
				return leaseFailed || observer.hasFailed()
					|| kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
			}, std::chrono::seconds(leaseHoldSeconds + 2))
				|| static_cast<std::int64_t>(std::time(nullptr)) < offer.expiresAtUnix)
			{
				return 17;
			}
			std::wcerr << L"KCP lease renewed beyond original route expiration.\n";
			if (testKeyRotation)
			{
				const auto metrics = kcpSession.metrics();
				if (metrics.kcp.transmitKeyEpoch < 3 || metrics.kcp.receiveKeyEpoch < 3)
					return 18;
				std::wcerr << L"KCP traffic keys rotated in both directions without replacing the session.\n";
			}
		}
		if (transportReady && fallbackAck)
		{
			const std::array<std::uint8_t, 8> unacknowledgedData = {1, 2, 3, 4, 5, 6, 7, 8};
			if (kcpSession.write(unacknowledgedData.data(), unacknowledgedData.size()) != ERROR_SUCCESS
				|| !WaitWithMessages([&]() {
					return kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState;
				}, [&]() { return observer.hasFailed(); }, std::chrono::seconds(5))
				|| kcpSession.lastError() != WSAETIMEDOUT
				|| kcpSession.metrics().kcp.pendingSendSegments == 0)
			{
				return 16;
			}
			std::wcerr << L"UDP DATA blackhole detected by ACK timeout.\n";
			transportReady = false;
		}
		if (!transportReady)
		{
			kcpSession.stop();
			if (!fallbackReady && !fallbackAck)
			{
				connection.closeSession(sessionId);
				connection.stop();
				std::wcerr << L"KCP transport readiness failed.\n";
				return 13;
			}
			if (role == remote::RDSRelayRole::ClientRelayRole)
			{
				if (connection.requestTlsFallback(sessionId,
					remote::RDSTransportFailureReason::TimeoutTransportFailureReason) != ERROR_SUCCESS)
				{
					return 15;
				}
			}
			if (!WaitWithMessages([&]() { return observer.isPaired() && observer.sessionId() != sessionId; },
				[&]() { return observer.hasFailed(); }, std::chrono::seconds(20)) || observer.resetCount() != 1)
			{
				connection.stop();
				return 15;
			}
			sessionId = observer.sessionId();
			readiness = remote::RDSTransportReadiness();
			if (!readiness.initTls(sessionId, role == remote::RDSRelayRole::ServerRelayRole
				? remote::RDSDataEndpointRole::ServerDataEndpointRole : remote::RDSDataEndpointRole::ClientDataEndpointRole))
			{
				return 15;
			}
			stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&connection, sessionId);
			std::wcerr << L"Fallback replaced session and stopped KCP before TLS/TCP RDP startup.\n";
		}
		else
		{
			stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&kcpSession);
			usesKcp = true;
			std::wcerr << L"Both KCP transports ready before RDP startup.\n";
		}
	}
	else
	{
		readiness.initTls(sessionId, role == remote::RDSRelayRole::ServerRelayRole
			? remote::RDSDataEndpointRole::ServerDataEndpointRole
			: remote::RDSDataEndpointRole::ClientDataEndpointRole);
		stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&connection, sessionId);
	}
	if (!stream)
	{
		connection.stop();
		return 7;
	}

	remote::RDSSharingProbe sharingProbe;
	remote::RDSViewerProbe viewerProbe;
	HWND viewerParent = nullptr;
	HRESULT result = S_OK;
	if (role == remote::RDSRelayRole::ServerRelayRole)
		result = sharingProbe.init();
	else
	{
		viewerParent = CreateWindowExW(
			0,
			L"STATIC",
			L"RDP transport probe host",
			WS_OVERLAPPED,
			CW_USEDEFAULT,
			CW_USEDEFAULT,
			800,
			600,
			nullptr,
			nullptr,
			GetModuleHandleW(nullptr),
			nullptr);
		if (viewerParent == nullptr)
			result = HRESULT_FROM_WIN32(GetLastError());
		else
			result = viewerProbe.initHosted(viewerParent);
	}
	if (FAILED(result))
	{
		PrintFailure(L"RDP COM initialization", result);
		stream->detachConnection();
		connection.stop();
		return 5;
	}
	std::wcerr << L"RDP COM host initialized.\n";
	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = sharingProbe.open();
		if (FAILED(result))
		{
			PrintFailure(L"IRDPSRAPISharingSession::Open", result);
			stream->detachConnection();
			connection.stop();
			return 6;
		}
	}

	std::wstring connectionString;
	std::uint16_t localRdpPort = 0;
	std::wstring localRdpAddress;
	if (!readiness.beginViewerStartup())
		return 14;
	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = sharingProbe.createInvitation(&connectionString);
		if (SUCCEEDED(result) && loopback)
			result = remote::GetInvitationTcpEndpoint(connectionString, &localRdpAddress, &localRdpPort);
		std::vector<std::uint8_t> encodedInvitation;
		if (FAILED(result) || !WideToUtf8(connectionString, &encodedInvitation))
		{
			ClearSensitiveString(&connectionString);
			stream->detachConnection();
			connection.stop();
			return 12;
		}
		ClearSensitiveString(&connectionString);
		const int invitationResult = connection.sendInvitation(
			sessionId,
			encodedInvitation);
		ClearSensitiveBytes(&encodedInvitation);
		if (invitationResult != ERROR_SUCCESS)
		{
			stream->detachConnection();
			connection.stop();
			return 12;
		}
	}
	else
	{
		const bool invitationReceived = WaitWithMessages(
			[&observer]() { return observer.hasInvitation(); },
			[&observer]() { return observer.hasFailed(); },
			std::chrono::seconds(10));
		std::vector<std::uint8_t> encodedInvitation = observer.takeInvitation();
		if (!invitationReceived || !Utf8ToWide(encodedInvitation, &connectionString))
		{
			ClearSensitiveBytes(&encodedInvitation);
			stream->detachConnection();
			connection.stop();
			return 12;
		}
		ClearSensitiveBytes(&encodedInvitation);
	}

	if (role == remote::RDSRelayRole::ServerRelayRole)
	{
		result = loopback ? bridge.connect(stream.Get(), localRdpAddress, localRdpPort)
			: sharingProbe.connectUsingTransportStream(stream.Get(), L"RelayViewers", L"RelayViewer");
	}
	else
	{
		if (loopback)
		{
			result = bridge.listen(stream.Get());
			std::wstring localInvitation;
			if (SUCCEEDED(result))
				result = remote::RewriteInvitationForLoopback(connectionString, bridge.port(), &localInvitation);
			if (SUCCEEDED(result))
				result = viewerProbe.connect(localInvitation, L"RelayViewer");
			ClearSensitiveString(&localInvitation);
		}
		else
		{
			result = viewerProbe.connectUsingTransportStream(stream.Get(), connectionString, L"RelayViewer");
		}
	}
	ClearSensitiveString(&connectionString);
	if (FAILED(result))
	{
		PrintFailure(L"RDP custom transport connection", result);
		stream->detachConnection();
		connection.stop();
		return 10;
	}
	std::wcerr << L"RDP custom transport accepted.\n";
	if (loopback)
		std::wcerr << L"Loopback RDP backend active with process-owned local endpoints.\n";

	bool startupFailed = false;
	const bool exchangedRdpBytes = WaitWithMessages(
		[&]() {
			std::vector<std::uint8_t> payload;
			if (role == remote::RDSRelayRole::ClientRelayRole)
			{
				if (viewerProbe.connectionState() == remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState
					&& !readiness.isViewerReady() && !withholdViewerReady)
				{
					startupFailed = !readiness.markViewerReady(&payload)
						|| connection.sendTaskMessage(remote::RDSRelayMessageType::ViewerReadyRelayMessageType,
							remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS;
				}
				const auto streaming = observer.readyMessage(remote::RDSRelayMessageType::StreamingRelayMessageType);
				if (!streaming.empty() && !readiness.isStreaming())
					startupFailed = !readiness.receiveStreaming(streaming);
			}
			else
			{
				const auto viewerReady = observer.readyMessage(remote::RDSRelayMessageType::ViewerReadyRelayMessageType);
				if (!viewerReady.empty() && !readiness.isViewerReady())
					startupFailed = !readiness.receiveViewerReady(viewerReady);
				int changedAttendees = 0;
				if (readiness.isViewerReady() && !readiness.isStreaming()
					&& SUCCEEDED(sharingProbe.setAttendeeControlLevel(L"RelayViewer", CTRL_LEVEL_VIEW, &changedAttendees)))
				{
					startupFailed = !readiness.markStreaming(&payload)
						|| connection.sendTaskMessage(remote::RDSRelayMessageType::StreamingRelayMessageType,
							remote::TRANSPORT_READY_REQUEST_ID, sessionId, payload) != ERROR_SUCCESS;
				}
			}
			return !startupFailed && readiness.isStreaming() && stream->bytesSent() > 0 && stream->bytesReceived() > 0;
		},
		[&]() { return startupFailed || observer.hasFailed() || readiness.hasExpired(std::chrono::steady_clock::now()); },
		std::chrono::seconds(remote::VIEWER_READY_TIMEOUT_SECONDS));
	if (exchangedRdpBytes)
	{
		const auto streamingObserved = std::chrono::steady_clock::now();
		const auto connectTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			connectionPaired - connectionStarted);
		const auto streamingTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			streamingObserved - connectionPaired);
		const auto totalTime = std::chrono::duration_cast<std::chrono::milliseconds>(
			streamingObserved - connectionStarted);
		std::wcerr << L"RDP_STARTUP transport=" << (usesKcp ? L"kcp" : L"tcp")
			<< L" start_to_pair_ms=" << connectTime.count()
			<< L" pair_to_streaming_ms=" << streamingTime.count()
			<< L" start_to_streaming_ms=" << totalTime.count() << L"\n";
	}
	std::wcerr << L"Viewer authentication/streaming barrier=" << readiness.isStreaming() << L".\n";
	std::wcerr << L"RDP byte wait completed; sent=" << stream->bytesSent()
		<< L", received=" << stream->bytesReceived() << L".\n";
	bool liveHoldPassed = true;
	bool fileFailed = false;
	const bool serverRole = role == remote::RDSRelayRole::ServerRelayRole;
	const auto sourcePath = std::filesystem::path(fileRoot) / (serverRole ? L"server-stream.bin" : L"client-stream.bin");
	const auto peerSourcePath = std::filesystem::path(fileRoot) / (serverRole ? L"client-stream.bin" : L"server-stream.bin");
	const auto receivedPath = std::filesystem::path(fileRoot)
		/ (serverRole ? L"received-client-stream.bin" : L"received-server-stream.bin");
	if (exchangedRdpBytes && fileMiB != 0)
	{
		fileFailed = !WriteProbeFile(sourcePath.wstring(), static_cast<std::uint64_t>(fileMiB) * 1024 * 1024,
			serverRole ? 0x64 : 0x31) || FAILED(observer.offerFile(sourcePath.wstring()));
	}
	wchar_t liveHoldValue[16] = {};
	if (exchangedRdpBytes && GetEnvironmentVariableW(L"RDS_TEST_STREAM_HOLD", liveHoldValue, 16) != 0)
	{
		std::uint16_t seconds = 0;
		if (!ParsePort(liveHoldValue, &seconds) || seconds > 28800)
			return 19;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
		liveHoldPassed = WaitWithMessages([&]() {
			const HRESULT fileResult = observer.pollFiles();
			if (FAILED(fileResult))
			{
				std::wcerr << L"Concurrent file worker failed, HRESULT=" << static_cast<unsigned long>(fileResult) << L".\n";
				fileFailed = true;
			}
			const auto lease = observer.readyMessage(remote::RDSRelayMessageType::DataLeaseRelayMessageType);
			if (!lease.empty() && kcpSession.renewLease(lease) != ERROR_SUCCESS)
				return false;
			return std::chrono::steady_clock::now() >= deadline && (fileMiB == 0
				|| (observer.outgoingFileVerified() && std::filesystem::is_regular_file(receivedPath)));
		}, [&]() {
			return fileFailed || observer.hasFailed() || kcpSession.state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState
				|| (loopback && FAILED(bridge.result()))
				|| (role == remote::RDSRelayRole::ClientRelayRole
					&& viewerProbe.connectionState() != remote::RDSViewerConnectionState::AuthenticatedViewerConnectionState);
		}, std::chrono::seconds(seconds + 20 + fileMiB * 2));
		if (!liveHoldPassed)
			std::wcerr << L"Live hold failed, file=" << fileFailed << L", relay=" << observer.hasFailed()
				<< L", KCP=" << static_cast<int>(kcpSession.state()) << L", error=" << kcpSession.lastError()
				<< L", Viewer=" << static_cast<int>(viewerProbe.connectionState()) << L".\n";
		if (liveHoldPassed && testKeyRotation)
		{
			const auto metrics = kcpSession.metrics();
			liveHoldPassed = metrics.kcp.transmitKeyEpoch >= 3 && metrics.kcp.receiveKeyEpoch >= 3;
			if (liveHoldPassed)
				std::wcerr << L"KCP traffic keys rotated in both directions without replacing the session.\n";
		}
		if (liveHoldPassed)
			std::wcerr << L"Authenticated RDP Streaming remained active throughout the live hold.\n";
	}
	if (liveHoldPassed && fileMiB != 0)
	{
		remote::RDSSha256Digest expected{};
		remote::RDSSha256Digest actual{};
		std::uint64_t expectedSize = 0;
		std::uint64_t actualSize = 0;
		liveHoldPassed = SUCCEEDED(remote::ComputeFileSha256(peerSourcePath.wstring(), &expected, &expectedSize))
			&& SUCCEEDED(remote::ComputeFileSha256(receivedPath.wstring(), &actual, &actualSize))
			&& expectedSize == actualSize && expected == actual;
		if (liveHoldPassed)
			std::wcerr << L"Concurrent bidirectional file transfer verified while RDP remained Streaming.\n";
	}
	if (liveHoldPassed && fileRoot[0] != L'\0')
	{
		const auto completed = std::filesystem::path(fileRoot) / (serverRole ? L"server-done" : L"client-done");
		const auto peerCompleted = std::filesystem::path(fileRoot) / (serverRole ? L"client-done" : L"server-done");
		liveHoldPassed = WriteProbeFile(completed.wstring(), 1, 1) && WaitWithMessages([&]() {
			return std::filesystem::is_regular_file(peerCompleted);
		}, []() { return false; }, std::chrono::seconds(20));
	}

	observer.stopFiles();
	std::wcerr << L"Disconnecting RDP objects.\n";
	viewerProbe.disconnect();
	bridge.stop();
	std::wcerr << L"Viewer disconnected.\n";
	if (viewerParent != nullptr)
		DestroyWindow(viewerParent);
	sharingProbe.close();
	std::wcerr << L"Sharing session closed.\n";
	stream->Close();
	stream->detachConnection();
	stream->detachKcpSession();
	kcpSession.stop();
	connection.stop();
	std::wcerr << L"Relay transport stopped.\n";
	if (!exchangedRdpBytes || !liveHoldPassed)
	{
		std::wcerr << L"RDP stack did not reach authenticated Streaming with bidirectional bytes; sent="
			<< stream->bytesSent() << L", received=" << stream->bytesReceived() << L".\n";
		return readiness.hasExpired(std::chrono::steady_clock::now()) ? 14 : 11;
	}

	std::wcout << L"RDP Relay transport probe passed; bytes sent="
		<< stream->bytesSent() << L", received=" << stream->bytesReceived() << L".\n";
	return 0;
}
