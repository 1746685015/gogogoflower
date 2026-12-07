/*
 * File: relay_connection.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement asynchronous Winsock communication with the Go Relay.
 * SPDX-License-Identifier: MIT
 */

#include "remote/relay_connection.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "remote/device_identity.h"
#include "remote/hello_negotiation.h"
#include "remote/pairing_token.h"
#include "remote/relay_protocol.h"
#include "remote/tls_client_stream.h"

namespace
{
constexpr long CONNECT_TIMEOUT_SECONDS = 5;
constexpr long SELECT_INTERVAL_MICROSECONDS = 200000;
constexpr long HEARTBEAT_INTERVAL_SECONDS = 30;
constexpr long MANAGED_HEARTBEAT_INTERVAL_SECONDS = 5;
constexpr auto MANAGED_RELAY_RESPONSE_TIMEOUT = std::chrono::seconds(15);
constexpr auto MANAGED_HEARTBEAT_RESPONSE_TIMEOUT = std::chrono::seconds(25);
constexpr unsigned long DEFAULT_PAIRING_TOKEN_LIFETIME_SECONDS = 300;
constexpr unsigned long MINIMUM_PAIRING_TOKEN_LIFETIME_SECONDS = 30;
constexpr unsigned long MAXIMUM_PAIRING_TOKEN_LIFETIME_SECONDS = 900;
constexpr unsigned long DEFAULT_PAIRING_TOKEN_MAXIMUM_USES = 1;
constexpr unsigned long MAXIMUM_PAIRING_TOKEN_USES = 8;
constexpr std::size_t DEVICE_CODE_DIGIT_LENGTH = 9;

std::int64_t MonotonicMilliseconds64()
{
	return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool IsValidDeviceRouteCode(const std::wstring &value)
{
	if (value.size() != DEVICE_CODE_DIGIT_LENGTH || value.front() < L'1' || value.front() > L'9')
		return false;
	for (wchar_t character : value)
	{
		if (character < L'0' || character > L'9')
			return false;
	}
	return true;
}

bool IsValidRelayCredential(const std::wstring &value)
{
	return remote::IsValidPairingToken(value) || IsValidDeviceRouteCode(value);
}

std::string EncodeLowerHex(const std::uint8_t *bytes, std::size_t size)
{
	static constexpr char HEX[] = "0123456789abcdef";
	std::string encoded;
	encoded.resize(size * 2U);
	for (std::size_t index = 0; index < size; ++index)
	{
		encoded[index * 2U] = HEX[bytes[index] >> 4U];
		encoded[index * 2U + 1U] = HEX[bytes[index] & 0x0fU];
	}
	return encoded;
}

std::uint64_t BackendCapabilities(remote::RDSRdpBackendPolicy policy)
{
	using remote::RDSRdpBackendPolicy;
	switch (policy)
	{
	case RDSRdpBackendPolicy::DirectOnlyRdpBackendPolicy:
		return remote::HELLO_CAPABILITY_BACKEND_AGREEMENT | remote::HELLO_CAPABILITY_BACKEND_DIRECT;
	case RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy:
		return remote::HELLO_CAPABILITY_BACKEND_AGREEMENT | remote::HELLO_CAPABILITY_BACKEND_LOOPBACK;
	case RDSRdpBackendPolicy::AutomaticRdpBackendPolicy:
		return remote::HELLO_CAPABILITY_BACKEND_AGREEMENT | remote::HELLO_CAPABILITY_BACKEND_DIRECT
			| remote::HELLO_CAPABILITY_BACKEND_LOOPBACK;
	case RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy:
		return remote::HELLO_CAPABILITY_BACKEND_AGREEMENT | remote::HELLO_CAPABILITY_BACKEND_FILES;
	default:
		return 0;
	}
}

bool GetPairedBackend(
	const std::vector<std::uint8_t> &payload,
	remote::RDSRdpBackendPolicy policy, bool allowFileServer,
	std::uint64_t negotiatedCapabilities,
	remote::RDSRdpBackend *backend)
{
	using remote::RDSRdpBackend;
	using remote::RDSRdpBackendPolicy;
	if (payload.empty())
	{
		if (policy == RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy)
			return false;
		// Older peers keep the explicitly configured backend on a legacy pair.
		switch (policy)
		{
		case RDSRdpBackendPolicy::LegacyRdpBackendPolicy:
			*backend = RDSRdpBackend::UnspecifiedRdpBackend;
			break;
		case RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy:
			*backend = RDSRdpBackend::LoopbackRdpBackend;
			break;
		default:
			*backend = RDSRdpBackend::DirectRdpBackend;
			break;
		}
		return true;
	}
	if (payload.size() != 1 || (negotiatedCapabilities & remote::HELLO_CAPABILITY_BACKEND_AGREEMENT) == 0)
		return false;
	const auto selected = static_cast<RDSRdpBackend>(payload[0]);
	const std::uint64_t needed = selected == RDSRdpBackend::DirectRdpBackend ? remote::HELLO_CAPABILITY_BACKEND_DIRECT
		: selected == RDSRdpBackend::LoopbackRdpBackend ? remote::HELLO_CAPABILITY_BACKEND_LOOPBACK
		: selected == RDSRdpBackend::FilesOnlyRdpBackend ? remote::HELLO_CAPABILITY_BACKEND_FILES : 0;
	std::uint64_t supported = BackendCapabilities(policy);
	if (allowFileServer && supported != 0)
		supported |= remote::HELLO_CAPABILITY_BACKEND_FILES;
	if (needed == 0 || (negotiatedCapabilities & supported & needed) == 0)
		return false;
	*backend = selected;
	return true;
}

struct RDSAddressInfoDeleter
{
	void operator()(ADDRINFOA *addressInfo) const
	{
		if (addressInfo != nullptr)
			freeaddrinfo(addressInfo);
	}
};

bool WideToUtf8(const std::wstring &value, std::string *utf8Value)
{
	if (utf8Value == nullptr)
		return false;
	utf8Value->clear();
	if (value.empty())
		return true;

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
	const int convertedSize = WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		utf8Value->data(),
		requiredSize,
		nullptr,
		nullptr);
	return convertedSize == requiredSize;
}

std::wstring Utf8ToWide(const std::vector<std::uint8_t> &value)
{
	if (value.empty())
		return std::wstring();
	if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return L"Relay response is too large to display.";

	const char *text = reinterpret_cast<const char *>(value.data());
	const int textLength = static_cast<int>(value.size());
	const int requiredSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textLength,
		nullptr,
		0);
	if (requiredSize <= 0)
		return L"Relay returned an invalid UTF-8 response.";

	std::wstring wideValue(static_cast<std::size_t>(requiredSize), L'\0');
	const int convertedSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		text,
		textLength,
		wideValue.data(),
		requiredSize);
	if (convertedSize != requiredSize)
		return L"Relay response conversion failed.";
	return wideValue;
}

int ReadEnvironmentUnsigned(
	const wchar_t *name,
	unsigned long fallback,
	unsigned long minimum,
	unsigned long maximum,
	unsigned long *value)
{
	if (name == nullptr || value == nullptr || minimum > maximum)
		return ERROR_INVALID_PARAMETER;
	SetLastError(ERROR_SUCCESS);
	const DWORD requiredSize = GetEnvironmentVariableW(name, nullptr, 0);
	if (requiredSize == 0)
	{
		if (GetLastError() != ERROR_ENVVAR_NOT_FOUND)
			return ERROR_INVALID_DATA;
		*value = fallback;
		return ERROR_SUCCESS;
	}

	std::vector<wchar_t> buffer(requiredSize);
	const DWORD copiedSize = GetEnvironmentVariableW(
		name,
		buffer.data(),
		static_cast<DWORD>(buffer.size()));
	if (copiedSize == 0 || copiedSize >= buffer.size())
		return ERROR_INVALID_DATA;

	wchar_t *end = nullptr;
	const unsigned long parsedValue = std::wcstoul(buffer.data(), &end, 10);
	if (end == buffer.data() || end == nullptr || *end != L'\0'
		|| parsedValue < minimum || parsedValue > maximum)
	{
		return ERROR_INVALID_DATA;
	}
	*value = parsedValue;
	return ERROR_SUCCESS;
}

int LoadPairingTokenPolicy(unsigned long *lifetimeSeconds, unsigned long *maximumUses)
{
	int result = ReadEnvironmentUnsigned(
		L"RDS_PAIRING_TOKEN_TTL_SECONDS",
		DEFAULT_PAIRING_TOKEN_LIFETIME_SECONDS,
		MINIMUM_PAIRING_TOKEN_LIFETIME_SECONDS,
		MAXIMUM_PAIRING_TOKEN_LIFETIME_SECONDS,
		lifetimeSeconds);
	if (result != ERROR_SUCCESS)
		return result;
	return ReadEnvironmentUnsigned(
		L"RDS_PAIRING_TOKEN_MAXIMUM_USES",
		DEFAULT_PAIRING_TOKEN_MAXIMUM_USES,
		1,
		MAXIMUM_PAIRING_TOKEN_USES,
		maximumUses);
}

void ClearSensitiveString(std::wstring *value)
{
	if (value == nullptr)
		return;
	if (!value->empty())
		SecureZeroMemory(value->data(), value->size() * sizeof(wchar_t));
	value->clear();
}

void ClearSensitiveUtf8String(std::string *value)
{
	if (value == nullptr)
		return;
	if (!value->empty())
		SecureZeroMemory(value->data(), value->size());
	value->clear();
}

std::wstring OperationErrorMessage(const wchar_t *operation, int errorCode)
{
	return std::wstring(operation) + L" failed with error code " + std::to_wstring(errorCode) + L".";
}

std::wstring TlsConnectionMessage(const remote::RDSTlsConnectionInfo &connectionInfo)
{
	std::wostringstream message;
	message << L"Authenticated " << connectionInfo.protocol
		<< L" connection established; certificate_sha256="
		<< std::hex << std::setfill(L'0');
	for (std::size_t index = 0; index < 8U; ++index)
		message << std::setw(2) << static_cast<unsigned int>(connectionInfo.certificateSha256[index]);
	message << L"...";
	return message.str();
}

int LoadTlsClientOptions(
	const std::wstring &host,
	remote::RDSTlsClientOptions *options)
{
	if (host.empty() || options == nullptr)
		return ERROR_INVALID_PARAMETER;

	*options = remote::RDSTlsClientOptions();
	options->serverName = host;
	SetLastError(ERROR_SUCCESS);
	const DWORD requiredSize = GetEnvironmentVariableW(
		L"RDS_RELAY_CERT_SHA256",
		nullptr,
		0);
	if (requiredSize == 0)
	{
		return GetLastError() == ERROR_ENVVAR_NOT_FOUND
			? ERROR_SUCCESS
			: ERROR_INVALID_DATA;
	}

	std::vector<wchar_t> value(requiredSize);
	const DWORD copiedSize = GetEnvironmentVariableW(
		L"RDS_RELAY_CERT_SHA256",
		value.data(),
		static_cast<DWORD>(value.size()));
	if (copiedSize == 0 || copiedSize >= value.size())
		return ERROR_INVALID_DATA;

	const std::wstring fingerprint(value.data(), copiedSize);
	if (!remote::ParseTlsCertificateSha256(
		fingerprint,
		&options->pinnedCertificateSha256))
	{
		return ERROR_INVALID_DATA;
	}
	options->trustMode = remote::RDSTlsTrustMode::PinnedCertificateTlsTrustMode;
	return ERROR_SUCCESS;
}
bool IsEncryptedFileTaskMessage(remote::RDSRelayMessageType messageType)
{
	switch (messageType)
	{
	case remote::RDSRelayMessageType::FileOfferRelayMessageType:
	case remote::RDSRelayMessageType::FileAcceptRelayMessageType:
	case remote::RDSRelayMessageType::FileChunkRelayMessageType:
	case remote::RDSRelayMessageType::FileAckRelayMessageType:
	case remote::RDSRelayMessageType::FileFinishRelayMessageType:
	case remote::RDSRelayMessageType::FileVerifyRelayMessageType:
	case remote::RDSRelayMessageType::FileCancelRelayMessageType:
	case remote::RDSRelayMessageType::FileListRequestRelayMessageType:
	case remote::RDSRelayMessageType::FileListResultRelayMessageType:
	case remote::RDSRelayMessageType::FilePullRequestRelayMessageType:
	case remote::RDSRelayMessageType::TaskErrorRelayMessageType:
		return true;
	default:
		return false;
	}
}
}

