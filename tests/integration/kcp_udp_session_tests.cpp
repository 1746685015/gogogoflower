/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Exercise two Win32 UDP/KCP sessions through a real local UDP Relay.
 */

#include "remote/kcp_udp_session.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <rdpencomapi.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "remote/data_plane_auth.h"
#include "remote/rdp_transport_stream.h"
#include "remote/udp_envelope.h"

namespace
{

bool SameAddress(const SOCKADDR_IN &left, const SOCKADDR_IN &right)
{
	return left.sin_family == right.sin_family
		&& left.sin_port == right.sin_port
		&& left.sin_addr.s_addr == right.sin_addr.s_addr;
}

class RDSFakeKturn final
{
public:
	RDSFakeKturn()
		: m_socket(INVALID_SOCKET)
		, m_stopRequested(false)
		, m_dropAll(false)
		, m_dropData(false)
		, m_hasServer(false)
		, m_hasClient(false)
		, m_dataPacketNumber(0)
		, m_dropEvery(9)
		, m_delayMilliseconds(0)
		, m_queuedBytes(0)
		, m_delayedPackets()
		, m_droppedDatagrams(0)
	{
		m_serverAddress = {};
		m_clientAddress = {};
	}

	~RDSFakeKturn()
	{
		stop();
	}

	int start(remote::RDSDataOffer *serverOffer, remote::RDSDataOffer *clientOffer)
	{
		if (serverOffer == nullptr || clientOffer == nullptr)
			return ERROR_INVALID_PARAMETER;
		WSADATA winsockData = {};
		int result = WSAStartup(MAKEWORD(2, 2), &winsockData);
		if (result != ERROR_SUCCESS)
			return result;

		m_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (m_socket == INVALID_SOCKET)
		{
			result = WSAGetLastError();
			WSACleanup();
			return result;
		}
		SOCKADDR_IN address = {};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		address.sin_port = 0;
		if (bind(
			m_socket,
			reinterpret_cast<const SOCKADDR *>(&address),
			sizeof(address)) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closesocket(m_socket);
			m_socket = INVALID_SOCKET;
			WSACleanup();
			return result;
		}
		int addressLength = sizeof(address);
		if (getsockname(
			m_socket,
			reinterpret_cast<SOCKADDR *>(&address),
			&addressLength) == SOCKET_ERROR)
		{
			result = WSAGetLastError();
			closesocket(m_socket);
			m_socket = INVALID_SOCKET;
			WSACleanup();
			return result;
		}

		const std::string endpoint =
			"127.0.0.1:" + std::to_string(ntohs(address.sin_port));
		serverOffer->address = endpoint;
		clientOffer->address = endpoint;
		m_serverOffer = *serverOffer;
		m_clientOffer = *clientOffer;
		m_stopRequested.store(false);
		m_worker = std::thread(&RDSFakeKturn::run, this);
		return ERROR_SUCCESS;
	}

	void setBlackhole(bool allPackets)
	{
		m_dropAll.store(allPackets);
		m_dropData.store(true);
	}

	void setNetwork(unsigned int delayMilliseconds, unsigned int dropEvery)
	{
		m_delayMilliseconds = delayMilliseconds;
		m_dropEvery = dropEvery;
	}

	std::uint64_t droppedDatagrams() const
	{
		return m_droppedDatagrams.load();
	}

	void stop()
	{
		m_stopRequested.store(true);
		if (m_worker.joinable())
			m_worker.join();
		if (m_socket != INVALID_SOCKET)
		{
			closesocket(m_socket);
			m_socket = INVALID_SOCKET;
			WSACleanup();
		}
	}

private:
	struct RDSPendingDatagram
	{
		std::vector<std::uint8_t> packet;
		SOCKADDR_IN destination = {};
		std::chrono::steady_clock::time_point due = {};
	};

