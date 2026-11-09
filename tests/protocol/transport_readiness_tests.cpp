/*
 * File: transport_readiness_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-09
 * Purpose: Verify readiness ordering, idempotency, and session/generation isolation.
 * SPDX-License-Identifier: MIT
 */

#include "remote/transport_readiness.h"

#include <iostream>
#include <vector>

namespace
{
remote::RDSDataOffer Offer(remote::RDSDataEndpointRole role)
{
	remote::RDSDataOffer offer;
	offer.role = role;
	offer.routeId.fill(0x42);
	offer.generation = 0x0102030405060708ULL;
	return offer;
}

bool TestBothOrdersAndDuplicates()
{
	remote::RDSRelaySessionId sessionId = {};
	sessionId.fill(0x17);
	remote::RDSTransportReadiness server;
	remote::RDSTransportReadiness client;
	if (!server.init(sessionId, Offer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 3)
		|| !client.init(sessionId, Offer(remote::RDSDataEndpointRole::ClientDataEndpointRole), 3))
	{
		return false;
	}
	std::vector<std::uint8_t> serverMessage;
	std::vector<std::uint8_t> clientMessage;
	if (!server.markLocalReady(&serverMessage) || server.isReady()
		|| !client.receivePeerReady(serverMessage) || client.isReady()
		|| !client.markLocalReady(&clientMessage) || !client.isReady()
		|| !server.receivePeerReady(clientMessage) || !server.isReady())
	{
		return false;
	}
	const std::vector<std::uint8_t> expectedServerMessage = serverMessage;
	return server.receivePeerReady(clientMessage) && server.isReady()
		&& !server.hasExpired(std::chrono::steady_clock::now() + std::chrono::hours(1))
		&& !server.markLocalReady(&serverMessage) && serverMessage == expectedServerMessage
		&& !server.init(sessionId, Offer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 3);
}

bool TestViewerStartupBarrier()
{
	remote::RDSRelaySessionId sessionId = {};
	sessionId.fill(0x17);
	remote::RDSTransportReadiness server;
	remote::RDSTransportReadiness client;
	if (!server.initTls(sessionId, remote::RDSDataEndpointRole::ServerDataEndpointRole)
		|| !client.initTls(sessionId, remote::RDSDataEndpointRole::ClientDataEndpointRole)
		|| !server.beginViewerStartup() || !client.beginViewerStartup())
	{
		return false;
	}
	std::vector<std::uint8_t> viewerReady;
	std::vector<std::uint8_t> streaming;
	if (server.markViewerReady(&viewerReady) || client.markStreaming(&streaming)
		|| server.markStreaming(&streaming) || client.beginViewerStartup()
		|| !client.markViewerReady(&viewerReady) || client.isStreaming()
		|| !server.hasExpired(std::chrono::steady_clock::now() + std::chrono::seconds(31)))
	{
		return false;
	}
	for (std::size_t index = 0; index < viewerReady.size(); ++index)
	{
		auto corrupted = viewerReady;
		corrupted[index] ^= 0x80;
		if (server.receiveViewerReady(corrupted))
			return false;
	}
	return !server.receivePeerReady(viewerReady) && !client.receiveStreaming(viewerReady)
		&& server.receiveViewerReady(viewerReady) && server.receiveViewerReady(viewerReady)
		&& server.markStreaming(&streaming) && server.isStreaming()
		&& client.receiveStreaming(streaming) && client.receiveStreaming(streaming) && client.isStreaming()
		&& !server.hasExpired(std::chrono::steady_clock::now() + std::chrono::hours(1));
}

bool TestRejectsStaleAndMalformedContext()
{
	remote::RDSRelaySessionId sessionId = {};
	sessionId.fill(0x17);
	remote::RDSTransportReadiness server;
	remote::RDSTransportReadiness client;
	if (!server.init(sessionId, Offer(remote::RDSDataEndpointRole::ServerDataEndpointRole), 3)
		|| !client.init(sessionId, Offer(remote::RDSDataEndpointRole::ClientDataEndpointRole), 3))
	{
		return false;
	}
	std::vector<std::uint8_t> message;
	if (!client.markLocalReady(&message))
		return false;
	if (server.hasExpired(std::chrono::steady_clock::now())
		|| !server.hasExpired(std::chrono::steady_clock::now() + std::chrono::seconds(16)))
	{
		return false;
	}
	// Every wire field, including reserved bytes, is required to match this connection.
	for (std::size_t index = 0; index < message.size(); ++index)
	{
		std::vector<std::uint8_t> corrupted = message;
		corrupted[index] ^= 0x80;
		if (server.receivePeerReady(corrupted) || server.isReady())
			return false;
	}
	for (std::size_t size = 0; size < message.size(); ++size)
	{
		const std::vector<std::uint8_t> truncated(message.begin(), message.begin() + size);
		if (server.receivePeerReady(truncated))
			return false;
	}
	std::vector<std::uint8_t> oversized = message;
	oversized.push_back(0);
	if (server.receivePeerReady(oversized))
		return false;
	remote::RDSTransportReadiness uninitialized;
	if (uninitialized.receivePeerReady(message) || uninitialized.markLocalReady(&oversized))
		return false;
	std::vector<std::uint8_t> localMessage;
	return server.markLocalReady(&localMessage) && !server.isReady()
		&& !server.receivePeerReady(localMessage)
		&& server.receivePeerReady(message) && server.isReady();
}
}

int main()
{
	if (!TestBothOrdersAndDuplicates() || !TestRejectsStaleAndMalformedContext() || !TestViewerStartupBarrier())
	{
		std::cerr << "Transport readiness tests failed.\n";
		return 1;
	}
	std::cout << "Transport readiness tests passed.\n";
	return 0;
}