namespace remote
{
RDSRelayEvent::RDSRelayEvent()
	: type(RDSRelayEventType::StatusRelayEventType)
	, stage(RDSRelayConnectionStage::IdleRelayConnectionStage)
	, message()
	, sessionId()
	, durationMilliseconds(0)
	, errorCode(ERROR_SUCCESS)
	, stageCompleted(false)
	, retryableConnectionLoss(false)
	, rdpBackend(RDSRdpBackend::UnspecifiedRdpBackend)
{
}

RDSRelayEvent::RDSRelayEvent(
	RDSRelayEventType eventType,
	const std::wstring &eventMessage)
	: type(eventType)
	, stage(RDSRelayConnectionStage::IdleRelayConnectionStage)
	, message(eventMessage)
	, sessionId()
	, durationMilliseconds(0)
	, errorCode(ERROR_SUCCESS)
	, stageCompleted(false)
	, retryableConnectionLoss(false)
	, rdpBackend(RDSRdpBackend::UnspecifiedRdpBackend)

{
}

RDSRelayEvent::RDSRelayEvent(
	RDSRelayEventType eventType,
	const std::wstring &eventMessage,
	const RDSRelaySessionId &eventSessionId)
	: type(eventType)
	, stage(RDSRelayConnectionStage::IdleRelayConnectionStage)
	, message(eventMessage)
	, sessionId(eventSessionId)
	, durationMilliseconds(0)
	, errorCode(ERROR_SUCCESS)
	, stageCompleted(false)
	, retryableConnectionLoss(false)
	, rdpBackend(RDSRdpBackend::UnspecifiedRdpBackend)
{
}

IRDSRelayConnectionObserver::~IRDSRelayConnectionObserver() = default;

IRDSRelayDataObserver::~IRDSRelayDataObserver() = default;

IRDSRelayDataOfferObserver::~IRDSRelayDataOfferObserver() = default;

IRDSRelayInvitationObserver::~IRDSRelayInvitationObserver() = default;

IRDSRelayControlObserver::~IRDSRelayControlObserver() = default;

IRDSRelayTaskObserver::~IRDSRelayTaskObserver() = default;

class RDSRelayConnection::RDSRelayConnectionData
{
public:
	explicit RDSRelayConnectionData(IRDSRelayConnectionObserver *observer);
	~RDSRelayConnectionData();

	int start(
		RDSRelayRole role,
		const std::wstring &host,
		std::uint16_t port,
		const std::wstring &token,
		RDSRdpBackendPolicy backendPolicy,
		bool monitorLiveness);
	void abortIo();
	void stop();
	bool isRunning() const;
	std::uint32_t maximumPayload() const;
	RDSConnectionCounters tcpCounters() const;
	void setDataObserver(
		const RDSRelaySessionId &sessionId,
		IRDSRelayDataObserver *observer);
	void clearDataObserver(
		const RDSRelaySessionId &sessionId,
		IRDSRelayDataObserver *observer);
	void setDataOfferObserver(IRDSRelayDataOfferObserver *observer);
	void setInvitationObserver(IRDSRelayInvitationObserver *observer);
	void setControlObserver(IRDSRelayControlObserver *observer);
	void setTaskObserver(IRDSRelayTaskObserver *observer);
	int rotatePairingToken(const std::wstring &token);
	int closeSession(const RDSRelaySessionId &sessionId);
	int requestTlsFallback(const RDSRelaySessionId &sessionId, RDSTransportFailureReason reason);
	int sendTunnelData(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &data);
	int sendInvitation(
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &invitation);
	int sendControlMessage(
		RDSRelayMessageType messageType,
		const RDSRelaySessionId &sessionId);
	int sendTaskMessage(
		RDSRelayMessageType messageType,
		std::uint64_t requestId,
		const RDSRelaySessionId &sessionId,
		const std::vector<std::uint8_t> &payload);
	int setSessionTaskCipher(
		const RDSRelaySessionId &sessionId,
		const RDSAeadKeyMaterial &keyMaterial);
	void clearSessionTaskCipher(const RDSRelaySessionId &sessionId);

private:
	RDSRelayConnectionData(const RDSRelayConnectionData &) = delete;
	RDSRelayConnectionData &operator=(const RDSRelayConnectionData &) = delete;

	void run();
	int connectSocket();
	int sendHandshake();
	int sendHello();
	int sendPairingCredential(
		RDSRelayMessageType messageType,
		const std::wstring &token);
	int flushPendingDeviceRegister();
	int eventLoop();
	int handleFrame(const RDSRelayFrame &frame, bool *shouldClose);
	int sendFrame(const RDSRelayFrame &frame);
	int sendFrameLocked(const RDSRelayFrame &frame);
	std::shared_ptr<RDSChannelAead> findSessionTaskCipher(
		const RDSRelaySessionId &sessionId,
		bool *requiresEncryption) const;
	int receiveFrame(RDSRelayFrame *frame);
	int sendAll(const std::vector<std::uint8_t> &data);
	int receiveAll(std::uint8_t *data, std::size_t size);
	SOCKET socketValue() const;
	void setSocket(SOCKET socketValue);
	void closeSocket();
	void notify(RDSRelayEventType type, const std::wstring &message) const;
	void notify(
		RDSRelayEventType type,
		const std::wstring &message,
		const RDSRelaySessionId &sessionId) const;
	void beginStage(
		RDSRelayConnectionStage stage,
		RDSRelayEventType type,
		const std::wstring &message);
	void completeStage(
		RDSRelayConnectionStage stage,
		RDSRelayEventType type,
		const std::wstring &message,
		int errorCode = ERROR_SUCCESS,
		const RDSRelaySessionId &sessionId = RDSRelaySessionId());
	void completeStage(
		RDSRelayConnectionStage stage,
		RDSRelayEventType type,
		const std::wstring &message,
		int errorCode,
		const RDSRelaySessionId &sessionId,
		RDSRdpBackend backend);