	void flushDelayedPackets()
	{
		const auto now = std::chrono::steady_clock::now();
		while (!m_delayedPackets.empty() && m_delayedPackets.front().due <= now)
		{
			const auto &datagram = m_delayedPackets.front();
			sendto(m_socket, reinterpret_cast<const char *>(datagram.packet.data()),
				static_cast<int>(datagram.packet.size()), 0,
				reinterpret_cast<const SOCKADDR *>(&datagram.destination), sizeof(datagram.destination));
			m_queuedBytes -= datagram.packet.size();
			m_delayedPackets.pop_front();
		}
	}

	void run()
	{
		while (!m_stopRequested.load())
		{
			flushDelayedPackets();
			fd_set readSet;
			FD_ZERO(&readSet);
			FD_SET(m_socket, &readSet);
			timeval timeout = {0, 20000};
			const int selection = select(0, &readSet, nullptr, nullptr, &timeout);
			if (selection <= 0)
				continue;

			std::array<std::uint8_t,
				remote::UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE + 1U> buffer{};
			SOCKADDR_IN source = {};
			int sourceLength = sizeof(source);
			const int received = recvfrom(
				m_socket,
				reinterpret_cast<char *>(buffer.data()),
				static_cast<int>(buffer.size()),
				0,
				reinterpret_cast<SOCKADDR *>(&source),
				&sourceLength);
			if (received <= 0
				|| received > static_cast<int>(remote::UDP_ENVELOPE_MAXIMUM_DATAGRAM_SIZE))
				continue;
			std::vector<std::uint8_t> packet(
				buffer.begin(),
				buffer.begin() + received);
			handlePacket(packet, source);
		}
	}

	void handlePacket(
		const std::vector<std::uint8_t> &packet,
		const SOCKADDR_IN &source)
	{
		if (m_dropAll.load())
			return;
		remote::RDSUdpEnvelope envelope;
		if (remote::DecodeUdpEnvelope(packet, &envelope)
			!= remote::RDSUdpEnvelopeResult::SuccessUdpEnvelopeResult
			|| envelope.routeId != m_serverOffer.routeId
			|| envelope.generation != m_serverOffer.generation)
			return;
		if (envelope.type == remote::RDSUdpPacketType::DataHelloUdpPacketType)
		{
			if (envelope.payload.size() != 49U)
				return;
			if (envelope.payload[0] == static_cast<std::uint8_t>(
				remote::RDSDataEndpointRole::ServerDataEndpointRole))
			{
				m_serverAddress = source;
				m_hasServer = true;
			}
			else if (envelope.payload[0] == static_cast<std::uint8_t>(
				remote::RDSDataEndpointRole::ClientDataEndpointRole))
			{
				m_clientAddress = source;
				m_hasClient = true;
			}
			if (m_hasServer && m_hasClient)
				sendReady();
			return;
		}
		if (envelope.type != remote::RDSUdpPacketType::DataUdpPacketType
			|| !m_hasServer || !m_hasClient)
			return;

		++m_dataPacketNumber;
		if (m_dropData.load() || (m_dropEvery != 0 && (m_dataPacketNumber % m_dropEvery) == 0U))
		{
			m_droppedDatagrams.fetch_add(1);
			return;
		}
		const SOCKADDR_IN *destination = nullptr;
		if (SameAddress(source, m_serverAddress))
			destination = &m_clientAddress;
		else if (SameAddress(source, m_clientAddress))
			destination = &m_serverAddress;
		if (destination != nullptr)
		{
			if (m_delayMilliseconds != 0)
			{
				if (m_delayedPackets.size() >= 512 || m_queuedBytes + packet.size() > 2U * 1024U * 1024U)
				{
					m_droppedDatagrams.fetch_add(1);
					return;
				}
				RDSPendingDatagram datagram;
				datagram.packet = packet;
				datagram.destination = *destination;
				datagram.due = std::chrono::steady_clock::now() + std::chrono::milliseconds(m_delayMilliseconds);
				m_queuedBytes += packet.size();
				m_delayedPackets.push_back(std::move(datagram));
				return;
			}
			sendto(
				m_socket,
				reinterpret_cast<const char *>(packet.data()),
				static_cast<int>(packet.size()),
				0,
				reinterpret_cast<const SOCKADDR *>(destination),
				sizeof(*destination));
		}
	}

