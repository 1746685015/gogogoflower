/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Exercise two Win32 UDP/KCP sessions through a real local UDP Relay.
 */

#include "remote/kcp_udp_session.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "remote/data_plane_auth.h"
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
	void run()
	{
		while (!m_stopRequested.load())
		{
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
		if (m_dropData.load() || (m_dataPacketNumber % 9U) == 0U)
			return;
		const SOCKADDR_IN *destination = nullptr;
		if (SameAddress(source, m_serverAddress))
			destination = &m_clientAddress;
		else if (SameAddress(source, m_clientAddress))
			destination = &m_serverAddress;
		if (destination != nullptr)
		{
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
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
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

bool TestRealUdpKcpStream()
{
	remote::RDSDataOffer serverOffer =
		TestOffer(remote::RDSDataEndpointRole::ServerDataEndpointRole);
	remote::RDSDataOffer clientOffer =
		TestOffer(remote::RDSDataEndpointRole::ClientDataEndpointRole);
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
		std::cerr << "Session errors: " << server.lastError()
			<< ", " << client.lastError() << "\n";
		return false;
	}

	std::vector<std::uint8_t> request(128U * 1024U);
	for (std::size_t index = 0; index < request.size(); ++index)
		request[index] = static_cast<std::uint8_t>((index * 17U) & 0xFFU);
	if (server.write(request.data(), request.size()) != ERROR_SUCCESS
		|| !ReceiveExact(&client, request))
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
	return serverMetrics.state
			== remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		&& clientMetrics.state
			== remote::RDSKcpUdpSessionState::ActiveKcpUdpSessionState
		&& serverMetrics.elapsedMilliseconds > 0
		&& clientMetrics.elapsedMilliseconds > 0
		&& serverMetrics.sentDatagrams > 0
		&& serverMetrics.receivedDatagrams > 0
		&& clientMetrics.sentDatagrams > 0
		&& clientMetrics.receivedDatagrams > 0
		&& serverMetrics.sentBytes > 0
		&& clientMetrics.receivedBytes > 0
		&& serverMetrics.kcp.acknowledgedSegments > 0
		&& serverMetrics.kcp.retransmissionTimeoutMilliseconds > 0;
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

} // namespace

int main()
{
	if (!TestRealUdpKcpStream() || !TestBlockedBindingTimesOut()
		|| !TestIdleAndAcknowledgementTimeout() || !TestLeaseRenewal())
	{
		std::cerr << "Real UDP/KCP session test failed.\n";
		return 1;
	}
	std::cout << "Real UDP/KCP session tests passed.\n";
	return 0;
}