	IRDSRelayConnectionObserver *m_observer;
	std::atomic<bool> m_running;
	std::atomic<bool> m_stopRequested;
	mutable std::mutex m_socketMutex;
	mutable std::mutex m_sendMutex;
	mutable std::mutex m_dataObserverMutex;
	mutable std::mutex m_taskCipherMutex;
	SOCKET m_socket;
	std::thread m_worker;
	RDSRelayRole m_role;
	RDSTransportMode m_transportMode;
	RDSRdpBackendPolicy m_backendPolicy;
	std::wstring m_host;
	std::uint16_t m_port;
	std::wstring m_token;
	std::string m_helloNonce;
	std::string m_registerChallenge;
	std::wstring m_pendingRegisterToken;
	bool m_deviceCodeRegistrationMode;
	std::uint64_t m_inFlightRegisterRequestId;
	bool m_inFlightRegisterIsDeviceCode;
	std::chrono::steady_clock::time_point m_inFlightRegisterSentAt;
	bool m_registerChallengeLost;
	std::uint64_t m_helloRequestId;
	std::atomic<std::uint64_t> m_negotiatedCapabilities;
	std::atomic<std::uint32_t> m_maximumPayload;
	std::int64_t m_relayServerTimeUnix;
	std::int64_t m_relayServerTimeSteadyMs;
	RDSTlsClientOptions m_tlsOptions;
	RDSTlsClientStream m_tlsStream;
	std::atomic<bool> m_tlsReady;
	std::atomic<std::uint64_t> m_nextRequestId;
	long m_heartbeatIntervalSeconds;
	bool m_monitorLiveness;
	std::atomic<bool> m_paired;
	RDSRelaySessionId m_sessionId;
	std::set<RDSRelaySessionId> m_pendingTlsSessions;
	RDSRelayConnectionStage m_stage;
	std::chrono::steady_clock::time_point m_stageStarted;
	bool m_retryableConnectionLoss;
	std::map<RDSRelaySessionId, IRDSRelayDataObserver *> m_dataObservers;
	std::map<RDSRelaySessionId, std::shared_ptr<RDSChannelAead>> m_sessionTaskCiphers;
	std::set<RDSRelaySessionId> m_encryptedFileSessions;
	IRDSRelayDataOfferObserver *m_dataOfferObserver;
	IRDSRelayInvitationObserver *m_invitationObserver;
	IRDSRelayControlObserver *m_controlObserver;
	IRDSRelayTaskObserver *m_taskObserver;
};

RDSRelayConnection::RDSRelayConnectionData::RDSRelayConnectionData(
	IRDSRelayConnectionObserver *observer)
	: m_observer(observer)
	, m_running(false)
	, m_stopRequested(false)
	, m_socketMutex()
	, m_sendMutex()
	, m_dataObserverMutex()
	, m_taskCipherMutex()
	, m_socket(INVALID_SOCKET)
	, m_worker()
	, m_role(RDSRelayRole::ClientRelayRole)
	, m_transportMode(RDSTransportMode::AutomaticTransportMode)
	, m_backendPolicy(RDSRdpBackendPolicy::LegacyRdpBackendPolicy)
	, m_host()
	, m_port(0)
	, m_token()
	, m_helloNonce()
	, m_registerChallenge()
	, m_pendingRegisterToken()
	, m_deviceCodeRegistrationMode(false)
	, m_inFlightRegisterRequestId(0)
	, m_inFlightRegisterIsDeviceCode(false)
	, m_inFlightRegisterSentAt()
	, m_registerChallengeLost(false)
	, m_helloRequestId(0)
	, m_negotiatedCapabilities(0)
	, m_maximumPayload(RELAY_DEFAULT_MAXIMUM_PAYLOAD)
	, m_relayServerTimeUnix(0)
	, m_relayServerTimeSteadyMs(0)
	, m_tlsOptions()
	, m_tlsStream()
	, m_tlsReady(false)
	, m_nextRequestId(1)
	, m_heartbeatIntervalSeconds(HEARTBEAT_INTERVAL_SECONDS)
	, m_monitorLiveness(false)
	, m_paired(false)
	, m_sessionId()
	, m_pendingTlsSessions()
	, m_stage(RDSRelayConnectionStage::IdleRelayConnectionStage)
	, m_stageStarted()
	, m_retryableConnectionLoss(false)
	, m_dataObservers()
	, m_sessionTaskCiphers()
	, m_encryptedFileSessions()
	, m_dataOfferObserver(nullptr)
	, m_invitationObserver(nullptr)
	, m_controlObserver(nullptr)
	, m_taskObserver(nullptr)
{
}

RDSConnectionCounters RDSRelayConnection::RDSRelayConnectionData::tcpCounters() const
{
	RDSConnectionCounters counters;
	std::lock_guard<std::mutex> lock(m_socketMutex);
	if (m_socket == INVALID_SOCKET)
		return counters;
	counters.transport = RDSConnectionTransport::TlsConnectionTransport;
	ULONG version = 0;
	TCP_INFO_v0 stats{};
	DWORD received = 0;
	if (WSAIoctl(m_socket, SIO_TCP_INFO, &version, sizeof(version), &stats, sizeof(stats),
		&received, nullptr, nullptr) != 0 || received != sizeof(stats))
	{
		return counters;
	}
	counters.rttMilliseconds = stats.RttUs == 0 ? -1 : static_cast<int>((stats.RttUs + 999ULL) / 1000ULL);
	counters.hasByteCounters = true;
	counters.uploadBytes = stats.BytesOut;
	counters.downloadBytes = stats.BytesIn;
	counters.lossNumerator = stats.BytesRetrans;
	counters.lossDenominator = stats.BytesOut;
	return counters;
}

RDSRelayConnection::RDSRelayConnectionData::~RDSRelayConnectionData()
{
	stop();
}

int RDSRelayConnection::RDSRelayConnectionData::start(
	RDSRelayRole role,
	const std::wstring &host,
	std::uint16_t port,
	const std::wstring &token,
	RDSRdpBackendPolicy backendPolicy,
	bool monitorLiveness)
{
	if (m_observer == nullptr || host.empty() || port == 0 || !IsValidRelayCredential(token))
		return ERROR_INVALID_PARAMETER;
	if (m_running.load())
		return ERROR_BUSY;
	if (m_worker.joinable())
		m_worker.join();
	m_tlsStream.reset();

	RDSTlsClientOptions tlsOptions;
	const int tlsOptionsResult = LoadTlsClientOptions(host, &tlsOptions);
	if (tlsOptionsResult != ERROR_SUCCESS)
		return tlsOptionsResult;
	wchar_t transportText[16] = {};
	const DWORD transportLength = GetEnvironmentVariableW(
		L"RDS_TRANSPORT_MODE", transportText, static_cast<DWORD>(std::size(transportText)));
	RDSTransportMode transportMode = RDSTransportMode::AutomaticTransportMode;
	if (transportLength >= std::size(transportText) || !ParseTransportMode(transportText, &transportMode))
		return ERROR_INVALID_PARAMETER;

	m_role = role;
	m_transportMode = transportMode;
	m_backendPolicy = backendPolicy;
	m_host = host;
	m_port = port;
	ClearSensitiveString(&m_token);
	m_token = token;
	ClearSensitiveUtf8String(&m_helloNonce);
	{
		std::lock_guard<std::mutex> lock(m_sendMutex);
		ClearSensitiveUtf8String(&m_registerChallenge);
		ClearSensitiveString(&m_pendingRegisterToken);
		m_deviceCodeRegistrationMode = role == RDSRelayRole::ServerRelayRole && IsValidDeviceRouteCode(token);
		m_inFlightRegisterRequestId = 0;
		m_inFlightRegisterIsDeviceCode = false;
		m_inFlightRegisterSentAt = {};
		m_registerChallengeLost = false;
	}
	{
		std::lock_guard<std::mutex> lock(m_taskCipherMutex);
		m_sessionTaskCiphers.clear();
		m_encryptedFileSessions.clear();
	}
	m_helloRequestId = 0;
	m_negotiatedCapabilities.store(0);
	m_maximumPayload.store(RELAY_DEFAULT_MAXIMUM_PAYLOAD);
	m_relayServerTimeUnix = 0;
	m_relayServerTimeSteadyMs = 0;
	m_tlsOptions = tlsOptions;
	m_tlsReady.store(false);
	m_nextRequestId = 1;
	m_monitorLiveness = monitorLiveness;
	m_heartbeatIntervalSeconds = monitorLiveness ? MANAGED_HEARTBEAT_INTERVAL_SECONDS : HEARTBEAT_INTERVAL_SECONDS;
	m_paired.store(false);
	m_sessionId.fill(0);
	m_pendingTlsSessions.clear();
	m_stage = RDSRelayConnectionStage::IdleRelayConnectionStage;
	m_stageStarted = std::chrono::steady_clock::now();
	m_retryableConnectionLoss = false;
	m_stopRequested.store(false);
	m_running.store(true);
	try
	{
		m_worker = std::thread(&RDSRelayConnectionData::run, this);
	}
	catch (const std::system_error &)
	{
		ClearSensitiveString(&m_token);
		m_running.store(false);
		return ERROR_NOT_ENOUGH_MEMORY;
	}
	return ERROR_SUCCESS;
}

void RDSRelayConnection::RDSRelayConnectionData::abortIo()
{
	m_stopRequested.store(true);
	std::lock_guard<std::mutex> lock(m_socketMutex);
	if (m_socket != INVALID_SOCKET)
		shutdown(m_socket, SD_BOTH);
}

void RDSRelayConnection::RDSRelayConnectionData::stop()
{
	abortIo();
	if (m_worker.joinable() && m_worker.get_id() != std::this_thread::get_id())
		m_worker.join();
	// Only close the Winsock descriptor after the worker thread has stopped using it
	// so the handle cannot be recycled onto another socket while recv/send is in flight.
	if (!m_running.load())
	{
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			m_tlsReady.store(false);
			m_tlsStream.reset();
		}
		closeSocket();
	}
	{
		std::lock_guard<std::mutex> lock(m_taskCipherMutex);
		m_sessionTaskCiphers.clear();
		m_encryptedFileSessions.clear();
	}
	m_running.store(false);
}

bool RDSRelayConnection::RDSRelayConnectionData::isRunning() const
{
	return m_running.load();
}

std::uint32_t RDSRelayConnection::RDSRelayConnectionData::maximumPayload() const
{
	return m_maximumPayload.load();
}

void RDSRelayConnection::RDSRelayConnectionData::setDataObserver(
	const RDSRelaySessionId &sessionId,
	IRDSRelayDataObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	if (observer == nullptr)
		m_dataObservers.erase(sessionId);
	else
		m_dataObservers[sessionId] = observer;
}

void RDSRelayConnection::RDSRelayConnectionData::clearDataObserver(
	const RDSRelaySessionId &sessionId,
	IRDSRelayDataObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	const auto current = m_dataObservers.find(sessionId);
	if (current != m_dataObservers.end() && current->second == observer)
		m_dataObservers.erase(current);
}

void RDSRelayConnection::RDSRelayConnectionData::setDataOfferObserver(
	IRDSRelayDataOfferObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	m_dataOfferObserver = observer;
}

void RDSRelayConnection::RDSRelayConnectionData::setInvitationObserver(
	IRDSRelayInvitationObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	m_invitationObserver = observer;
}

void RDSRelayConnection::RDSRelayConnectionData::setControlObserver(
	IRDSRelayControlObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	m_controlObserver = observer;
}

void RDSRelayConnection::RDSRelayConnectionData::setTaskObserver(
	IRDSRelayTaskObserver *observer)
{
	std::lock_guard<std::mutex> lock(m_dataObserverMutex);
	m_taskObserver = observer;
}

int RDSRelayConnection::RDSRelayConnectionData::rotatePairingToken(
	const std::wstring &token)
{
	if (!m_running.load() || m_role != RDSRelayRole::ServerRelayRole)
		return WSAENOTCONN;
	if (!IsValidRelayCredential(token))
		return WSAEINVAL;
	if (IsValidDeviceRouteCode(token))
	{
		if ((m_negotiatedCapabilities.load() & HELLO_CAPABILITY_DEVICE_CODE_ROUTE) == 0)
			return WSAEPROTONOSUPPORT;
		// Queue device-code renewals for the single connection worker thread so challenge
		// selection, request ID assignment, signing, and transmission are strictly serialized.
		std::lock_guard<std::mutex> lock(m_sendMutex);
		if (m_registerChallengeLost)
			return WSAENOTCONN;
		m_pendingRegisterToken = token;
		return ERROR_SUCCESS;
	}
	return sendPairingCredential(RDSRelayMessageType::RegisterRelayMessageType, token);
}