	void sendReady()
	{
		sendReadyTo(m_serverOffer, m_serverAddress);
		sendReadyTo(m_clientOffer, m_clientAddress);
	}

	void sendReadyTo(
		const remote::RDSDataOffer &offer,
		const SOCKADDR_IN &destination)
	{
		std::vector<std::uint8_t> packet;
		if (remote::BuildDataReady(offer, 1, &packet)
			!= remote::RDSDataPlaneAuthResult::SuccessDataPlaneAuthResult)
			return;
		sendto(
			m_socket,
			reinterpret_cast<const char *>(packet.data()),
			static_cast<int>(packet.size()),
			0,
			reinterpret_cast<const SOCKADDR *>(&destination),
			sizeof(destination));
	}

	SOCKET m_socket;
	std::atomic<bool> m_stopRequested;
	std::atomic<bool> m_dropAll;
	std::atomic<bool> m_dropData;
	std::thread m_worker;
	remote::RDSDataOffer m_serverOffer;
	remote::RDSDataOffer m_clientOffer;
	SOCKADDR_IN m_serverAddress;
	SOCKADDR_IN m_clientAddress;
	bool m_hasServer;
	bool m_hasClient;
	std::uint64_t m_dataPacketNumber;
	unsigned int m_dropEvery;
	unsigned int m_delayMilliseconds;
	std::size_t m_queuedBytes;
	std::deque<RDSPendingDatagram> m_delayedPackets;
	std::atomic<std::uint64_t> m_droppedDatagrams;
};

remote::RDSDataOffer TestOffer(remote::RDSDataEndpointRole role)
{
	remote::RDSDataOffer offer;
	offer.generation = 0x0102030405060708ULL;
	offer.conversationId = 0x55667788U;
	offer.role = role;
	offer.expiresAtUnix = static_cast<std::int64_t>(std::time(nullptr)) + 60;
	offer.maximumDatagram = 1200;
	for (std::size_t index = 0; index < offer.routeId.size(); ++index)
		offer.routeId[index] = static_cast<std::uint8_t>(index + 1U);
	const std::uint8_t base = role == remote::RDSDataEndpointRole::ServerDataEndpointRole
		? 0x10U
		: 0x60U;
	for (std::size_t index = 0; index < offer.bindingKey.size(); ++index)
		offer.bindingKey[index] = static_cast<std::uint8_t>(base + index);
	return offer;
}

bool BuildTestKeys(
	const remote::RDSDataOffer &offer,
	remote::RDSAeadKeyMaterial *serverKeys,
	remote::RDSAeadKeyMaterial *clientKeys)
{
	if (serverKeys == nullptr || clientKeys == nullptr)
		return false;
	std::array<std::uint8_t, 32> sharedSecret{};
	std::array<std::uint8_t, 32> transcriptHash{};
	remote::RDSRelaySessionId sessionId{};
	for (std::size_t index = 0; index < sharedSecret.size(); ++index)
	{
		sharedSecret[index] = static_cast<std::uint8_t>(0x20U + index);
		transcriptHash[index] = static_cast<std::uint8_t>(0x80U + index);
	}
	for (std::size_t index = 0; index < sessionId.size(); ++index)
		sessionId[index] = static_cast<std::uint8_t>(0x40U + index);
	return remote::DeriveAeadKeyMaterial(
		sharedSecret.data(),
		sharedSecret.size(),
		transcriptHash.data(),
		transcriptHash.size(),
		sessionId,
		offer.routeId,
		offer.generation,
		offer.conversationId,
		remote::RDSDataEndpointRole::ServerDataEndpointRole,
		1,
		serverKeys) == remote::RDSAeadResult::SuccessAeadResult
		&& remote::DeriveAeadKeyMaterial(
			sharedSecret.data(),
			sharedSecret.size(),
			transcriptHash.data(),
			transcriptHash.size(),
			sessionId,
			offer.routeId,
			offer.generation,
			offer.conversationId,
			remote::RDSDataEndpointRole::ClientDataEndpointRole,
			1,
			clientKeys) == remote::RDSAeadResult::SuccessAeadResult;
}

bool WaitForActive(
	remote::RDSKcpUdpSession *first,
	remote::RDSKcpUdpSession *second)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (first->state() == remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState
			|| second->state()
				== remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState)
			return false;
		if (first->state() == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
			&& second->state()
				== remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return false;
}

bool ReceiveExact(
	remote::RDSKcpUdpSession *session,
	const std::vector<std::uint8_t> &expected)
{
	std::vector<std::uint8_t> received;
	std::array<std::uint8_t, 4096> buffer{};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (received.size() < expected.size()
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::size_t bytesRead = 0;
		const int result = session->read(
			buffer.data(),
			buffer.size(),
			&bytesRead,
			1000);
		if (result == WSAETIMEDOUT)
			continue;
		if (result != ERROR_SUCCESS)
			return false;
		received.insert(received.end(), buffer.begin(), buffer.begin() + bytesRead);
	}
	return received == expected;
}

bool TestRealUdpKcpStream(
	unsigned int delayMilliseconds,
	unsigned int dropEvery,
	const remote::RDSKcpUdpSessionConfiguration &clientConfiguration,
	bool printMetrics)
{
	remote::RDSDataOffer serverOffer =
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	remote::RDSDataOffer clientOffer =
		TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	RDSFakeKturn relay;
	relay.setNetwork(delayMilliseconds, dropEvery);
	if (relay.start(&serverOffer, &clientOffer) != ERROR_SUCCESS)
		return false;

	remote::RDSKcpUdpSession server;
	remote::RDSKcpUdpSession client(clientConfiguration);
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeys(serverOffer, &serverKeys, &clientKeys)
		|| server.start(serverOffer, std::move(serverKeys)) != ERROR_SUCCESS
		|| client.start(clientOffer, std::move(clientKeys)) != ERROR_SUCCESS
		|| !WaitForActive(&server, &client))
	{
		std::cerr << "Session errors: " << server.lastError()
			<< ", " << client.lastError() << "\n";
		return false;
	}

	std::vector<std::uint8_t> request(128U * 1024U);
	for (std::size_t index = 0; index < request.size(); ++index)
		request[index] = static_cast<std::uint8_t>((index * 17U) & 0xFFU);
	const auto started = std::chrono::steady_clock::now();
	if (server.write(request.data(), request.size()) != ERROR_SUCCESS)
		return false;
	const std::size_t readLimit = clientConfiguration.maximumPendingReadBytes;
	if (request.size() > readLimit)
	{
		// Stall the consumer to fill the queue at an unaligned byte boundary before draining it.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (client.pendingReadBytes() < readLimit && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		if (client.pendingReadBytes() != readLimit)
			return false;
	}
	if (!ReceiveExact(&client, request))
		return false;

	const std::vector<std::uint8_t> response = {
		'r', 'e', 'a', 'l', '-', 'u', 'd', 'p', '-', 'k', 'c', 'p'
	};
	if (client.write(response.data(), response.size()) != ERROR_SUCCESS
		|| !ReceiveExact(&server, response))
	{
		return false;
	}
	const remote::RDSKcpUdpSessionMetrics serverMetrics = server.metrics();
	const remote::RDSKcpUdpSessionMetrics clientMetrics = client.metrics();
	const bool success = serverMetrics.state == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		&& clientMetrics.state == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		&& serverMetrics.elapsedMilliseconds > 0 && clientMetrics.elapsedMilliseconds > 0
		&& serverMetrics.sentDatagrams > 0 && serverMetrics.receivedDatagrams > 0
		&& clientMetrics.sentDatagrams > 0 && clientMetrics.receivedDatagrams > 0
		&& serverMetrics.sentBytes > 0 && clientMetrics.receivedBytes > 0
		&& serverMetrics.kcp.acknowledgedSegments > 0
		&& serverMetrics.kcp.retransmissionTimeoutMilliseconds > 0;
	if (printMetrics)
	{
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - started).count();
		std::cout << delayMilliseconds << ',' << dropEvery << ',' << request.size() << ',' << elapsed << ','
			<< serverMetrics.kcp.smoothedRttMilliseconds << ',' << serverMetrics.kcp.retransmissionTimeoutMilliseconds
			<< ',' << serverMetrics.kcp.timeoutRetransmissions << ',' << relay.droppedDatagrams() << ','
			<< serverMetrics.sentDatagrams + clientMetrics.sentDatagrams << (success ? ",PASS" : ",FAIL") << std::endl;
	}
	return success;
}