int RDSRelayConnection::RDSRelayConnectionData::closeSession(
	const RDSRelaySessionId &sessionId)
{
	clearSessionTaskCipher(sessionId);
	if (!m_paired.load() || sessionId == RDSRelaySessionId())
		return WSAENOTCONN;
	RDSRelayFrame frame;
	frame.type = RDSRelayMessageType::CloseRelayMessageType;
	frame.requestId = m_nextRequestId++;
	frame.sessionId = sessionId;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::requestTlsFallback(
	const RDSRelaySessionId &sessionId,
	RDSTransportFailureReason reason)
{
	if (!m_paired.load() || sessionId == RDSRelaySessionId())
		return ERROR_INVALID_STATE;
	if (m_transportMode != RDSTransportMode::AutomaticTransportMode)
		return ERROR_NOT_SUPPORTED;
	RDSRelayFrame frame;
	frame.type = RDSRelayMessageType::TransportRestartRelayMessageType;
	frame.requestId = m_nextRequestId++;
	frame.sessionId = sessionId;
	if (!EncodeTransportRestart(reason, &frame.payload))
		return ERROR_INVALID_PARAMETER;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::sendTunnelData(
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &data)
{
	if (data.empty() || data.size() > m_maximumPayload.load())
		return WSAEMSGSIZE;
	if (!m_paired.load())
		return WSAENOTCONN;

	RDSRelayFrame frame;
	frame.type = RDSRelayMessageType::TunnelDataRelayMessageType;
	frame.requestId = m_nextRequestId++;
	frame.sessionId = sessionId;
	frame.payload = data;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::sendInvitation(
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	if (invitation.empty() || invitation.size() > m_maximumPayload.load())
		return WSAEMSGSIZE;
	if (m_role != RDSRelayRole::ServerRelayRole)
		return WSAEACCES;
	if (!m_paired.load())
		return WSAENOTCONN;

	RDSRelayFrame frame;
	frame.type = RDSRelayMessageType::InvitationRelayMessageType;
	frame.requestId = m_nextRequestId++;
	frame.sessionId = sessionId;
	frame.payload = invitation;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::sendControlMessage(
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId)
{
	const bool clientMessage = messageType
		== RDSRelayMessageType::ControlRequestRelayMessageType
		|| messageType == RDSRelayMessageType::ControlReleaseRelayMessageType;
	const bool serverMessage = messageType
		== RDSRelayMessageType::ControlGrantedRelayMessageType
		|| messageType == RDSRelayMessageType::ControlDeniedRelayMessageType
		|| messageType == RDSRelayMessageType::ControlRevokedRelayMessageType;
	if ((!clientMessage && !serverMessage)
		|| (clientMessage && m_role != RDSRelayRole::ClientRelayRole)
		|| (serverMessage && m_role != RDSRelayRole::ServerRelayRole))
		return WSAEACCES;
	if (!m_paired.load())
		return WSAENOTCONN;

	RDSRelayFrame frame;
	frame.type = messageType;
	frame.requestId = m_nextRequestId++;
	frame.sessionId = sessionId;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::sendTaskMessage(
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	const bool clientOnly = messageType == RDSRelayMessageType::CommandOfferRelayMessageType
		|| messageType == RDSRelayMessageType::CommandCancelRelayMessageType
		|| messageType == RDSRelayMessageType::DiagnosticRequestRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalOpenRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalInputRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalCloseRelayMessageType
		|| messageType == RDSRelayMessageType::FileListRequestRelayMessageType
		|| messageType == RDSRelayMessageType::FilePullRequestRelayMessageType
		|| messageType == RDSRelayMessageType::ViewerReadyRelayMessageType;
	const bool serverOnly = messageType == RDSRelayMessageType::CommandAcceptRelayMessageType
		|| messageType == RDSRelayMessageType::CommandRejectRelayMessageType
		|| messageType == RDSRelayMessageType::CommandOutputRelayMessageType
		|| messageType == RDSRelayMessageType::CommandResultRelayMessageType
		|| messageType == RDSRelayMessageType::DiagnosticResultRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalAcceptRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalRejectRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalOutputRelayMessageType
		|| messageType == RDSRelayMessageType::TerminalResultRelayMessageType
		|| messageType == RDSRelayMessageType::FileListResultRelayMessageType
		|| messageType == RDSRelayMessageType::StreamingRelayMessageType;
	const bool bidirectional = messageType == RDSRelayMessageType::FileOfferRelayMessageType
		|| messageType == RDSRelayMessageType::FileAcceptRelayMessageType
		|| messageType == RDSRelayMessageType::FileChunkRelayMessageType
		|| messageType == RDSRelayMessageType::FileAckRelayMessageType
		|| messageType == RDSRelayMessageType::FileFinishRelayMessageType
		|| messageType == RDSRelayMessageType::FileVerifyRelayMessageType
		|| messageType == RDSRelayMessageType::FileCancelRelayMessageType
		|| messageType == RDSRelayMessageType::TaskErrorRelayMessageType
		|| messageType == RDSRelayMessageType::KeyCommitRelayMessageType
		|| messageType == RDSRelayMessageType::KeyRevealRelayMessageType
		|| messageType == RDSRelayMessageType::KeyConfirmationRelayMessageType
		|| messageType == RDSRelayMessageType::KeyRejectRelayMessageType
		|| messageType == RDSRelayMessageType::TransportReadyRelayMessageType;
	if (requestId == 0 || sessionId == RDSRelaySessionId()
		|| (!clientOnly && !serverOnly && !bidirectional)
		|| (clientOnly && m_role != RDSRelayRole::ClientRelayRole)
		|| (serverOnly && m_role != RDSRelayRole::ServerRelayRole))
		return WSAEACCES;
	if (payload.size() > m_maximumPayload.load())
		return WSAEMSGSIZE;
	if (!m_paired.load())
		return WSAENOTCONN;

	RDSRelayFrame frame;
	frame.type = messageType;
	frame.requestId = requestId;
	frame.sessionId = sessionId;
	if (IsEncryptedFileTaskMessage(messageType))
	{
		std::lock_guard<std::mutex> lock(m_sendMutex);
		bool requiresEncryption = false;
		const auto cipher = findSessionTaskCipher(sessionId, &requiresEncryption);
		if (requiresEncryption && !cipher)
			return WSAEACCES;
		if (cipher)
		{
			if (cipher->encrypt(sessionId, messageType, requestId, payload, &frame.payload)
				!= RDSAeadResult::SuccessAeadResult)
			{
				return WSAEINVAL;
			}
			if (frame.payload.size() > m_maximumPayload.load())
				return WSAEMSGSIZE;
		}
		else
		{
			frame.payload = payload;
		}
		return sendFrameLocked(frame);
	}
	frame.payload = payload;
	return sendFrame(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::setSessionTaskCipher(
	const RDSRelaySessionId &sessionId,
	const RDSAeadKeyMaterial &keyMaterial)
{
	if (sessionId == RDSRelaySessionId() || !keyMaterial.isConfigured())
		return ERROR_INVALID_PARAMETER;
	auto cipher = std::make_shared<RDSChannelAead>();
	if (!cipher || cipher->init(keyMaterial) != RDSAeadResult::SuccessAeadResult)
		return ERROR_GEN_FAILURE;
	std::lock_guard<std::mutex> lock(m_taskCipherMutex);
	m_encryptedFileSessions.insert(sessionId);
	m_sessionTaskCiphers[sessionId] = std::move(cipher);
	return ERROR_SUCCESS;
}

void RDSRelayConnection::RDSRelayConnectionData::clearSessionTaskCipher(
	const RDSRelaySessionId &sessionId)
{
	std::lock_guard<std::mutex> lock(m_taskCipherMutex);
	// Keep sessionId in m_encryptedFileSessions so racing worker threads fail closed
	// rather than falling back to plaintext during teardown.
	m_sessionTaskCiphers.erase(sessionId);
}

std::shared_ptr<RDSChannelAead> RDSRelayConnection::RDSRelayConnectionData::findSessionTaskCipher(
	const RDSRelaySessionId &sessionId,
	bool *requiresEncryption) const
{
	std::lock_guard<std::mutex> lock(m_taskCipherMutex);
	if (requiresEncryption != nullptr)
	{
		*requiresEncryption = m_backendPolicy == RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy
			|| m_encryptedFileSessions.find(sessionId) != m_encryptedFileSessions.end();
	}
	const auto found = m_sessionTaskCiphers.find(sessionId);
	return found != m_sessionTaskCiphers.end() ? found->second : nullptr;
}

void RDSRelayConnection::RDSRelayConnectionData::run()
{
	beginStage(
		RDSRelayConnectionStage::TcpConnectingRelayConnectionStage,
		RDSRelayEventType::ConnectingRelayEventType,
		L"Resolving and connecting to Relay TCP endpoint...");

	WSADATA winsockData = {};
	int result = WSAStartup(MAKEWORD(2, 2), &winsockData);
	if (result != ERROR_SUCCESS)
	{
		completeStage(
			m_stage,
			RDSRelayEventType::ErrorRelayEventType,
			OperationErrorMessage(L"WSAStartup", result),
			result);
		ClearSensitiveString(&m_token);
		ClearSensitiveUtf8String(&m_helloNonce);
		m_running.store(false);
		completeStage(
			RDSRelayConnectionStage::ClosedRelayConnectionStage,
			RDSRelayEventType::DisconnectedRelayEventType,
			L"Relay connection closed.");
		return;
	}

	result = connectSocket();
	if (result == ERROR_SUCCESS && !m_stopRequested.load())
	{
		completeStage(
			RDSRelayConnectionStage::TcpConnectingRelayConnectionStage,
			RDSRelayEventType::StatusRelayEventType,
			L"Relay TCP connection established.");
		beginStage(
			RDSRelayConnectionStage::TlsAuthenticatingRelayConnectionStage,
			RDSRelayEventType::StatusRelayEventType,
			L"Authenticating Relay TLS endpoint...");
		result = m_tlsStream.start(socketValue(), m_tlsOptions);
		if (result == ERROR_SUCCESS)
		{
			m_tlsReady.store(true);
			RDSTlsConnectionInfo connectionInfo;
			result = m_tlsStream.getConnectionInfo(&connectionInfo);
			if (result == ERROR_SUCCESS)
			{
				completeStage(
					RDSRelayConnectionStage::TlsAuthenticatingRelayConnectionStage,
					RDSRelayEventType::ConnectedRelayEventType,
					TlsConnectionMessage(connectionInfo));
				beginStage(
					RDSRelayConnectionStage::HelloNegotiatingRelayConnectionStage,
					RDSRelayEventType::StatusRelayEventType,
					L"Negotiating Relay application protocol and capabilities...");
				result = sendHandshake();
				if (m_backendPolicy != RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy && !IsValidDeviceRouteCode(m_token))
					ClearSensitiveString(&m_token);
			}
		}
	}
	if (result == ERROR_SUCCESS && !m_stopRequested.load())
		result = eventLoop();

	if (result != ERROR_SUCCESS && !m_stopRequested.load())
	{
		m_retryableConnectionLoss = (m_monitorLiveness
				|| m_stage != RDSRelayConnectionStage::TlsAuthenticatingRelayConnectionStage)
			&& IsRetryableRelayNetworkError(result);
		completeStage(
			m_stage,
			RDSRelayEventType::ErrorRelayEventType,
			OperationErrorMessage(L"Relay connection", result),
			result);
	}
	beginStage(
		RDSRelayConnectionStage::ClosingRelayConnectionStage,
		RDSRelayEventType::StatusRelayEventType,
		L"Closing Relay connection and releasing resources...");
	ClearSensitiveString(&m_token);
	ClearSensitiveUtf8String(&m_helloNonce);
	{
		std::lock_guard<std::mutex> lock(m_sendMutex);
		ClearSensitiveUtf8String(&m_registerChallenge);
		m_tlsReady.store(false);
		m_tlsStream.reset();
	}
	closeSocket();
	m_paired.store(false);
	WSACleanup();
	m_running.store(false);
	completeStage(
		RDSRelayConnectionStage::ClosedRelayConnectionStage,
		RDSRelayEventType::DisconnectedRelayEventType,
		L"Relay connection closed.");
}

int RDSRelayConnection::RDSRelayConnectionData::connectSocket()
{
	std::string utf8Host;
	if (!WideToUtf8(m_host, &utf8Host))
		return WSAEINVAL;
	const std::string portText = std::to_string(m_port);

	ADDRINFOA hints = {};
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_protocol = IPPROTO_TCP;

	ADDRINFOA *rawAddressInfo = nullptr;
	int result = getaddrinfo(utf8Host.c_str(), portText.c_str(), &hints, &rawAddressInfo);
	if (result != ERROR_SUCCESS)
		return result;
	std::unique_ptr<ADDRINFOA, RDSAddressInfoDeleter> addressInfo(rawAddressInfo);

	for (ADDRINFOA *currentAddress = addressInfo.get();
		currentAddress != nullptr && !m_stopRequested.load();
		currentAddress = currentAddress->ai_next)
	{
		const SOCKET candidate = socket(
			currentAddress->ai_family,
			currentAddress->ai_socktype,
			currentAddress->ai_protocol);
		if (candidate == INVALID_SOCKET)
		{
			result = WSAGetLastError();
			continue;
		}
		setSocket(candidate);

		u_long nonBlocking = 1;
		if (ioctlsocket(candidate, FIONBIO, &nonBlocking) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closeSocket();
			continue;
		}

		result = connect(
			candidate,
			currentAddress->ai_addr,
			static_cast<int>(currentAddress->ai_addrlen));
		if (result == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			if (result != WSAEWOULDBLOCK && result != WSAEINPROGRESS)
			{
				closeSocket();
				continue;
			}

			const auto connectDeadline = std::chrono::steady_clock::now()
				+ std::chrono::seconds(CONNECT_TIMEOUT_SECONDS);
			int selection = 0;
			fd_set writeSet;
			fd_set exceptionSet;
			while (!m_stopRequested.load())
			{
				const auto now = std::chrono::steady_clock::now();
				if (now >= connectDeadline)
				{
					selection = 0;
					break;
				}
				const auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(
					connectDeadline - now).count();
				const long sliceUs = static_cast<long>((std::min<long long>)(
					remainingUs, SELECT_INTERVAL_MICROSECONDS));
				FD_ZERO(&writeSet);
				FD_ZERO(&exceptionSet);
				FD_SET(candidate, &writeSet);
				FD_SET(candidate, &exceptionSet);
				timeval timeout = {0, sliceUs > 0 ? sliceUs : 1000};
				selection = select(0, nullptr, &writeSet, &exceptionSet, &timeout);
				if (selection != 0)
					break;
			}
			if (m_stopRequested.load())
			{
				closeSocket();
				return WSA_OPERATION_ABORTED;
			}
			if (selection <= 0)
			{
				result = selection == 0 ? WSAETIMEDOUT : WSAGetLastError();
				closeSocket();
				continue;
			}

			int socketError = ERROR_SUCCESS;
			int socketErrorSize = sizeof(socketError);
			if (getsockopt(
				candidate,
				SOL_SOCKET,
				SO_ERROR,
				reinterpret_cast<char *>(&socketError),
				&socketErrorSize) == SOCKET_ERROR)
			{
				result = WSAGetLastError();
				closeSocket();
				continue;
			}
			if (socketError != ERROR_SUCCESS || FD_ISSET(candidate, &exceptionSet))
			{
				result = socketError == ERROR_SUCCESS ? WSAECONNREFUSED : socketError;
				closeSocket();
				continue;
			}
		}

		nonBlocking = 0;
		if (ioctlsocket(candidate, FIONBIO, &nonBlocking) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closeSocket();
			continue;
		}
		const BOOL noDelay = TRUE;
		setsockopt(candidate, IPPROTO_TCP, TCP_NODELAY,
			reinterpret_cast<const char *>(&noDelay), sizeof(noDelay));
		tcp_keepalive keepAlive = {};
		keepAlive.onoff = 1;
		keepAlive.keepalivetime = 10000;
		keepAlive.keepaliveinterval = 3000;
		DWORD keepAliveBytes = 0;
		WSAIoctl(candidate, SIO_KEEPALIVE_VALS, &keepAlive, sizeof(keepAlive),
			nullptr, 0, &keepAliveBytes, nullptr, nullptr);
		const DWORD timeout = static_cast<DWORD>(std::chrono::duration_cast<std::chrono::milliseconds>(
			MANAGED_RELAY_RESPONSE_TIMEOUT).count());
		const char *option = reinterpret_cast<const char *>(&timeout);
		if (setsockopt(candidate, SOL_SOCKET, SO_RCVTIMEO, option, sizeof(timeout)) == SOCKET_ERROR
			|| setsockopt(candidate, SOL_SOCKET, SO_SNDTIMEO, option, sizeof(timeout)) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closeSocket();
			continue;
		}
		return ERROR_SUCCESS;
	}

	if (m_stopRequested.load())
		return WSA_OPERATION_ABORTED;
	return result == ERROR_SUCCESS ? WSAECONNREFUSED : result;
}

int RDSRelayConnection::RDSRelayConnectionData::sendHandshake()
{
	const int helloResult = sendHello();
	if (helloResult != ERROR_SUCCESS)
		return helloResult;
	if (m_backendPolicy == RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy || IsValidDeviceRouteCode(m_token))
		return ERROR_SUCCESS;
	const RDSRelayMessageType messageType = m_role == RDSRelayRole::ServerRelayRole
		? RDSRelayMessageType::RegisterRelayMessageType
		: RDSRelayMessageType::ConnectRelayMessageType;
	return sendPairingCredential(messageType, m_token);
}

int RDSRelayConnection::RDSRelayConnectionData::sendHello()
{
	std::wstring nonce;
	if (GeneratePairingToken(&nonce) != ERROR_SUCCESS)
		return ERROR_GEN_FAILURE;
	std::string utf8Nonce;
	if (!WideToUtf8(nonce, &utf8Nonce))
	{
		ClearSensitiveString(&nonce);
		return WSAEINVAL;
	}
	ClearSensitiveString(&nonce);
	RDSRelayFrame frame;
	frame.type = RDSRelayMessageType::HelloRelayMessageType;
	frame.requestId = m_nextRequestId++;
	std::uint64_t backends = BackendCapabilities(m_backendPolicy);
	if (m_role == RDSRelayRole::ServerRelayRole && m_monitorLiveness && backends != 0)
		backends |= HELLO_CAPABILITY_BACKEND_FILES;
	if (EncodeHelloRequest(
		m_role == RDSRelayRole::ServerRelayRole,
		utf8Nonce,
		RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		TransportCapabilities(m_transportMode) | backends,
		&frame.payload) != RDSHelloNegotiationResult::SuccessHelloNegotiationResult)
	{
		ClearSensitiveUtf8String(&utf8Nonce);
		return WSAEINVAL;
	}
	m_helloNonce = utf8Nonce;
	m_helloRequestId = frame.requestId;
	const int result = sendFrame(frame);
	ClearSensitiveUtf8String(&utf8Nonce);
	if (result != ERROR_SUCCESS)
	{
		ClearSensitiveUtf8String(&m_helloNonce);
		m_helloRequestId = 0;
	}
	return result;
}

int RDSRelayConnection::RDSRelayConnectionData::sendPairingCredential(
	RDSRelayMessageType messageType,
	const std::wstring &token)
{
	const bool deviceCode = IsValidDeviceRouteCode(token);
	std::string utf8Token;
	if ((!deviceCode && !IsValidPairingToken(token)) || !WideToUtf8(token, &utf8Token))
		return WSAEINVAL;

	RDSRelayFrame frame;
	frame.type = messageType;
	frame.requestId = m_nextRequestId++;
	std::string payloadText;
	if (messageType == RDSRelayMessageType::RegisterRelayMessageType)
	{
		unsigned long lifetimeSeconds = 0;
		unsigned long maximumUses = 0;
		const int policyResult = LoadPairingTokenPolicy(&lifetimeSeconds, &maximumUses);
		if (policyResult != ERROR_SUCCESS)
		{
			SecureZeroMemory(utf8Token.data(), utf8Token.size());
			return policyResult;
		}
		if (deviceCode && maximumUses < MAXIMUM_PAIRING_TOKEN_USES
			&& GetEnvironmentVariableW(L"RDS_PAIRING_TOKEN_MAX_USES", nullptr, 0) == 0)
		{
			maximumUses = MAXIMUM_PAIRING_TOKEN_USES;
		}
		if (deviceCode)
		{
			// Device-code REGISTER signing, request ID allocation, and transmission run exclusively
			// on the connection worker thread (HELLO_OK or eventLoop/flushPendingDeviceRegister),
			// guaranteeing the challenge cannot rotate while signing.
			std::string registerChallenge;
			{
				std::lock_guard<std::mutex> lock(m_sendMutex);
				if (m_registerChallengeLost || m_inFlightRegisterRequestId != 0 || m_registerChallenge.empty())
				{
					SecureZeroMemory(utf8Token.data(), utf8Token.size());
					return WSAENOTCONN;
				}
				registerChallenge = m_registerChallenge;
			}
			RDSDeviceIdentityPublicKey publicKey{};
			RDSDeviceIdentitySignature signature{};
			const std::string proof = "rds/device-register/v3/" + registerChallenge + "/"
				+ utf8Token + "/" + std::to_string(frame.requestId);
			ClearSensitiveUtf8String(&registerChallenge);
			const auto loaded = LoadDeviceIdentityPublicKey(&publicKey);
			std::uint32_t signingStatus = 0;
			const auto signedProof = loaded == RDSDeviceIdentityResult::SuccessDeviceIdentityResult
				? SignDeviceIdentity(reinterpret_cast<const std::uint8_t *>(proof.data()), proof.size(),
					&signature, &signingStatus)
				: loaded;
			if (signedProof != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
			{
				SecureZeroMemory(publicKey.data(), publicKey.size());
				SecureZeroMemory(signature.data(), signature.size());
				ClearSensitiveUtf8String(&utf8Token);
				std::wostringstream message;
				if (loaded != RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
					message << L"Cannot load the Windows device identity public key for registration.";
				else if (signingStatus == ERROR_SUCCESS)
					message << L"Cannot prepare the Windows device identity key or digest for signing.";
				else
				{
					message << L"Cannot sign the device registration challenge. Windows status=0x"
						<< std::hex << std::setw(8) << std::setfill(L'0') << signingStatus;
				}
				notify(RDSRelayEventType::StatusRelayEventType, message.str());
				return ERROR_GEN_FAILURE;
			}
			payloadText = std::string("{\"DeviceCode\":\"") + utf8Token
				+ "\",\"DevicePublicKey\":\"" + EncodeLowerHex(publicKey.data(), publicKey.size())
				+ "\",\"DeviceSignature\":\"" + EncodeLowerHex(signature.data(), signature.size())
				+ "\",\"ExpiresInSeconds\":" + std::to_string(lifetimeSeconds)
				+ ",\"MaximumUses\":" + std::to_string(maximumUses) + "}";
			SecureZeroMemory(publicKey.data(), publicKey.size());
			SecureZeroMemory(signature.data(), signature.size());

			frame.payload.assign(payloadText.begin(), payloadText.end());
			int sendResult = ERROR_SUCCESS;
			{
				std::lock_guard<std::mutex> lock(m_sendMutex);
				ClearSensitiveUtf8String(&m_registerChallenge);
				m_inFlightRegisterRequestId = frame.requestId;
				m_inFlightRegisterIsDeviceCode = true;
				m_inFlightRegisterSentAt = std::chrono::steady_clock::now();
				sendResult = sendFrameLocked(frame);
				if (sendResult != ERROR_SUCCESS)
				{
					m_inFlightRegisterRequestId = 0;
					m_inFlightRegisterIsDeviceCode = false;
					m_inFlightRegisterSentAt = {};
					m_registerChallengeLost = true;
					ClearSensitiveString(&m_pendingRegisterToken);
					if (!IsRetryableRelayNetworkError(sendResult))
						sendResult = WSAECONNRESET;
				}
			}
			if (!frame.payload.empty())
				SecureZeroMemory(frame.payload.data(), frame.payload.size());
			if (!payloadText.empty())
				SecureZeroMemory(payloadText.data(), payloadText.size());
			if (!utf8Token.empty())
				SecureZeroMemory(utf8Token.data(), utf8Token.size());
			return sendResult;
		}
		else
		{
			payloadText = std::string("{\"Token\":\"") + utf8Token
				+ "\",\"ExpiresInSeconds\":" + std::to_string(lifetimeSeconds)
				+ ",\"MaximumUses\":" + std::to_string(maximumUses) + "}";
		}
	}
	else if (messageType == RDSRelayMessageType::ConnectRelayMessageType)
		payloadText = std::string(deviceCode ? "{\"DeviceCode\":\"" : "{\"Token\":\"") + utf8Token + "\"}";
	else
	{
		SecureZeroMemory(utf8Token.data(), utf8Token.size());
		return WSAEINVAL;
	}

	frame.payload.assign(payloadText.begin(), payloadText.end());
	const int result = sendFrame(frame);
	if (!frame.payload.empty())
		SecureZeroMemory(frame.payload.data(), frame.payload.size());
	if (!payloadText.empty())
		SecureZeroMemory(payloadText.data(), payloadText.size());
	if (!utf8Token.empty())
		SecureZeroMemory(utf8Token.data(), utf8Token.size());
	return result;
}

int RDSRelayConnection::RDSRelayConnectionData::flushPendingDeviceRegister()
{
	std::wstring pendingToken;
	{
		std::lock_guard<std::mutex> lock(m_sendMutex);
		if (m_registerChallengeLost)
		{
			ClearSensitiveString(&m_pendingRegisterToken);
			return WSAECONNRESET;
		}
		if (m_inFlightRegisterRequestId != 0 || m_pendingRegisterToken.empty())
			return ERROR_SUCCESS;
		if (m_registerChallenge.empty())
		{
			m_registerChallengeLost = true;
			ClearSensitiveString(&m_pendingRegisterToken);
			return WSAECONNRESET;
		}
		pendingToken.swap(m_pendingRegisterToken);
	}
	const int result = sendPairingCredential(
		RDSRelayMessageType::RegisterRelayMessageType,
		pendingToken);
	ClearSensitiveString(&pendingToken);
	if (result == ERROR_GEN_FAILURE)
	{
		notify(
			RDSRelayEventType::StatusRelayEventType,
			L"Device identity signing failed during registration renewal; keeping current challenge for retry.");
		return ERROR_SUCCESS;
	}
	return result;
}

int RDSRelayConnection::RDSRelayConnectionData::eventLoop()
{
	auto lastHeartbeat = std::chrono::steady_clock::now();
	std::uint64_t pendingHeartbeat = 0;
	while (!m_stopRequested.load())
	{
		const int renewResult = flushPendingDeviceRegister();
		if (renewResult != ERROR_SUCCESS)
			return renewResult;

		const SOCKET currentSocket = socketValue();
		if (currentSocket == INVALID_SOCKET)
			return WSAENOTSOCK;

		fd_set readSet;
		FD_ZERO(&readSet);
		int selection = 0;
		if (!m_tlsStream.hasBufferedData())
		{
			FD_SET(currentSocket, &readSet);
			timeval timeout = {0, SELECT_INTERVAL_MICROSECONDS};
			selection = select(0, &readSet, nullptr, nullptr, &timeout);
			if (selection == SOCKET_ERROR)
				return WSAGetLastError();
		}

		if (m_tlsStream.hasBufferedData()
			|| (selection > 0 && FD_ISSET(currentSocket, &readSet)))
		{
			RDSRelayFrame frame;
			int result = receiveFrame(&frame);
			if (result != ERROR_SUCCESS)
				return result;
			if (frame.type == RDSRelayMessageType::PongRelayMessageType && frame.requestId == pendingHeartbeat)
				pendingHeartbeat = 0;

			bool shouldClose = false;
			result = handleFrame(frame, &shouldClose);
			if (result != ERROR_SUCCESS || shouldClose)
				return result;
		}

		const auto now = std::chrono::steady_clock::now();
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			if (m_registerChallengeLost)
			{
				ClearSensitiveString(&m_pendingRegisterToken);
				return WSAECONNRESET;
			}
			if (m_inFlightRegisterRequestId != 0
				&& now - m_inFlightRegisterSentAt >= MANAGED_RELAY_RESPONSE_TIMEOUT)
			{
				m_inFlightRegisterRequestId = 0;
				m_inFlightRegisterIsDeviceCode = false;
				m_inFlightRegisterSentAt = {};
				m_registerChallengeLost = true;
				ClearSensitiveString(&m_pendingRegisterToken);
				return WSAETIMEDOUT;
			}
		}
		const auto sinceHeartbeat = now - lastHeartbeat;
		if ((m_stage == RDSRelayConnectionStage::HelloNegotiatingRelayConnectionStage
				|| m_stage == RDSRelayConnectionStage::RegisteringRelayConnectionStage)
			&& now - m_stageStarted >= MANAGED_RELAY_RESPONSE_TIMEOUT)
		{
			return WSAETIMEDOUT;
		}
		if (pendingHeartbeat != 0 && sinceHeartbeat >= MANAGED_HEARTBEAT_RESPONSE_TIMEOUT)
			return WSAETIMEDOUT;
		const bool readyForHeartbeat = m_helloNonce.empty()
			&& (m_stage == RDSRelayConnectionStage::WaitingForPeerRelayConnectionStage
				|| m_stage == RDSRelayConnectionStage::PairedRelayConnectionStage);
		if (readyForHeartbeat && pendingHeartbeat == 0
			&& sinceHeartbeat >= std::chrono::seconds(m_heartbeatIntervalSeconds))
		{
			RDSRelayFrame heartbeat;
			heartbeat.type = RDSRelayMessageType::PingRelayMessageType;
			heartbeat.requestId = m_nextRequestId++;
			heartbeat.sessionId = m_sessionId;
			const int result = sendFrame(heartbeat);
			if (result != ERROR_SUCCESS)
				return result;
			pendingHeartbeat = heartbeat.requestId;
			lastHeartbeat = std::chrono::steady_clock::now();
		}
	}
	return ERROR_SUCCESS;
}

int RDSRelayConnection::RDSRelayConnectionData::handleFrame(
	const RDSRelayFrame &frame,
	bool *shouldClose)
{
	if (shouldClose == nullptr)
		return WSAEINVAL;
	*shouldClose = false;
	if (!m_helloNonce.empty()
		&& frame.type != RDSRelayMessageType::HelloOkRelayMessageType
		&& frame.type != RDSRelayMessageType::ErrorRelayMessageType)
	{
		return WSAEPROTONOSUPPORT;
	}

	switch (frame.type)
	{
	case RDSRelayMessageType::HelloOkRelayMessageType:
	{
		std::uint32_t negotiatedMaximumPayload = 0;
		std::uint64_t negotiatedCapabilities = 0;
		std::string registerChallenge;
		std::int64_t serverTimeUnix = 0;
		if (frame.requestId != m_helloRequestId
			|| frame.sessionId != RDSRelaySessionId()
			|| ValidateHelloResponse(
			frame.payload,
			m_helloNonce,
			RELAY_DEFAULT_MAXIMUM_PAYLOAD,
			&negotiatedMaximumPayload,
			&negotiatedCapabilities,
			&registerChallenge,
			&serverTimeUnix)
			!= RDSHelloNegotiationResult::SuccessHelloNegotiationResult)
		{
			ClearSensitiveUtf8String(&m_helloNonce);
			m_helloRequestId = 0;
			return WSAEPROTONOSUPPORT;
		}
		m_negotiatedCapabilities.store(negotiatedCapabilities);
		m_maximumPayload.store(negotiatedMaximumPayload);
		if (serverTimeUnix > 0 && (negotiatedCapabilities & HELLO_CAPABILITY_SERVER_TIME) != 0)
		{
			m_relayServerTimeUnix = serverTimeUnix;
			m_relayServerTimeSteadyMs = MonotonicMilliseconds64();
		}
		else
		{
			m_relayServerTimeUnix = 0;
			m_relayServerTimeSteadyMs = 0;
		}
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			m_registerChallenge = std::move(registerChallenge);
			m_inFlightRegisterRequestId = 0;
			m_inFlightRegisterIsDeviceCode = false;
			m_inFlightRegisterSentAt = {};
			m_registerChallengeLost = false;
		}
		ClearSensitiveUtf8String(&m_helloNonce);
		m_helloRequestId = 0;
		completeStage(
			RDSRelayConnectionStage::HelloNegotiatingRelayConnectionStage,
			RDSRelayEventType::StatusRelayEventType,
			L"Relay protocol v2 capabilities negotiated.");
		beginStage(
			RDSRelayConnectionStage::RegisteringRelayConnectionStage,
			RDSRelayEventType::StatusRelayEventType,
			m_role == RDSRelayRole::ServerRelayRole
				? L"Registering the Server pairing token..."
				: L"Authenticating the Client pairing token...");
		if (m_backendPolicy == RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy || IsValidDeviceRouteCode(m_token))
		{
			if (m_backendPolicy == RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy
				&& (negotiatedCapabilities & HELLO_CAPABILITY_BACKEND_FILES) == 0)
			{
				notify(RDSRelayEventType::ErrorRelayEventType, L"The Relay needs an update for file-only connections.");
				return WSAEPROTONOSUPPORT;
			}
			if (IsValidDeviceRouteCode(m_token)
				&& (negotiatedCapabilities & HELLO_CAPABILITY_DEVICE_CODE_ROUTE) == 0)
			{
				notify(RDSRelayEventType::ErrorRelayEventType, L"The Relay needs an update for 9-digit device code routing.");
				return WSAEPROTONOSUPPORT;
			}
			if (m_role == RDSRelayRole::ServerRelayRole && IsValidDeviceRouteCode(m_token))
			{
				std::lock_guard<std::mutex> lock(m_sendMutex);
				if (m_registerChallenge.empty())
				{
					notify(RDSRelayEventType::ErrorRelayEventType, L"The Relay did not issue a registration challenge.");
					return WSAEPROTONOSUPPORT;
				}
			}
			const RDSRelayMessageType messageType = m_role == RDSRelayRole::ServerRelayRole
				? RDSRelayMessageType::RegisterRelayMessageType
				: RDSRelayMessageType::ConnectRelayMessageType;
			const int result = sendPairingCredential(messageType, m_token);
			ClearSensitiveString(&m_token);
			return result;
		}
		break;
	}
	case RDSRelayMessageType::RegisterOkRelayMessageType:
	{
		std::uint64_t expectedRequestId = 0;
		bool deviceCodeRegister = false;
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			expectedRequestId = m_inFlightRegisterRequestId;
			deviceCodeRegister = m_deviceCodeRegistrationMode || m_inFlightRegisterIsDeviceCode;
		}
		std::string nextChallenge;
		if (deviceCodeRegister)
		{
			// A 9-digit device-code connection only accepts REGISTER_OK matching the exact
			// in-flight request ID and carrying a valid fresh 64-hex NextChallenge.
			// Duplicate, late, or unsolicited REGISTER_OK frames when no request is in flight are rejected.
			if (expectedRequestId == 0 || frame.requestId != expectedRequestId
				|| frame.payload.empty()
				|| !ParseRegisterOkChallenge(frame.payload, &nextChallenge))
			{
				std::lock_guard<std::mutex> lock(m_sendMutex);
				m_inFlightRegisterRequestId = 0;
				m_inFlightRegisterIsDeviceCode = false;
				m_inFlightRegisterSentAt = {};
				m_registerChallengeLost = true;
				ClearSensitiveString(&m_pendingRegisterToken);
				return WSAEPROTONOSUPPORT;
			}
		}
		else
		{
			if ((expectedRequestId != 0 && frame.requestId != expectedRequestId)
				|| (!frame.payload.empty() && !ParseRegisterOkChallenge(frame.payload, &nextChallenge)))
			{
				return WSAEPROTONOSUPPORT;
			}
		}
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			m_inFlightRegisterRequestId = 0;
			m_inFlightRegisterIsDeviceCode = false;
			m_inFlightRegisterSentAt = {};
			m_registerChallengeLost = false;
			if (!nextChallenge.empty())
				m_registerChallenge = std::move(nextChallenge);
		}
		if (m_stage == RDSRelayConnectionStage::RegisteringRelayConnectionStage)
		{
			completeStage(
				RDSRelayConnectionStage::RegisteringRelayConnectionStage,
				RDSRelayEventType::RegisteredRelayEventType,
				L"Server pairing token registered.");
			beginStage(
				RDSRelayConnectionStage::WaitingForPeerRelayConnectionStage,
				RDSRelayEventType::StatusRelayEventType,
				L"Server registered; waiting for a Client.");
		}
		else
		{
			notify(
				RDSRelayEventType::StatusRelayEventType,
				L"Pairing token rotated; existing sessions are unchanged.");
		}
		const int pendingResult = flushPendingDeviceRegister();
		if (pendingResult != ERROR_SUCCESS)
			return pendingResult;
		break;
	}
	case RDSRelayMessageType::PairOkRelayMessageType:
	{
		const bool isTlsRestart = m_pendingTlsSessions.erase(frame.sessionId) != 0;
		RDSRdpBackend backend = RDSRdpBackend::UnspecifiedRdpBackend;
		if (frame.sessionId == RDSRelaySessionId()
			|| !GetPairedBackend(frame.payload, m_backendPolicy, m_role == RDSRelayRole::ServerRelayRole && m_monitorLiveness,
				m_negotiatedCapabilities.load(), &backend))
			return WSAEPROTONOSUPPORT;
		if (m_role == RDSRelayRole::ClientRelayRole && m_paired.load() && !isTlsRestart)
			return WSAEPROTONOSUPPORT;
		m_sessionId = frame.sessionId;
		m_paired.store(true);
		std::wstring message = isTlsRestart
			? L"[TLS/TCP Fallback] New session paired; control approval is required again."
			: L"Relay pairing completed.";
		if (backend == RDSRdpBackend::LoopbackRdpBackend)
			message += L" RDP backend: Loopback.";
		else if (backend == RDSRdpBackend::DirectRdpBackend)
			message += L" RDP backend: Direct COM.";
		else if (backend == RDSRdpBackend::FilesOnlyRdpBackend)
		{
			{
				std::lock_guard<std::mutex> lock(m_taskCipherMutex);
				m_encryptedFileSessions.insert(frame.sessionId);
			}
			message += L" File-only session.";
		}
		completeStage(
			RDSRelayConnectionStage::PairedRelayConnectionStage,
			RDSRelayEventType::PairedRelayEventType,
			message,
			ERROR_SUCCESS,
			frame.sessionId,
			backend);
		break;
	}
	case RDSRelayMessageType::SessionResetRelayMessageType:
	{
		RDSRelaySessionId replacement = {};
		if (!m_paired.load() || frame.requestId == 0
			|| m_transportMode == RDSTransportMode::KcpTransportMode
			|| !DecodeSessionReset(frame.payload, frame.sessionId, &replacement)
			|| (m_role == RDSRelayRole::ClientRelayRole && frame.sessionId != m_sessionId))
		{
			return WSAEPROTONOSUPPORT;
		}
		if (!m_pendingTlsSessions.insert(replacement).second)
			return WSAEPROTONOSUPPORT;
		notify(
			RDSRelayEventType::SessionResetRelayEventType,
			L"[Recovering] Old session revoked; restarting RDP over TLS/TCP with fresh permissions.",
			frame.sessionId);
		break;
	}
	case RDSRelayMessageType::PongRelayMessageType:
		break;
	case RDSRelayMessageType::DataOfferRelayMessageType:
	{
		if (m_transportMode == RDSTransportMode::TlsTcpTransportMode
			|| m_pendingTlsSessions.find(frame.sessionId) != m_pendingTlsSessions.end())
		{
			return WSAEPROTONOSUPPORT;
		}
		RDSDataOffer offer;
		if (DecodeDataOffer(frame.payload, &offer)
			!= RDSDataOfferResult::SuccessDataOfferResult)
			return WSAEPROTONOSUPPORT;
		offer.serverTimeBaseUnix = m_relayServerTimeUnix;
		offer.serverTimeBaseSteadyMs = m_relayServerTimeSteadyMs;
		if (m_role == RDSRelayRole::ClientRelayRole)
		{
			const std::int64_t relayNow = m_relayServerTimeUnix > 0
				? m_relayServerTimeUnix + (MonotonicMilliseconds64() - m_relayServerTimeSteadyMs) / 1000LL
				: static_cast<std::int64_t>(std::time(nullptr));
			const std::int64_t remainingSeconds = offer.expiresAtUnix - relayNow;
			const auto interval = (std::max)(std::int64_t{3}, remainingSeconds / 3);
			m_heartbeatIntervalSeconds = static_cast<long>((std::min)(
				static_cast<std::int64_t>(m_heartbeatIntervalSeconds), interval));
		}
		std::lock_guard<std::mutex> lock(m_dataObserverMutex);
		if (m_dataOfferObserver != nullptr)
			m_dataOfferObserver->onRelayDataOffer(frame.sessionId, offer);
		break;
	}
	case RDSRelayMessageType::TunnelDataRelayMessageType:
	{
		std::lock_guard<std::mutex> lock(m_dataObserverMutex);
		const auto observer = m_dataObservers.find(frame.sessionId);
		if (observer != m_dataObservers.end() && observer->second != nullptr)
			observer->second->onRelayData(frame.payload);
		break;
	}
	case RDSRelayMessageType::InvitationRelayMessageType:
	{
		std::lock_guard<std::mutex> lock(m_dataObserverMutex);
		if (m_invitationObserver != nullptr)
			m_invitationObserver->onRelayInvitation(frame.sessionId, frame.payload);
		break;
	}
	case RDSRelayMessageType::ControlRequestRelayMessageType:
	case RDSRelayMessageType::ControlGrantedRelayMessageType:
	case RDSRelayMessageType::ControlDeniedRelayMessageType:
	case RDSRelayMessageType::ControlReleaseRelayMessageType:
	case RDSRelayMessageType::ControlRevokedRelayMessageType:
	{
		std::lock_guard<std::mutex> lock(m_dataObserverMutex);
		if (m_controlObserver != nullptr)
			m_controlObserver->onRelayControlMessage(frame.type, frame.sessionId);
		break;
	}
	case RDSRelayMessageType::CommandOfferRelayMessageType:
	case RDSRelayMessageType::CommandAcceptRelayMessageType:
	case RDSRelayMessageType::CommandRejectRelayMessageType:
	case RDSRelayMessageType::CommandCancelRelayMessageType:
	case RDSRelayMessageType::CommandOutputRelayMessageType:
	case RDSRelayMessageType::CommandResultRelayMessageType:
	case RDSRelayMessageType::FileOfferRelayMessageType:
	case RDSRelayMessageType::FileAcceptRelayMessageType:
	case RDSRelayMessageType::FileChunkRelayMessageType:
	case RDSRelayMessageType::FileAckRelayMessageType:
	case RDSRelayMessageType::FileFinishRelayMessageType:
	case RDSRelayMessageType::FileVerifyRelayMessageType:
	case RDSRelayMessageType::FileCancelRelayMessageType:
	case RDSRelayMessageType::TaskErrorRelayMessageType:
	case RDSRelayMessageType::DiagnosticRequestRelayMessageType:
	case RDSRelayMessageType::DiagnosticResultRelayMessageType:
	case RDSRelayMessageType::TerminalOpenRelayMessageType:
	case RDSRelayMessageType::TerminalAcceptRelayMessageType:
	case RDSRelayMessageType::TerminalRejectRelayMessageType:
	case RDSRelayMessageType::TerminalInputRelayMessageType:
	case RDSRelayMessageType::TerminalOutputRelayMessageType:
	case RDSRelayMessageType::TerminalCloseRelayMessageType:
	case RDSRelayMessageType::TerminalResultRelayMessageType:
	case RDSRelayMessageType::FileListRequestRelayMessageType:
	case RDSRelayMessageType::FileListResultRelayMessageType:
	case RDSRelayMessageType::FilePullRequestRelayMessageType:
	case RDSRelayMessageType::KeyCommitRelayMessageType:
	case RDSRelayMessageType::KeyRevealRelayMessageType:
	case RDSRelayMessageType::KeyConfirmationRelayMessageType:
	case RDSRelayMessageType::KeyRejectRelayMessageType:
	case RDSRelayMessageType::TransportReadyRelayMessageType:
	case RDSRelayMessageType::ViewerReadyRelayMessageType:
	case RDSRelayMessageType::StreamingRelayMessageType:
	case RDSRelayMessageType::DataLeaseRelayMessageType:
	{
		std::vector<std::uint8_t> decryptedPayload;
		const std::vector<std::uint8_t> *deliveredPayload = &frame.payload;
		if (IsEncryptedFileTaskMessage(frame.type))
		{
			bool requiresEncryption = false;
			const auto cipher = findSessionTaskCipher(frame.sessionId, &requiresEncryption);
			if ((requiresEncryption && !cipher)
				|| (cipher && cipher->decrypt(
					frame.sessionId,
					frame.type,
					frame.requestId,
					frame.payload,
					&decryptedPayload) != RDSAeadResult::SuccessAeadResult))
			{
				clearSessionTaskCipher(frame.sessionId);
				if (m_role == RDSRelayRole::ServerRelayRole)
				{
					closeSession(frame.sessionId);
					notify(
						RDSRelayEventType::ParticipantDisconnectedRelayEventType,
						L"Encrypted file session authentication failed; session closed.",
						frame.sessionId);
					break;
				}
				notify(
					RDSRelayEventType::ErrorRelayEventType,
					L"Encrypted file session authentication failed; session closed.",
					frame.sessionId);
				return WSAEPROTONOSUPPORT;
			}
			if (cipher)
				deliveredPayload = &decryptedPayload;
		}
		std::lock_guard<std::mutex> lock(m_dataObserverMutex);
		if (m_taskObserver != nullptr)
		{
			m_taskObserver->onRelayTaskMessage(
				frame.type,
				frame.requestId,
				frame.sessionId,
				*deliveredPayload);
		}
		break;
	}
	case RDSRelayMessageType::PairFailedRelayMessageType:
		completeStage(
			m_stage,
			RDSRelayEventType::ErrorRelayEventType,
			Utf8ToWide(frame.payload),
			ERROR_ACCESS_DENIED);
		*shouldClose = true;
		break;
	case RDSRelayMessageType::ErrorRelayMessageType:
	{
		const std::wstring response = Utf8ToWide(frame.payload);
		bool registerRenewalFailed = false;
		{
			std::lock_guard<std::mutex> lock(m_sendMutex);
			if (frame.requestId != 0 && frame.requestId == m_inFlightRegisterRequestId)
			{
				m_inFlightRegisterRequestId = 0;
				m_inFlightRegisterIsDeviceCode = false;
				m_inFlightRegisterSentAt = {};
				m_registerChallengeLost = true;
				ClearSensitiveString(&m_pendingRegisterToken);
				registerRenewalFailed = true;
			}
		}
		// The relay sends connection-wide timeout and protocol errors without a request ID.
		// A rejected in-flight REGISTER renewal also loses the one-time challenge and must reconnect.
		*shouldClose = frame.requestId == 0 || !m_paired.load() || registerRenewalFailed;
		if (*shouldClose)
		{
			const bool idleTimeout = frame.requestId == 0
				&& (response.rfind(L"{\"Code\":\"IDLE_TIMEOUT\",", 0) == 0
					|| response.rfind(L"{\"Code\":\"PAIR_TIMEOUT\",", 0) == 0);
			// The old registration can remain at the relay until its read deadline expires,
			// and transient rate/capacity limits can clear on backoff.
			const bool registrationBusy = (m_stage == RDSRelayConnectionStage::RegisteringRelayConnectionStage
					&& response.rfind(L"{\"Code\":\"DUPLICATE_TOKEN\",", 0) == 0)
				|| response.rfind(L"{\"Code\":\"RATE_LIMITED\",", 0) == 0
				|| response.rfind(L"{\"Code\":\"CAPACITY_LIMIT\",", 0) == 0;
			const bool ownershipConflict = response.rfind(L"{\"Code\":\"DEVICE_OWNERSHIP_MISMATCH\",", 0) == 0;
			m_retryableConnectionLoss = m_role == RDSRelayRole::ServerRelayRole
				&& !ownershipConflict
				&& (idleTimeout || registrationBusy || registerRenewalFailed);
			completeStage(
				m_stage,
				RDSRelayEventType::ErrorRelayEventType,
				response,
				idleTimeout ? WSAETIMEDOUT : ERROR_ACCESS_DENIED);
		}
		else
		{
			notify(RDSRelayEventType::ErrorRelayEventType, response);
		}
		break;
	}
	case RDSRelayMessageType::CloseRelayMessageType:
		clearSessionTaskCipher(frame.sessionId);
		if (m_role == RDSRelayRole::ServerRelayRole
			&& frame.sessionId != RDSRelaySessionId())
		{
			notify(
				RDSRelayEventType::ParticipantDisconnectedRelayEventType,
				L"A remote participant disconnected.",
				frame.sessionId);
		}
		else
		{
			if (m_role == RDSRelayRole::ServerRelayRole && m_monitorLiveness)
				m_retryableConnectionLoss = true;
			notify(RDSRelayEventType::StatusRelayEventType, L"Relay closed the current session.");
			*shouldClose = true;
		}
		break;
	default:
		return WSAEPROTONOSUPPORT;
	}
	return ERROR_SUCCESS;
}

int RDSRelayConnection::RDSRelayConnectionData::sendFrame(const RDSRelayFrame &frame)
{
	std::lock_guard<std::mutex> lock(m_sendMutex);
	return sendFrameLocked(frame);
}

int RDSRelayConnection::RDSRelayConnectionData::sendFrameLocked(const RDSRelayFrame &frame)
{
	std::vector<std::uint8_t> encodedFrame;
	const RDSRelayProtocolResult result = EncodeRelayFrame(
		frame,
		m_maximumPayload.load(),
		&encodedFrame);
	if (result != RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return WSAEMSGSIZE;
	const int sendResult = sendAll(encodedFrame);
	if (frame.type == RDSRelayMessageType::RegisterRelayMessageType
		|| frame.type == RDSRelayMessageType::ConnectRelayMessageType)
	{
		SecureZeroMemory(encodedFrame.data(), encodedFrame.size());
	}
	return sendResult;
}

int RDSRelayConnection::RDSRelayConnectionData::receiveFrame(RDSRelayFrame *frame)
{
	if (frame == nullptr)
		return WSAEINVAL;

	std::array<std::uint8_t, RELAY_HEADER_SIZE> encodedHeader = {};
	int result = receiveAll(encodedHeader.data(), encodedHeader.size());
	if (result != ERROR_SUCCESS)
		return result;

	RDSRelayHeader header;
	if (DecodeRelayHeader(
		encodedHeader,
		m_maximumPayload.load(),
		&header) != RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return WSAEPROTONOSUPPORT;

	frame->type = header.type;
	frame->requestId = header.requestId;
	frame->sessionId = header.sessionId;
	frame->payload.resize(header.payloadLength);
	if (frame->payload.empty())
		return ERROR_SUCCESS;
	return receiveAll(frame->payload.data(), frame->payload.size());
}

int RDSRelayConnection::RDSRelayConnectionData::sendAll(
	const std::vector<std::uint8_t> &data)
{
	if (m_stopRequested.load())
		return WSA_OPERATION_ABORTED;
	if (!m_tlsReady.load())
		return WSAENOTCONN;
	return m_tlsStream.sendAll(data.data(), data.size());
}

int RDSRelayConnection::RDSRelayConnectionData::receiveAll(
	std::uint8_t *data,
	std::size_t size)
{
	if (data == nullptr && size > 0)
		return WSAEINVAL;

	if (m_stopRequested.load())
		return WSA_OPERATION_ABORTED;
	return m_tlsStream.receiveAll(data, size);
}

SOCKET RDSRelayConnection::RDSRelayConnectionData::socketValue() const
{
	std::lock_guard<std::mutex> lock(m_socketMutex);
	return m_socket;
}

void RDSRelayConnection::RDSRelayConnectionData::setSocket(SOCKET socketValue)
{
	std::lock_guard<std::mutex> lock(m_socketMutex);
	m_socket = socketValue;
}

void RDSRelayConnection::RDSRelayConnectionData::closeSocket()
{
	std::lock_guard<std::mutex> lock(m_socketMutex);
	if (m_socket == INVALID_SOCKET)
		return;

	shutdown(m_socket, SD_BOTH);
	closesocket(m_socket);
	m_socket = INVALID_SOCKET;
}

void RDSRelayConnection::RDSRelayConnectionData::notify(
	RDSRelayEventType type,
	const std::wstring &message) const
{
	if (m_observer != nullptr)
		m_observer->onRelayEvent(RDSRelayEvent(type, message));
}

void RDSRelayConnection::RDSRelayConnectionData::notify(
	RDSRelayEventType type,
	const std::wstring &message,
	const RDSRelaySessionId &sessionId) const
{
	if (m_observer != nullptr)
		m_observer->onRelayEvent(RDSRelayEvent(type, message, sessionId));
}

void RDSRelayConnection::RDSRelayConnectionData::beginStage(
	RDSRelayConnectionStage stage,
	RDSRelayEventType type,
	const std::wstring &message)
{
	m_stage = stage;
	m_stageStarted = std::chrono::steady_clock::now();
	if (m_observer == nullptr)
		return;
	RDSRelayEvent event(type, message);
	event.stage = stage;
	m_observer->onRelayEvent(event);
}

void RDSRelayConnection::RDSRelayConnectionData::completeStage(
	RDSRelayConnectionStage stage,
	RDSRelayEventType type,
	const std::wstring &message,
	int errorCode,
	const RDSRelaySessionId &sessionId)
{
	completeStage(stage, type, message, errorCode, sessionId, RDSRdpBackend::UnspecifiedRdpBackend);
}

void RDSRelayConnection::RDSRelayConnectionData::completeStage(
	RDSRelayConnectionStage stage,
	RDSRelayEventType type,
	const std::wstring &message,
	int errorCode,
	const RDSRelaySessionId &sessionId,
	RDSRdpBackend backend)
{
	const auto now = std::chrono::steady_clock::now();
	const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
		now - m_stageStarted).count();
	m_stage = stage;
	m_stageStarted = now;
	if (m_observer == nullptr)
		return;
	RDSRelayEvent event(type, message, sessionId);
	event.stage = stage;
	event.durationMilliseconds = elapsed < 0
		? 0
		: static_cast<std::uint64_t>(elapsed);
	event.errorCode = errorCode;
	event.stageCompleted = true;
	event.retryableConnectionLoss = type == RDSRelayEventType::DisconnectedRelayEventType
		&& m_retryableConnectionLoss && !m_stopRequested.load();
	event.rdpBackend = backend;
	m_observer->onRelayEvent(event);
}

RDSRelayConnection::RDSRelayConnection(IRDSRelayConnectionObserver *observer)
	: m_data(std::make_unique<RDSRelayConnectionData>(observer))
{
}

RDSRelayConnection::~RDSRelayConnection() = default;

int RDSRelayConnection::start(
	RDSRelayRole role,
	const std::wstring &host,
	std::uint16_t port,
	const std::wstring &token)
{
	return start(role, host, port, token, RDSRdpBackendPolicy::LegacyRdpBackendPolicy);
}

int RDSRelayConnection::start(
	RDSRelayRole role,
	const std::wstring &host,
	std::uint16_t port,
	const std::wstring &token,
	RDSRdpBackendPolicy backendPolicy,
	bool monitorLiveness)
{
	return m_data->start(role, host, port, token, backendPolicy, monitorLiveness);
}

void RDSRelayConnection::abortIo()
{
	m_data->abortIo();
}

void RDSRelayConnection::stop()
{
	m_data->stop();
}

bool RDSRelayConnection::isRunning() const
{
	return m_data->isRunning();
}

std::uint32_t RDSRelayConnection::maximumPayload() const
{
	return m_data->maximumPayload();
}

RDSConnectionCounters RDSRelayConnection::tcpCounters() const
{
	return m_data->tcpCounters();
}

void RDSRelayConnection::setDataObserver(
	const RDSRelaySessionId &sessionId,
	IRDSRelayDataObserver *observer)
{
	m_data->setDataObserver(sessionId, observer);
}

void RDSRelayConnection::clearDataObserver(
	const RDSRelaySessionId &sessionId,
	IRDSRelayDataObserver *observer)
{
	m_data->clearDataObserver(sessionId, observer);
}

void RDSRelayConnection::setDataOfferObserver(IRDSRelayDataOfferObserver *observer)
{
	m_data->setDataOfferObserver(observer);
}

void RDSRelayConnection::setInvitationObserver(
	IRDSRelayInvitationObserver *observer)
{
	m_data->setInvitationObserver(observer);
}

void RDSRelayConnection::setControlObserver(IRDSRelayControlObserver *observer)
{
	m_data->setControlObserver(observer);
}

void RDSRelayConnection::setTaskObserver(IRDSRelayTaskObserver *observer)
{
	m_data->setTaskObserver(observer);
}

int RDSRelayConnection::rotatePairingToken(const std::wstring &token)
{
	return m_data->rotatePairingToken(token);
}

int RDSRelayConnection::closeSession(const RDSRelaySessionId &sessionId)
{
	return m_data->closeSession(sessionId);
}

int RDSRelayConnection::requestTlsFallback(
	const RDSRelaySessionId &sessionId,
	RDSTransportFailureReason reason)
{
	return m_data->requestTlsFallback(sessionId, reason);
}

int RDSRelayConnection::sendTunnelData(
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &data)
{
	return m_data->sendTunnelData(sessionId, data);
}

int RDSRelayConnection::sendInvitation(
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &invitation)
{
	return m_data->sendInvitation(sessionId, invitation);
}

int RDSRelayConnection::sendControlMessage(
	RDSRelayMessageType messageType,
	const RDSRelaySessionId &sessionId)
{
	return m_data->sendControlMessage(messageType, sessionId);
}

int RDSRelayConnection::sendTaskMessage(
	RDSRelayMessageType messageType,
	std::uint64_t requestId,
	const RDSRelaySessionId &sessionId,
	const std::vector<std::uint8_t> &payload)
{
	return m_data->sendTaskMessage(messageType, requestId, sessionId, payload);
}

int RDSRelayConnection::setSessionTaskCipher(
	const RDSRelaySessionId &sessionId,
	const RDSAeadKeyMaterial &keyMaterial)
{
	return m_data->setSessionTaskCipher(sessionId, keyMaterial);
}

void RDSRelayConnection::clearSessionTaskCipher(const RDSRelaySessionId &sessionId)
{
	m_data->clearSessionTaskCipher(sessionId);
}

bool IsRetryableRelayNetworkError(int errorCode)
{
	switch (errorCode)
	{
	case WSAECONNRESET:
	case WSAECONNABORTED:
	case WSAECONNREFUSED:
	case WSAENETDOWN:
	case WSAENETRESET:
	case WSAENETUNREACH:
	case WSAEHOSTUNREACH:
	case WSAETIMEDOUT:
	case WSATRY_AGAIN:
	case WSAHOST_NOT_FOUND:
	case WSANO_DATA:
	case WSANO_RECOVERY:
	case WSAEADDRNOTAVAIL:
	case WSAEWOULDBLOCK:
	case WSAENOBUFS:
	case WSAENOTCONN:
	case WSAESHUTDOWN:
		return true;
	default:
		return false;
	}
}
}