bool TestBlockedBindingTimesOut()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	RDSFakeKturn relay;
	relay.setBlackhole(true);
	if (relay.start(&serverOffer, &clientOffer) != ERROR_SUCCESS)
		return false;
	remote::RDSKcpUdpSessionConfiguration configuration;
	configuration.bindingTimeoutMilliseconds = 350;
	remote::RDSKcpUdpSession server(configuration);
	if (server.start(serverOffer) != ERROR_SUCCESS)
		return false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (server.state() != remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	return server.lastError() == WSAETIMEDOUT;
}

bool TestLeaseRenewal()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	serverOffer.expiresAtUnix = static_cast<std::int64_t>(std::time(nullptr)) + 3;
	clientOffer.expiresAtUnix = serverOffer.expiresAtUnix;
	RDSFakeKturn relay;
	if (relay.start(&serverOffer, &clientOffer) != ERROR_SUCCESS)
		return false;
	remote::RDSKcpUdpSession server;
	remote::RDSKcpUdpSession client;
	if (server.start(serverOffer) != ERROR_SUCCESS || client.start(clientOffer) != ERROR_SUCCESS
		|| !WaitForActive(&server, &client))
	{
		return false;
	}
	std::vector<std::uint8_t> lease(serverOffer.routeId.begin(), serverOffer.routeId.end());
	const auto renewedExpiration = static_cast<std::uint64_t>(serverOffer.expiresAtUnix + 60);
	for (const auto field : {serverOffer.generation, renewedExpiration})
	{
		for (int shift = 56; shift >= 0; shift -= 8)
			lease.push_back(static_cast<std::uint8_t>(field >> shift));
	}
	for (const std::size_t offset : {0U, 16U, 24U})
	{
		auto corrupted = lease;
		corrupted[offset] ^= 0x80;
		if (server.renewLease(corrupted) == ERROR_SUCCESS)
			return false;
	}
	auto truncated = lease;
	truncated.pop_back();
	if (server.renewLease(truncated) == ERROR_SUCCESS || server.renewLease(lease) != ERROR_SUCCESS
		|| client.renewLease(lease) != ERROR_SUCCESS || server.renewLease(lease) != ERROR_SUCCESS)
	{
		return false;
	}
	while (static_cast<std::int64_t>(std::time(nullptr)) <= serverOffer.expiresAtUnix)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const std::vector<std::uint8_t> message = {4, 3, 2, 1};
	const bool survived = server.write(message.data(), message.size()) == ERROR_SUCCESS
		&& ReceiveExact(&client, message);
	server.stop();
	return survived && server.renewLease(lease) == ERROR_INVALID_STATE;
}

bool TestIdleAndAcknowledgementTimeout()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	RDSFakeKturn relay;
	if (relay.start(&serverOffer, &clientOffer) != ERROR_SUCCESS)
		return false;
	remote::RDSKcpUdpSessionConfiguration configuration;
	configuration.acknowledgementTimeoutMilliseconds = 300;
	configuration.keepaliveIntervalMilliseconds = 50;
	remote::RDSKcpUdpSession server(configuration);
	remote::RDSKcpUdpSession client(configuration);
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeys(serverOffer, &serverKeys, &clientKeys)
		|| server.start(serverOffer, std::move(serverKeys)) != ERROR_SUCCESS
		|| client.start(clientOffer, std::move(clientKeys)) != ERROR_SUCCESS
		|| !WaitForActive(&server, &client))
	{
		return false;
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	if (server.state() != remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		|| client.state() != remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		|| server.metrics().sentDatagrams < 3 || client.metrics().receivedDatagrams < 3)
	{
		return false;
	}
	relay.setBlackhole(false);
	const std::array<std::uint8_t, 8> message = {1, 2, 3, 4, 5, 6, 7, 8};
	if (server.write(message.data(), message.size()) != ERROR_SUCCESS)
		return false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (server.state() != remote::RDSKcpUdpSessionState::FailedKcpUdpSessionState
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const auto snapshot = server.metrics();
	return server.lastError() == WSAETIMEDOUT && snapshot.kcp.pendingSendSegments > 0
		&& snapshot.kcp.acknowledgedSegments == 0
		&& client.state() == remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState;
}

class RDSNoopStreamEvents final
	: public Microsoft::WRL::RuntimeClass<
		Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
		IRDPSRAPITransportStreamEvents>
{
public:
	void STDMETHODCALLTYPE OnWriteCompleted(IRDPSRAPITransportStreamBuffer *buffer) override
	{
		UNREFERENCED_PARAMETER(buffer);
	}
	void STDMETHODCALLTYPE OnReadCompleted(IRDPSRAPITransportStreamBuffer *buffer) override
	{
		UNREFERENCED_PARAMETER(buffer);
	}
	void STDMETHODCALLTYPE OnStreamClosed(HRESULT result) override
	{
		UNREFERENCED_PARAMETER(result);
	}
};

bool TestClockSkewLeaseAndExactOffsetStream()
{
	auto serverOffer = TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	auto clientOffer = TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
	const std::int64_t nowUnix = static_cast<std::int64_t>(std::time(nullptr));
	const std::int64_t nowSteadyMs = static_cast<std::int64_t>(
		std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	// Anchor both sides to HELLO_OK relay timestamps 2 hours ahead (server) and 2 hours behind (client)
	// relative to local wall clock, proving both start() and renewLease() ignore local wall-clock jumps.
	serverOffer.serverTimeBaseUnix = nowUnix + 7200;
	serverOffer.serverTimeBaseSteadyMs = nowSteadyMs;
	serverOffer.expiresAtUnix = serverOffer.serverTimeBaseUnix + 180;
	clientOffer.serverTimeBaseUnix = nowUnix - 7200;
	clientOffer.serverTimeBaseSteadyMs = nowSteadyMs;
	clientOffer.expiresAtUnix = clientOffer.serverTimeBaseUnix + 180;

	RDSFakeKturn relay;
	if (relay.start(&serverOffer, &clientOffer) != ERROR_SUCCESS)
		return false;

	remote::RDSKcpUdpSession server;
	remote::RDSKcpUdpSession client;
	remote::RDSAeadKeyMaterial serverKeys;
	remote::RDSAeadKeyMaterial clientKeys;
	if (!BuildTestKeys(serverOffer, &serverKeys, &clientKeys)
		|| server.start(serverOffer, std::move(serverKeys)) != ERROR_SUCCESS
		|| client.start(clientOffer, std::move(clientKeys)) != ERROR_SUCCESS
		|| !WaitForActive(&server, &client))
	{
		return false;
	}
	// clientOffer.expiresAtUnix is ~7020s behind local wall clock; monotonic anchor must keep it active
	// AND accept a renewal whose relay timestamp is still ~6960s behind local wall clock!
	std::this_thread::sleep_for(std::chrono::milliseconds(150));
	if (server.state() != remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		|| client.state() != remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState)
	{
		return false;
	}
	const auto buildLeasePayload = [](const remote::RDSDataOffer &offer, std::int64_t expiresAtUnix)
	{
		std::vector<std::uint8_t> payload(32, 0);
		std::copy(offer.routeId.begin(), offer.routeId.end(), payload.begin());
		const std::uint64_t exp = static_cast<std::uint64_t>(expiresAtUnix);
		for (std::size_t index = 0; index < 8; ++index)
		{
			payload[16U + index] = static_cast<std::uint8_t>((offer.generation >> ((7U - index) * 8U)) & 0xFFU);
			payload[24U + index] = static_cast<std::uint8_t>((exp >> ((7U - index) * 8U)) & 0xFFU);
		}
		return payload;
	};
	if (client.renewLease(buildLeasePayload(clientOffer, clientOffer.serverTimeBaseUnix + 240)) != ERROR_SUCCESS
		|| server.renewLease(buildLeasePayload(serverOffer, serverOffer.serverTimeBaseUnix + 240)) != ERROR_SUCCESS
		|| client.renewLease(buildLeasePayload(clientOffer, clientOffer.serverTimeBaseUnix - 10)) != ERROR_INVALID_DATA)
	{
		return false;
	}

	auto stream = Microsoft::WRL::Make<remote::RDSRdpTransportStream>(&server);
	auto events = Microsoft::WRL::Make<RDSNoopStreamEvents>();
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> buffer;
	if (!stream || !events || FAILED(stream->Open(events.Get()))
		|| FAILED(stream->AllocBuffer(256, buffer.GetAddressOf())) || !buffer)
	{
		return false;
	}
	BYTE *storage = nullptr;
	if (FAILED(buffer->get_Storage(&storage)) || storage == nullptr)
		return false;

	// Put a stale 16-byte TPKT frame at offset 32, and a real 16-byte TLS record at offset 0.
	std::fill(storage, storage + 256, static_cast<BYTE>(0xAA));
	const std::vector<std::uint8_t> staleTpkt = {
		0x03, 0x00, 0x00, 0x10, 0xDE, 0xAD, 0xBE, 0xEF,
		0xDE, 0xAD, 0xBE, 0xEF, 0xDE, 0xAD, 0xBE, 0xEF
	};
	std::copy(staleTpkt.begin(), staleTpkt.end(), storage + 32);
	const std::vector<std::uint8_t> tlsRecord = {
		0x17, 0x03, 0x03, 0x00, 0x0B, 'h', 'e', 'l', 'l', 'o', '-', 'r', 'd', 'p', '!', '1'
	};
	std::copy(tlsRecord.begin(), tlsRecord.end(), storage);

	// Case 1: Loopback-bridge exact offset flag must deliver offset 0 verbatim.
	if (FAILED(buffer->put_Flags(remote::RDS_TRANSPORT_BUFFER_FLAG_EXACT_OFFSET))
		|| FAILED(buffer->put_PayloadOffset(0))
		|| FAILED(buffer->put_PayloadSize(static_cast<long>(tlsRecord.size())))
		|| FAILED(stream->WriteBuffer(buffer.Get()))
		|| !ReceiveExact(&client, tlsRecord))
	{
		stream->shutdown();
		return false;
	}

	// Case 2: Without the flag, non-zero byte at offset 0 must NOT scan past offset 0 into stale TPKT at offset 32.
	if (FAILED(buffer->put_Flags(0))
		|| FAILED(buffer->put_PayloadOffset(0))
		|| FAILED(buffer->put_PayloadSize(static_cast<long>(tlsRecord.size())))
		|| FAILED(stream->WriteBuffer(buffer.Get()))
		|| !ReceiveExact(&client, tlsRecord))
	{
		stream->shutdown();
		return false;
	}

	// Case 3: Direct COM leading zero-filled header (4 zero bytes) before a TPKT frame still resolves cleanly.
	std::fill(storage, storage + 64, static_cast<BYTE>(0));
	std::copy(staleTpkt.begin(), staleTpkt.end(), storage + 4);
	if (FAILED(buffer->put_Flags(0))
		|| FAILED(buffer->put_PayloadOffset(0))
		|| FAILED(buffer->put_PayloadSize(static_cast<long>(staleTpkt.size())))
		|| FAILED(stream->WriteBuffer(buffer.Get()))
		|| !ReceiveExact(&client, staleTpkt))
	{
		stream->shutdown();
		return false;
	}

	// A single large RDP update must traverse KCP's bounded queue in order.
	std::vector<std::uint8_t> graphicsUpdate(384U * 1024U);
	for (std::size_t index = 0; index < graphicsUpdate.size(); ++index)
		graphicsUpdate[index] = static_cast<std::uint8_t>(index ^ (index >> 11) ^ (index >> 18));
	Microsoft::WRL::ComPtr<IRDPSRAPITransportStreamBuffer> graphicsBuffer;
	const auto graphicsSize = static_cast<long>(graphicsUpdate.size());
	BYTE *graphicsStorage = nullptr;
	if (FAILED(stream->AllocBuffer(graphicsSize, graphicsBuffer.GetAddressOf()))
		|| FAILED(graphicsBuffer->get_Storage(&graphicsStorage)) || graphicsStorage == nullptr)
	{
		return false;
	}
	std::copy(graphicsUpdate.begin(), graphicsUpdate.end(), graphicsStorage);
	if (FAILED(graphicsBuffer->put_Flags(remote::RDS_TRANSPORT_BUFFER_FLAG_EXACT_OFFSET))
		|| FAILED(graphicsBuffer->put_PayloadOffset(0))
		|| FAILED(graphicsBuffer->put_PayloadSize(graphicsSize))
		|| FAILED(stream->WriteBuffer(graphicsBuffer.Get()))
		|| !ReceiveExact(&client, graphicsUpdate))
	{
		stream->shutdown();
		return false;
	}

	stream->shutdown();
	return true;
}

} // namespace

int main(int argumentCount, char *arguments[])
{
	if (argumentCount == 2 && std::string(arguments[1]) == "--weak-network")
	{
		const remote::RDSKcpUdpSessionConfiguration configuration;
		std::cout << "one_way_delay_ms,drop_every,verified_bytes,elapsed_ms,rtt_ms,rto_ms,timeout_retransmissions,"
			"dropped_datagrams,sent_datagrams,result\n";
		const std::array<std::array<unsigned int, 2>, 8> cases = {{
			{0, 0}, {25, 0}, {50, 100}, {100, 20}, {150, 10}, {0, 100}, {0, 20}, {0, 10}
		}};
		for (const auto &testCase : cases)
		{
			for (int iteration = 0; iteration < 3; ++iteration)
			{
				if (!TestRealUdpKcpStream(testCase[0], testCase[1], configuration, true))
				{
					std::cerr << "Weak-network sample failed, delay=" << testCase[0]
						<< ", drop_every=" << testCase[1] << ", iteration=" << iteration << '\n';
					return 2;
				}
			}
		}
		return 0;
	}
	if (argumentCount != 1)
		return 3;
	remote::RDSKcpUdpSessionConfiguration constrainedClient;
	constrainedClient.maximumPendingReadBytes = 8191;
	if (!TestRealUdpKcpStream(0, 9, constrainedClient, false) || !TestBlockedBindingTimesOut()
		|| !TestIdleAndAcknowledgementTimeout() || !TestLeaseRenewal()
		|| !TestClockSkewLeaseAndExactOffsetStream())
	{
		std::cerr << "Real UDP/KCP session test failed.\n";
		return 1;
	}
	std::cout << "Real UDP/KCP session tests passed.\n";
	return 0;
}
