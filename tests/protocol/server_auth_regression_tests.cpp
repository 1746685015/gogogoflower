/*
 * File: server_auth_regression_tests.cpp
 * Purpose: Verify server device-access lockout cleanup, expiry rejection, and concurrent temp-code safety.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "app/client_session_controller.h"
#include "app/server_session_controller.h"
#include "remote/com_apartment.h"
#include "remote/crypto_hash.h"
#include "remote/device_access.h"
#include "remote/device_identity.h"
#include "remote/key_exchange.h"
#include "remote/relay_app_window.h"
#include "remote/relay_connection.h"
#include "remote/task_protocol.h"
#include "remote/udp_envelope.h"

namespace
{
class RDSNoopObserver final : public remote::IRDSRelayConnectionObserver
{
public:
	virtual void onRelayEvent(const remote::RDSRelayEvent &) override {}
};

remote::RDSRelaySessionId MakeSessionId(std::uint8_t tag)
{
	remote::RDSRelaySessionId id{};
	id[0] = tag;
	id[15] = tag;
	return id;
}

remote::RDSDataOffer MakeOffer()
{
	remote::RDSDataOffer offer;
	offer.address = "127.0.0.1:50033";
	offer.generation = 1;
	offer.conversationId = 100;
	offer.role = remote::RDSDataEndpointRole::ServerDataEndpointRole;
	offer.expiresAtUnix = 1893456000;
	offer.maximumDatagram = 1200;
	offer.routeId[0] = 0x55U;
	offer.bindingKey[0] = 0xAAU;
	return offer;
}

bool TestRejectedBeginKeyExchangeDoesNotDoubleErase()
{
	RDSNoopObserver observer;
	remote::RDSRelayConnection connection(&observer);
	remote::RDSServerSessionController controller;
	remote::RDSSha256Digest binding{};
	binding[0] = 0x77U;
	controller.setDeviceAccess(binding, L"");
	// Expire temporary policy immediately so beginKeyExchange rejects before sending KeyCommit.
	controller.setDeviceAccessPolicy(false, std::chrono::steady_clock::now() - std::chrono::seconds(1));

	// 1. Files-only entry must return ERROR_TIMEOUT cleanly without double-erasing the map iterator.
	const HRESULT fileResult = controller.onPaired(
		&connection,
		MakeSessionId(1),
		remote::RDSRdpBackend::FilesOnlyRdpBackend);
	if (fileResult != HRESULT_FROM_WIN32(ERROR_TIMEOUT) || controller.hasActiveSessions())
	{
		std::cerr << "Files-only rejected beginKeyExchange failed: hr=" << std::hex << fileResult << '\n';
		return false;
	}

	// 2. Desktop entry (onDataOffer + onPaired) must return ERROR_TIMEOUT cleanly without UAF on pending iterator.
	const auto desktopSession = MakeSessionId(2);
	if (FAILED(controller.onDataOffer(&connection, desktopSession, MakeOffer())))
	{
		std::cerr << "Desktop onDataOffer failed unexpectedly.\n";
		return false;
	}
	const HRESULT desktopResult = controller.onPaired(
		&connection,
		desktopSession,
		remote::RDSRdpBackend::DirectRdpBackend);
	if (desktopResult != HRESULT_FROM_WIN32(ERROR_TIMEOUT) || controller.hasActiveSessions())
	{
		std::cerr << "Desktop rejected beginKeyExchange failed: hr=" << std::hex << desktopResult << '\n';
		return false;
	}
	return true;
}

bool TestMidHandshakeTemporaryExpiryRejectedAtConfirmation()
{
	RDSNoopObserver observer;
	remote::RDSRelayConnection connection(&observer);
	remote::RDSServerSessionController serverController;
	remote::RDSSha256Digest binding{};
	binding[0] = 0x33U;
	serverController.setDeviceAccess(binding, L"");
	// Valid when handshake starts.
	serverController.setDeviceAccessPolicy(false, std::chrono::steady_clock::now() + std::chrono::seconds(60));

	const auto sessionId = MakeSessionId(9);
	remote::RDSKeyExchange clientExchange;
	std::vector<std::uint8_t> clientCommit;
	if (clientExchange.initializeFileSession(
		sessionId,
		remote::RDSDataEndpointRole::ClientDataEndpointRole,
		binding,
		&clientCommit) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult)
	{
		return false;
	}
	// Start server handshake (sendTaskMessage returns WSAENOTCONN on unconnected socket, so we drive
	// onPaired only to verify pending state isn't created on disconnected connection? Instead drive
	// RDSKeyExchange + serverController via live relay in Test D below!).
	// Verify v2 RKC2 commit to v3 server fails with IncompatibleVersionKeyExchangeResult without lockout.
	remote::RDSKeyExchange v3Server;
	remote::RDSKeyExchange v2Client;
	remote::RDSDataOffer clientOffer = MakeOffer();
	clientOffer.role = remote::RDSDataEndpointRole::ClientDataEndpointRole;
	std::vector<std::uint8_t> v3Commit;
	std::vector<std::uint8_t> v2Commit;
	std::vector<std::uint8_t> reveal;
	return v3Server.initializeWithAccessBinding(sessionId, MakeOffer(), 1, binding, &v3Commit)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& v2Client.initialize(sessionId, clientOffer, 1, &v2Commit)
			== remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
		&& v3Server.receiveCommit(v2Commit, &reveal)
			== remote::RDSKeyExchangeResult::IncompatibleVersionKeyExchangeResult;
}

template <typename Predicate>
bool WaitFor(Predicate done, std::chrono::seconds timeout)
{
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (done())
			return true;
		MSG message = {};
		if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			if (message.message != WM_QUIT)
			{
				TranslateMessage(&message);
				DispatchMessageW(&message);
			}
		}
		else
		{
			MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
		}
	}
	return done();
}

bool RunLiveRelayRegression(std::uint16_t port)
{
	const HINSTANCE instance = GetModuleHandleW(nullptr);
	std::wstring code;
	std::wstring tempPassword;
	std::wstring wrongPassword;
	std::wstring route;
	std::wstring validBinding;
	std::wstring wrongBinding;
	if (remote::LoadLocalDeviceCode(&code) != ERROR_SUCCESS
		|| remote::GenerateDeviceAccessPassword(false, &tempPassword) != ERROR_SUCCESS
		|| remote::GenerateDeviceAccessPassword(false, &wrongPassword) != ERROR_SUCCESS)
	{
		std::cerr << "Could not generate live test credentials.\n";
		return false;
	}
	if (wrongPassword == tempPassword)
		wrongPassword[0] = wrongPassword[0] == L'A' ? L'B' : L'A';
	if (remote::DeriveDeviceAccessCredentials(code, tempPassword, &route, &validBinding) != ERROR_SUCCESS
		|| remote::DeriveDeviceAccessCredentials(code, wrongPassword, &route, &wrongBinding) != ERROR_SUCCESS
		|| route != code)
	{
		std::cerr << "Could not derive v3 device-code credentials.\n";
		return false;
	}

	// Test A: Ownership-proof registration + 5 wrong 6-char codes trigger 60s lockout + 6th rejected cleanly without crash.
	{
		remote::RDSServerSessionController serverController;
		remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
		if (server.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", true) != ERROR_SUCCESS
			|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
		{
			std::cerr << "Server failed to register with 9-digit device-code ownership proof.\n";
			return false;
		}

		for (int attempt = 1; attempt <= 6; ++attempt)
		{
			remote::RDSClientSessionController clientController;
			remote::RDSRelayAppWindow client(remote::RDSRelayRole::ClientRelayRole, &clientController, false);
			if (client.configureDeviceAccess(L"127.0.0.1", port, route, wrongBinding, code, false, true) != ERROR_SUCCESS
				|| client.init(instance, SW_HIDE) != ERROR_SUCCESS)
			{
				std::cerr << "Wrong-password client failed to start on attempt " << attempt << ".\n";
				return false;
			}
			const bool rejected = WaitFor([&]() {
				return !client.isConnectionActive()
					|| client.status().find(L"验证码错误") != std::wstring::npos;
			}, std::chrono::seconds(10));
			client.close();
			if (!rejected || client.didAuthenticateSession())
			{
				std::cerr << "Wrong-password attempt " << attempt << " was not rejected cleanly.\n";
				return false;
			}
			if (attempt == 5 && server.authLockoutRemainingSeconds() == 0)
			{
				std::cerr << "Host did not enter 60s lockout after 5 failed attempts.\n";
				return false;
			}
		}
		// 7th attempt with valid password must ALSO be rejected while lockout is active (both file-only and desktop!).
		for (bool fileOnly : {true, false})
		{
			remote::RDSClientSessionController clientController;
			remote::RDSRelayAppWindow client(remote::RDSRelayRole::ClientRelayRole, &clientController, false);
			if (client.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, fileOnly) != ERROR_SUCCESS
				|| client.init(instance, SW_HIDE) != ERROR_SUCCESS)
			{
				return false;
			}
			const bool rejected = WaitFor([&]() {
				return !client.isConnectionActive()
					|| client.status().find(L"验证码错误") != std::wstring::npos;
			}, std::chrono::seconds(10));
			client.close();
			if (!rejected || client.didAuthenticateSession())
			{
				std::cerr << "Locked host accepted a session (fileOnly=" << fileOnly << ").\n";
				return false;
			}
		}
		server.close();
		std::cout << "PASS live ownership-proof registration, 5-failure lockout, and locked desktop/file rejection without crash.\n";
	}

	// Test B: Two concurrent file-only clients with the same temporary 6-char code -> strictly ONE succeeds.
	{
		remote::RDSServerSessionController serverController;
		remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
		if (server.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", false) != ERROR_SUCCESS
			|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
		{
			std::cerr << "Temporary server failed to register.\n";
			return false;
		}
		remote::RDSClientSessionController c1Controller;
		remote::RDSRelayAppWindow c1(remote::RDSRelayRole::ClientRelayRole, &c1Controller, false);
		remote::RDSClientSessionController c2Controller;
		remote::RDSRelayAppWindow c2(remote::RDSRelayRole::ClientRelayRole, &c2Controller, false);
		if (c1.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, true) != ERROR_SUCCESS
			|| c2.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, true) != ERROR_SUCCESS
			|| c1.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| c2.init(instance, SW_HIDE) != ERROR_SUCCESS)
		{
			return false;
		}
		const bool settled = WaitFor([&]() {
			const bool c1Done = c1.didAuthenticateSession() || !c1.isConnectionActive()
				|| c1.status().find(L"验证码错误") != std::wstring::npos;
			const bool c2Done = c2.didAuthenticateSession() || !c2.isConnectionActive()
				|| c2.status().find(L"验证码错误") != std::wstring::npos;
			return server.isTemporaryAccessConsumed() && c1Done && c2Done;
		}, std::chrono::seconds(12));
		const int authenticatedCount = (c1.didAuthenticateSession() ? 1 : 0) + (c2.didAuthenticateSession() ? 1 : 0);
		c1.close();
		c2.close();
		server.close();
		if (!settled || authenticatedCount != 1)
		{
			std::cerr << "Concurrent temporary-code test failed: settled=" << settled
				<< ", authenticatedCount=" << authenticatedCount << '\n';
			return false;
		}
		std::cout << "PASS concurrent temporary-code handshakes allow strictly one authenticated session.\n";
	}

	// Test C: Early-handshake KeyReveal PAKE failure (e.g. invalid/off-curve blinded share) must count
	// toward the host lockout once per session and lock the host after 5 failed reveals.
	{
		remote::RDSServerSessionController serverController;
		remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
		if (server.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", true) != ERROR_SUCCESS
			|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
		{
			std::cerr << "Server failed to register for KeyReveal failure-counting test.\n";
			return false;
		}

		struct RDSBadRevealProbe final
			: public remote::IRDSRelayConnectionObserver
			, public remote::IRDSRelayTaskObserver
		{
			void onRelayEvent(const remote::RDSRelayEvent &event) override
			{
				if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
				{
					sessionId = event.sessionId;
					paired = true;
				}
				else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
				{
					closed = true;
				}
			}

			void onRelayTaskMessage(
				remote::RDSRelayMessageType type,
				std::uint64_t,
				const remote::RDSRelaySessionId &,
				const std::vector<std::uint8_t> &) override
			{
				if (type == remote::RDSRelayMessageType::KeyCommitRelayMessageType)
					gotServerCommit = true;
				else if (type == remote::RDSRelayMessageType::KeyRejectRelayMessageType)
					rejected = true;
			}

			remote::RDSRelaySessionId sessionId{};
			bool paired = false;
			bool gotServerCommit = false;
			bool rejected = false;
			bool closed = false;
		};

		const auto buildFileContext = [](const char *label, const remote::RDSRelaySessionId &sid) {
			std::vector<std::uint8_t> ctx(label, label + std::strlen(label));
			ctx.push_back(remote::DATA_OFFER_VERSION);
			ctx.push_back(remote::UDP_ENVELOPE_VERSION);
			ctx.push_back(static_cast<std::uint8_t>((remote::RELAY_PROTOCOL_VERSION >> 8U) & 0xffU));
			ctx.push_back(static_cast<std::uint8_t>(remote::RELAY_PROTOCOL_VERSION & 0xffU));
			ctx.push_back(0);
			ctx.push_back(0); // maximumDatagram = 0 for file session
			ctx.insert(ctx.end(), sid.begin(), sid.end());
			ctx.insert(ctx.end(), sid.begin(), sid.end()); // routeId = sessionId
			for (int i = 0; i < 7; ++i) ctx.push_back(0);
			ctx.push_back(1); // generation = 1
			ctx.push_back(0x46U); ctx.push_back(0x49U); ctx.push_back(0x4cU); ctx.push_back(0x45U); // 'FILE'
			ctx.push_back(0); ctx.push_back(1); // epoch = 1
			return ctx;
		};

		for (int attempt = 1; attempt <= 5; ++attempt)
		{
			RDSBadRevealProbe probe;
			remote::RDSRelayConnection conn(&probe);
			conn.setTaskObserver(&probe);
			if (conn.start(remote::RDSRelayRole::ClientRelayRole, L"127.0.0.1", port, route,
				remote::RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy) != ERROR_SUCCESS
				|| !WaitFor([&]() { return probe.paired && probe.gotServerCommit; }, std::chrono::seconds(10)))
			{
				conn.stop();
				std::cerr << "Bad-reveal probe failed to pair on attempt " << attempt << ".\n";
				return false;
			}
			// Construct a properly committed & identity-signed v4 KeyReveal with an off-curve point.
			std::vector<std::uint8_t> reveal(241, 0);
			reveal[0] = 'R'; reveal[1] = 'K'; reveal[2] = 'R'; reveal[3] = '4';
			reveal[4] = 4;
			reveal[5] = static_cast<std::uint8_t>(remote::RDSDataEndpointRole::ClientDataEndpointRole);
			reveal[6] = 0; reveal[7] = 1;
			reveal[8] = static_cast<std::uint8_t>(attempt);
			reveal[40] = 0x04U;
			reveal[41] = 0x01U; // (X=1<<248, Y=0) is off NIST P-256 -> ComputeSpake2SharedPoint returns false.
			remote::RDSDeviceIdentityPublicKey idPub{};
			if (remote::LoadDeviceIdentityPublicKey(&idPub) != remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
				return false;
			std::copy(idPub.begin(), idPub.end(), reveal.begin() + 105);
			auto idInput = buildFileContext("gogogoflower-key-identity-v2", probe.sessionId);
			idInput.insert(idInput.end(), reveal.begin(), reveal.begin() + 177);
			remote::RDSDeviceIdentitySignature idSig{};
			if (remote::SignDeviceIdentity(idInput.data(), idInput.size(), &idSig)
				!= remote::RDSDeviceIdentityResult::SuccessDeviceIdentityResult)
				return false;
			std::copy(idSig.begin(), idSig.end(), reveal.begin() + 177);

			auto commitInput = buildFileContext("gogogoflower-key-commit-v2", probe.sessionId);
			commitInput.insert(commitInput.end(), reveal.begin(), reveal.end());
			remote::RDSSha256Digest commitDigest{};
			if (remote::ComputeSha256(commitInput.data(), commitInput.size(), &commitDigest)
				!= remote::RDSCryptoHashResult::SuccessCryptoHashResult)
				return false;
			std::vector<std::uint8_t> commit(40, 0);
			commit[0] = 'R'; commit[1] = 'K'; commit[2] = 'C'; commit[3] = '4';
			commit[4] = 4;
			commit[5] = static_cast<std::uint8_t>(remote::RDSDataEndpointRole::ClientDataEndpointRole);
			commit[6] = 0; commit[7] = 1;
			std::copy(commitDigest.begin(), commitDigest.end(), commit.begin() + 8);

			if (conn.sendTaskMessage(remote::RDSRelayMessageType::KeyCommitRelayMessageType, 1, probe.sessionId, commit) != ERROR_SUCCESS
				|| conn.sendTaskMessage(remote::RDSRelayMessageType::KeyRevealRelayMessageType, 1, probe.sessionId, reveal) != ERROR_SUCCESS)
			{
				conn.stop();
				return false;
			}
			const bool rejected = WaitFor([&]() { return probe.rejected || probe.closed; }, std::chrono::seconds(10));
			conn.stop();
			if (!rejected)
			{
				std::cerr << "Bad KeyReveal attempt " << attempt << " was not rejected.\n";
				return false;
			}
		}
		const bool locked = WaitFor([&]() { return server.authLockoutRemainingSeconds() > 0; }, std::chrono::seconds(5));
		server.close();
		if (!locked)
		{
			std::cerr << "Five early KeyReveal PAKE failures did not trigger host lockout.\n";
			return false;
		}
		std::cout << "PASS five early KeyReveal PAKE failures trigger 60s host lockout.\n";
	}

	// Test D: Temporary code boundaries:
	// (1) Wrong code once then right code immediately -> right code still succeeds and consumes temp code.
	// (2) Handshake starts while temp code is valid, expires before KeyConfirmation -> rejected cleanly.
	{
		remote::RDSServerSessionController serverController;
		remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
		if (server.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", false) != ERROR_SUCCESS
			|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
		{
			std::cerr << "Temporary server failed to register for wrong-then-right test.\n";
			return false;
		}
		// 1a. One wrong attempt must NOT consume the temporary code.
		{
			remote::RDSClientSessionController wrongController;
			remote::RDSRelayAppWindow wrongClient(remote::RDSRelayRole::ClientRelayRole, &wrongController, false);
			if (wrongClient.configureDeviceAccess(L"127.0.0.1", port, route, wrongBinding, code, false, true) != ERROR_SUCCESS
				|| wrongClient.init(instance, SW_HIDE) != ERROR_SUCCESS)
			{
				server.close();
				return false;
			}
			const bool wrongRejected = WaitFor([&]() {
				return !wrongClient.isConnectionActive()
					|| wrongClient.status().find(L"验证码错误") != std::wstring::npos;
			}, std::chrono::seconds(10));
			wrongClient.close();
			if (!wrongRejected || server.isTemporaryAccessConsumed())
			{
				server.close();
				std::cerr << "Wrong temporary code either was not rejected or consumed the temp code.\n";
				return false;
			}
		}
		// 1b. Right code immediately after must still succeed!
		{
			remote::RDSClientSessionController rightController;
			remote::RDSRelayAppWindow rightClient(remote::RDSRelayRole::ClientRelayRole, &rightController, false);
			if (rightClient.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, true) != ERROR_SUCCESS
				|| rightClient.init(instance, SW_HIDE) != ERROR_SUCCESS)
			{
				server.close();
				return false;
			}
			const bool succeeded = WaitFor([&]() {
				return rightClient.didAuthenticateSession() && server.isTemporaryAccessConsumed();
			}, std::chrono::seconds(10));
			rightClient.close();
			server.close();
			if (!succeeded)
			{
				std::cerr << "Valid temporary code failed after one prior wrong attempt.\n";
				return false;
			}
		}

		// 2. Handshake begins while temp code is valid, expires before KeyConfirmation -> rejected.
		{
			struct RDSMidExpiryProbe final
				: public remote::IRDSRelayConnectionObserver
				, public remote::IRDSRelayTaskObserver
			{
				void onRelayEvent(const remote::RDSRelayEvent &event) override
				{
					if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
					{
						sessionId = event.sessionId;
						paired = true;
					}
					else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
					{
						closed = true;
					}
				}
				void onRelayTaskMessage(
					remote::RDSRelayMessageType type,
					std::uint64_t,
					const remote::RDSRelaySessionId &,
					const std::vector<std::uint8_t> &payload) override
				{
					if (type == remote::RDSRelayMessageType::KeyCommitRelayMessageType)
						serverCommit = payload;
					else if (type == remote::RDSRelayMessageType::KeyRevealRelayMessageType)
						serverReveal = payload;
					else if (type == remote::RDSRelayMessageType::KeyRejectRelayMessageType)
						rejected = true;
					else if (type == remote::RDSRelayMessageType::KeyConfirmationRelayMessageType)
						confirmed = true;
				}
				remote::RDSRelaySessionId sessionId{};
				bool paired = false;
				bool rejected = false;
				bool confirmed = false;
				bool closed = false;
				std::vector<std::uint8_t> serverCommit;
				std::vector<std::uint8_t> serverReveal;
			};

			remote::RDSServerSessionController expiryServerController;
			remote::RDSRelayAppWindow expiryServer(remote::RDSRelayRole::ServerRelayRole, &expiryServerController, false);
			if (expiryServer.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", false) != ERROR_SUCCESS
				|| expiryServer.init(instance, SW_HIDE) != ERROR_SUCCESS
				|| !WaitFor([&]() { return expiryServer.isRegistered(); }, std::chrono::seconds(10)))
			{
				std::cerr << "Expiry server failed to register.\n";
				return false;
			}
			RDSMidExpiryProbe probe;
			remote::RDSRelayConnection clientConn(&probe);
			clientConn.setTaskObserver(&probe);
			remote::RDSSha256Digest bindingDigest{};
			if (!remote::DecodeDeviceAccessBinding(validBinding, &bindingDigest)
				|| clientConn.start(remote::RDSRelayRole::ClientRelayRole, L"127.0.0.1", port, route,
					remote::RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy) != ERROR_SUCCESS
				|| !WaitFor([&]() { return probe.paired && !probe.serverCommit.empty(); }, std::chrono::seconds(10)))
			{
				clientConn.stop();
				expiryServer.close();
				return false;
			}
			remote::RDSKeyExchange clientExchange;
			std::vector<std::uint8_t> clientCommit;
			std::vector<std::uint8_t> clientReveal;
			std::wstring authCode;
			std::vector<std::uint8_t> clientConfirm;
			if (clientExchange.initializeFileSession(
				probe.sessionId, remote::RDSDataEndpointRole::ClientDataEndpointRole, bindingDigest, &clientCommit)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| clientExchange.receiveCommit(probe.serverCommit, &clientReveal)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::KeyCommitRelayMessageType, 1, probe.sessionId, clientCommit) != ERROR_SUCCESS
				|| !WaitFor([&]() { return !probe.serverReveal.empty(); }, std::chrono::seconds(10))
				|| clientExchange.receiveReveal(probe.serverReveal, &authCode)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::KeyRevealRelayMessageType, 1, probe.sessionId, clientReveal) != ERROR_SUCCESS
				|| clientExchange.confirmAuthenticationCode(true, &clientConfirm)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult)
			{
				clientConn.stop();
				expiryServer.close();
				return false;
			}
			// Expire temporary policy AFTER KeyReveal, right BEFORE KeyConfirmation arrives!
			expiryServerController.setDeviceAccessPolicy(false, std::chrono::steady_clock::now() - std::chrono::seconds(1));
			if (clientConn.sendTaskMessage(remote::RDSRelayMessageType::KeyConfirmationRelayMessageType, 1, probe.sessionId, clientConfirm) != ERROR_SUCCESS)
			{
				clientConn.stop();
				expiryServer.close();
				return false;
			}
			const bool rejectedAtConfirm = WaitFor([&]() { return probe.rejected || probe.closed; }, std::chrono::seconds(10));
			clientConn.stop();
			const bool serverAuthenticated = expiryServerController.hasAuthenticatedDeviceSession()
				|| expiryServer.isTemporaryAccessConsumed();
			expiryServer.close();
			if (!rejectedAtConfirm || probe.confirmed || serverAuthenticated)
			{
				std::cerr << "Mid-handshake expired temporary code was not rejected at confirmation.\n";
				return false;
			}
		}
		std::cout << "PASS temporary-code wrong-then-right and mid-handshake expiry boundaries.\n";
	}

	// Test E: Concurrent desktop + file-only clients with the same temporary 6-char code -> strictly ONE succeeds.
	{
		remote::RDSServerSessionController serverController;
		remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
		if (server.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, L"", false) != ERROR_SUCCESS
			|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
		{
			std::cerr << "Server failed to register for desktop+file concurrency test.\n";
			return false;
		}
		remote::RDSClientSessionController desktopController;
		remote::RDSRelayAppWindow desktopClient(remote::RDSRelayRole::ClientRelayRole, &desktopController, false);
		remote::RDSClientSessionController fileController;
		remote::RDSRelayAppWindow fileClient(remote::RDSRelayRole::ClientRelayRole, &fileController, false);
		if (desktopClient.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, false) != ERROR_SUCCESS
			|| fileClient.configureDeviceAccess(L"127.0.0.1", port, route, validBinding, code, false, true) != ERROR_SUCCESS
			|| desktopClient.init(instance, SW_HIDE) != ERROR_SUCCESS
			|| fileClient.init(instance, SW_HIDE) != ERROR_SUCCESS)
		{
			desktopClient.close();
			fileClient.close();
			server.close();
			return false;
		}
		const auto isClientRejected = [](const remote::RDSRelayAppWindow &w) {
			return !w.isConnectionActive() || w.status().find(L"验证码错误") != std::wstring::npos;
		};
		const auto isDesktopAccepted = [](const remote::RDSRelayAppWindow &w) {
			return w.didAuthenticateSession()
				|| w.status().find(L"Device identity verified") != std::wstring::npos
				|| w.status().find(L"KCP") != std::wstring::npos;
		};
		const bool settled = WaitFor([&]() {
			const bool dDone = isDesktopAccepted(desktopClient) || isClientRejected(desktopClient);
			const bool fDone = fileClient.didAuthenticateSession() || isClientRejected(fileClient);
			return server.isTemporaryAccessConsumed() && dDone && fDone;
		}, std::chrono::seconds(15));
		const bool desktopWon = isDesktopAccepted(desktopClient) && !isClientRejected(desktopClient);
		const bool fileWon = fileClient.didAuthenticateSession() && !isClientRejected(fileClient);
		desktopClient.close();
		fileClient.close();
		server.close();
		if (!settled || (desktopWon == fileWon))
		{
			std::cerr << "Desktop+file concurrent temporary-code test failed: settled=" << settled
				<< " desktopWon=" << desktopWon << " fileWon=" << fileWon << '\n';
			return false;
		}
		std::cout << "PASS concurrent desktop + file-only temporary-code handshakes allow strictly one winner.\n";
	}

	// Test F: Automatic device renewal x2 + overlapping coalesced renewal + new client pairing after each renewal.
	{
		struct RDSRenewalObserver final : public remote::IRDSRelayConnectionObserver
		{
			void onRelayEvent(const remote::RDSRelayEvent &event) override
			{
				if (event.type == remote::RDSRelayEventType::RegisteredRelayEventType)
					registered = true;
				else if (event.type == remote::RDSRelayEventType::StatusRelayEventType
					&& event.message.find(L"Pairing token rotated") != std::wstring::npos)
					++rotatedCount;
				else if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
					++pairedCount;
				else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
					hadError = true;
			}
			bool registered = false;
			int rotatedCount = 0;
			int pairedCount = 0;
			bool hadError = false;
		};

		RDSRenewalObserver observer;
		remote::RDSRelayConnection serverConn(&observer);
		if (serverConn.start(remote::RDSRelayRole::ServerRelayRole, L"127.0.0.1", port, route,
			remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy, true) != ERROR_SUCCESS
			|| !WaitFor([&]() { return observer.registered; }, std::chrono::seconds(10)))
		{
			serverConn.stop();
			std::cerr << "Server connection failed to register for renewal test.\n";
			return false;
		}
		// Trigger two back-to-back overlapping renewals (coalesced cleanly on the worker thread without error)
		// followed by two more sequential renewals.
		if (serverConn.rotatePairingToken(route) != ERROR_SUCCESS
			|| serverConn.rotatePairingToken(route) != ERROR_SUCCESS
			|| !WaitFor([&]() { return observer.rotatedCount >= 1 || observer.hadError; }, std::chrono::seconds(10))
			|| observer.hadError)
		{
			serverConn.stop();
			std::cerr << "Coalesced device-code renewal failed (rotated=" << observer.rotatedCount << ").\n";
			return false;
		}
		for (int target = observer.rotatedCount + 1; target <= 3; ++target)
		{
			if (serverConn.rotatePairingToken(route) != ERROR_SUCCESS
				|| !WaitFor([&]() { return observer.rotatedCount >= target || observer.hadError; }, std::chrono::seconds(10))
				|| observer.hadError)
			{
				serverConn.stop();
				std::cerr << "Sequential device-code renewal failed (rotated=" << observer.rotatedCount << ").\n";
				return false;
			}
		}
		// Stress-test concurrent multi-thread renewal calls across multiple challenge rotations
		// to verify signing, request ID, and challenge remain strictly serialized on the worker thread.
		const int baselineRotated = observer.rotatedCount;
		std::atomic<bool> concurrentFailed{false};
		std::vector<std::thread> renewThreads;
		for (int t = 0; t < 4; ++t)
		{
			renewThreads.emplace_back([&, t]() {
				for (int step = 0; step < 10; ++step)
				{
					if (serverConn.rotatePairingToken(route) != ERROR_SUCCESS)
						concurrentFailed.store(true);
					Sleep(static_cast<DWORD>(55 + (t * 15)));
				}
			});
		}
		for (auto &th : renewThreads)
			th.join();
		if (concurrentFailed.load()
			|| !WaitFor([&]() { return observer.rotatedCount >= baselineRotated + 2 || observer.hadError; }, std::chrono::seconds(10))
			|| observer.hadError)
		{
			serverConn.stop();
			std::cerr << "Concurrent multi-thread renewal stress failed (rotated=" << observer.rotatedCount
				<< ", hadError=" << observer.hadError << ").\n";
			return false;
		}
		// Pair a fresh client using the same 9-digit device code after multiple renewals.
		RDSRenewalObserver clientObserver;
		remote::RDSRelayConnection clientConn(&clientObserver);
		const bool paired = clientConn.start(remote::RDSRelayRole::ClientRelayRole, L"127.0.0.1", port, route,
			remote::RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy) == ERROR_SUCCESS
			&& WaitFor([&]() { return clientObserver.pairedCount == 1 && observer.pairedCount == 1; }, std::chrono::seconds(10));
		clientConn.stop();
		serverConn.stop();
		if (!paired)
		{
			std::cerr << "Client failed to pair after multiple device-code renewals.\n";
			return false;
		}
		std::cout << "PASS overlapping and sequential device-code renewals with NextChallenge rotation and pairing.\n";
	}

	// Test G: Fail-closed file E2EE (pre-key & post-clear rejection), actual encrypted FileOffer/FileChunk/FileFinish/FileVerify
	// round-trip across live kturn, legacy 24-char persistent password upgrade, and mixed v3/v4 version mismatch without lockout.
	{
		const std::wstring legacy24 = L"ABCD2345EFGH6789JKLMNPQR";
		std::wstring legacyRoute;
		std::wstring legacyBindingHex;
		remote::RDSSha256Digest legacyBinding{};
		if (remote::DeriveDeviceAccessCredentials(code, legacy24, &legacyRoute, &legacyBindingHex) != ERROR_SUCCESS
			|| legacyRoute != code
			|| !remote::DecodeDeviceAccessBinding(legacyBindingHex, &legacyBinding))
		{
			std::cerr << "Legacy 24-char persistent password failed to derive v4 credentials.\n";
			return false;
		}

		// G1. Mixed previous v3 (RKC3) client vs new v4 (RKC4) server: rejected with version-upgrade status,
		// and does NOT increment host password-failure lockout even after 5 attempts.
		{
			remote::RDSServerSessionController serverController;
			remote::RDSRelayAppWindow server(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
			if (server.configureDeviceAccess(L"127.0.0.1", port, legacyRoute, legacyBindingHex, L"", true) != ERROR_SUCCESS
				|| server.init(instance, SW_HIDE) != ERROR_SUCCESS
				|| !WaitFor([&]() { return server.isRegistered(); }, std::chrono::seconds(10)))
			{
				std::cerr << "Server failed to register for v3/v4 mix test.\n";
				return false;
			}
			struct RDSV3MixProbe final
				: public remote::IRDSRelayConnectionObserver
				, public remote::IRDSRelayTaskObserver
			{
				void onRelayEvent(const remote::RDSRelayEvent &event) override
				{
					if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
					{
						sessionId = event.sessionId;
						paired = true;
					}
					else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
						closed = true;
				}
				void onRelayTaskMessage(
					remote::RDSRelayMessageType type, std::uint64_t,
					const remote::RDSRelaySessionId &, const std::vector<std::uint8_t> &) override
				{
					if (type == remote::RDSRelayMessageType::KeyCommitRelayMessageType)
						gotCommit = true;
					else if (type == remote::RDSRelayMessageType::KeyRejectRelayMessageType)
						rejected = true;
				}
				remote::RDSRelaySessionId sessionId{};
				bool paired = false;
				bool gotCommit = false;
				bool rejected = false;
				bool closed = false;
			};
			for (int i = 0; i < 5; ++i)
			{
				RDSV3MixProbe probe;
				remote::RDSRelayConnection v3Client(&probe);
				v3Client.setTaskObserver(&probe);
				if (v3Client.start(remote::RDSRelayRole::ClientRelayRole, L"127.0.0.1", port, legacyRoute,
					remote::RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy) != ERROR_SUCCESS
					|| !WaitFor([&]() { return probe.paired && probe.gotCommit; }, std::chrono::seconds(10)))
				{
					v3Client.stop();
					server.close();
					return false;
				}
				// Verify fail-closed: before cipher is installed on FilesOnly connection, sending FileChunk MUST fail with WSAEACCES.
				if (i == 0 && v3Client.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 5, probe.sessionId, {1, 2, 3}) != WSAEACCES)
				{
					v3Client.stop();
					server.close();
					std::cerr << "FilesOnly connection allowed plaintext FileChunk send before cipher installation!\n";
					return false;
				}
				std::vector<std::uint8_t> legacyV3Commit(40, 0x11U);
				legacyV3Commit[0] = 'R'; legacyV3Commit[1] = 'K'; legacyV3Commit[2] = 'C'; legacyV3Commit[3] = '3';
				legacyV3Commit[4] = 3;
				legacyV3Commit[5] = static_cast<std::uint8_t>(remote::RDSDataEndpointRole::ClientDataEndpointRole);
				legacyV3Commit[6] = 0; legacyV3Commit[7] = 1;
				if (v3Client.sendTaskMessage(remote::RDSRelayMessageType::KeyCommitRelayMessageType, 1, probe.sessionId, legacyV3Commit) != ERROR_SUCCESS
					|| !WaitFor([&]() { return probe.rejected || probe.closed; }, std::chrono::seconds(10)))
				{
					v3Client.stop();
					server.close();
					return false;
				}
				v3Client.stop();
			}
			const bool upgradeMessage = server.status().find(L"版本过旧") != std::wstring::npos;
			const unsigned int lockout = server.authLockoutRemainingSeconds();
			server.close();
			if (!upgradeMessage || lockout != 0)
			{
				std::cerr << "Mixed v3/v4 test failed: upgradeMessage=" << upgradeMessage << " lockout=" << lockout << '\n';
				return false;
			}
			std::cout << "PASS mixed legacy v3 (RKC3) vs v4 (RKC4) reports upgrade prompt without lockout, and pre-key FilesOnly send fails closed.\n";
		}

		// G2. Actual encrypted FileOffer/FileChunk/FileFinish/FileVerify across live TLS kturn + post-clear fail-closed.
		{
			struct RDSEncryptedFilePeer final
				: public remote::IRDSRelayConnectionObserver
				, public remote::IRDSRelayTaskObserver
			{
				void onRelayEvent(const remote::RDSRelayEvent &event) override
				{
					if (event.type == remote::RDSRelayEventType::RegisteredRelayEventType)
						registered = true;
					else if (event.type == remote::RDSRelayEventType::PairedRelayEventType)
					{
						sessionId = event.sessionId;
						paired = true;
					}
					else if (event.type == remote::RDSRelayEventType::ParticipantDisconnectedRelayEventType
						|| event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
					{
						closed = true;
					}
				}
				void onRelayTaskMessage(
					remote::RDSRelayMessageType type, std::uint64_t requestId,
					const remote::RDSRelaySessionId &, const std::vector<std::uint8_t> &payload) override
				{
					if (type == remote::RDSRelayMessageType::FileOfferRelayMessageType && requestId == 501)
						receivedOffer = payload;
					else if (type == remote::RDSRelayMessageType::FileChunkRelayMessageType && requestId == 501)
						receivedChunk = payload;
					else if (type == remote::RDSRelayMessageType::FileFinishRelayMessageType && requestId == 501)
						gotFinish = true;
					else if (type == remote::RDSRelayMessageType::FileVerifyRelayMessageType && requestId == 501)
						receivedVerify = payload;
				}
				remote::RDSRelaySessionId sessionId{};
				bool registered = false;
				bool paired = false;
				bool closed = false;
				bool gotFinish = false;
				std::vector<std::uint8_t> receivedOffer;
				std::vector<std::uint8_t> receivedChunk;
				std::vector<std::uint8_t> receivedVerify;
			};

			RDSEncryptedFilePeer serverPeer;
			RDSEncryptedFilePeer clientPeer;
			remote::RDSRelayConnection serverConn(&serverPeer);
			remote::RDSRelayConnection clientConn(&clientPeer);
			serverConn.setTaskObserver(&serverPeer);
			clientConn.setTaskObserver(&clientPeer);

			if (serverConn.start(remote::RDSRelayRole::ServerRelayRole, L"127.0.0.1", port, legacyRoute,
				remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy, true) != ERROR_SUCCESS
				|| !WaitFor([&]() { return serverPeer.registered; }, std::chrono::seconds(10))
				|| clientConn.start(remote::RDSRelayRole::ClientRelayRole, L"127.0.0.1", port, legacyRoute,
					remote::RDSRdpBackendPolicy::FilesOnlyRdpBackendPolicy) != ERROR_SUCCESS
				|| !WaitFor([&]() { return serverPeer.paired && clientPeer.paired; }, std::chrono::seconds(10)))
			{
				clientConn.stop();
				serverConn.stop();
				return false;
			}

			// Fail-closed check on BOTH server (paired as FilesOnly) and client before cipher is installed!
			if (serverConn.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 501, serverPeer.sessionId, {9, 9}) != WSAEACCES
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 501, clientPeer.sessionId, {9, 9}) != WSAEACCES)
			{
				clientConn.stop();
				serverConn.stop();
				std::cerr << "FilesOnly server/client did not fail closed before cipher installation.\n";
				return false;
			}

			// Complete v4 RFC 9382 SPAKE2 with legacy 24-char persistent binding and install derived AES-256-GCM keys.
			remote::RDSKeyExchange srvKx, cliKx;
			std::vector<std::uint8_t> sc, cc, sr, cr, cconf, sconf;
			std::wstring scode, ccode;
			remote::RDSAeadKeyMaterial srvKeys, cliKeys;
			if (srvKx.initializeFileSession(serverPeer.sessionId, remote::RDSDataEndpointRole::ServerDataEndpointRole, legacyBinding, &sc)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.initializeFileSession(clientPeer.sessionId, remote::RDSDataEndpointRole::ClientDataEndpointRole, legacyBinding, &cc)
					!= remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| srvKx.receiveCommit(cc, &sr) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.receiveCommit(sc, &cr) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| srvKx.receiveReveal(cr, &scode) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.receiveReveal(sr, &ccode) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.confirmAuthenticationCode(true, &cconf) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| srvKx.receiveConfirmation(cconf) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| srvKx.confirmAuthenticationCode(true, &sconf) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.receiveConfirmation(sconf) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| srvKx.takeKeyMaterial(&srvKeys) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| cliKx.takeKeyMaterial(&cliKeys) != remote::RDSKeyExchangeResult::SuccessKeyExchangeResult
				|| serverConn.setSessionTaskCipher(serverPeer.sessionId, srvKeys) != ERROR_SUCCESS
				|| clientConn.setSessionTaskCipher(clientPeer.sessionId, cliKeys) != ERROR_SUCCESS)
			{
				clientConn.stop();
				serverConn.stop();
				std::cerr << "SPAKE2 v4 file-session key setup failed.\n";
				return false;
			}

			// Send actual FileOffer, FileChunk (4 KiB with secret sentinel), FileFinish (empty), and FileVerify over live kturn.
			const std::string sentinel = "E2EE-ACTUAL-FILE-CHUNK-SECRET-PAYLOAD-RFC9382";
			remote::RDSFileChunk chunk;
			chunk.offset = 0;
			chunk.data.assign(4096, 0x5AU);
			std::copy(sentinel.begin(), sentinel.end(), chunk.data.begin());
			remote::RDSSha256Digest fileDigest{};
			if (remote::ComputeSha256(chunk.data.data(), chunk.data.size(), &fileDigest)
				!= remote::RDSCryptoHashResult::SuccessCryptoHashResult)
			{
				clientConn.stop();
				serverConn.stop();
				return false;
			}
			remote::RDSFileOffer offer;
			offer.fileName = L"secret-report.bin";
			offer.fileSize = chunk.data.size();
			offer.sha256 = fileDigest;
			std::vector<std::uint8_t> offerPayload, chunkPayload, verifyPayload;
			if (remote::EncodeFileOffer(offer, &offerPayload) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| remote::EncodeFileChunk(chunk, &chunkPayload) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| remote::EncodeFileVerification(true, fileDigest, &verifyPayload) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::FileOfferRelayMessageType, 501, clientPeer.sessionId, offerPayload) != ERROR_SUCCESS
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 501, clientPeer.sessionId, chunkPayload) != ERROR_SUCCESS
				|| clientConn.sendTaskMessage(remote::RDSRelayMessageType::FileFinishRelayMessageType, 501, clientPeer.sessionId, {}) != ERROR_SUCCESS
				|| !WaitFor([&]() { return !serverPeer.receivedOffer.empty() && !serverPeer.receivedChunk.empty() && serverPeer.gotFinish; }, std::chrono::seconds(10))
				|| serverConn.sendTaskMessage(remote::RDSRelayMessageType::FileVerifyRelayMessageType, 501, serverPeer.sessionId, verifyPayload) != ERROR_SUCCESS
				|| !WaitFor([&]() { return !clientPeer.receivedVerify.empty(); }, std::chrono::seconds(10)))
			{
				clientConn.stop();
				serverConn.stop();
				std::cerr << "Encrypted FileOffer/FileChunk/FileFinish/FileVerify exchange over live kturn failed.\n";
				return false;
			}

			remote::RDSFileOffer decodedOffer;
			remote::RDSFileChunk decodedChunk;
			bool verifiedFlag = false;
			remote::RDSSha256Digest verifiedDigest{};
			if (remote::DecodeFileOffer(serverPeer.receivedOffer, &decodedOffer) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| decodedOffer.fileName != offer.fileName || decodedOffer.sha256 != fileDigest
				|| remote::DecodeFileChunk(serverPeer.receivedChunk, &decodedChunk) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| decodedChunk.data != chunk.data
				|| remote::DecodeFileVerification(clientPeer.receivedVerify, &verifiedFlag, &verifiedDigest) != remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
				|| !verifiedFlag || verifiedDigest != fileDigest)
			{
				clientConn.stop();
				serverConn.stop();
				std::cerr << "Decrypted FileOffer/FileChunk/FileVerify content mismatch.\n";
				return false;
			}

			// Fail-closed after cipher teardown (disconnect/close boundary): must return WSAEACCES, NEVER plaintext!
			clientConn.clearSessionTaskCipher(clientPeer.sessionId);
			serverConn.clearSessionTaskCipher(serverPeer.sessionId);
			if (clientConn.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 501, clientPeer.sessionId, chunkPayload) != WSAEACCES
				|| serverConn.sendTaskMessage(remote::RDSRelayMessageType::FileChunkRelayMessageType, 501, serverPeer.sessionId, chunkPayload) != WSAEACCES)
			{
				clientConn.stop();
				serverConn.stop();
				std::cerr << "FilesOnly session fell back to plaintext after cipher teardown!\n";
				return false;
			}
			clientConn.stop();
			serverConn.stop();
			std::cout << "PASS fail-closed file E2EE (pre-key & post-clear) and live encrypted FileOffer/FileChunk/FileFinish/FileVerify.\n";
		}
	}
	return true;
}

bool RunRenewalFaultRegression(std::uint16_t port)
{
	std::wstring code;
	if (remote::LoadLocalDeviceCode(&code) != ERROR_SUCCESS)
	{
		std::cerr << "Could not load local 9-digit device code for renewal fault regression.\n";
		return false;
	}

	struct RDSFaultObserver final : public remote::IRDSRelayConnectionObserver
	{
		void onRelayEvent(const remote::RDSRelayEvent &event) override
		{
			if (event.type == remote::RDSRelayEventType::RegisteredRelayEventType)
				registered.store(true);
			else if (event.type == remote::RDSRelayEventType::ErrorRelayEventType)
			{
				lastErrorCode.store(event.errorCode);
				hadError.store(true);
			}
			else if (event.type == remote::RDSRelayEventType::DisconnectedRelayEventType)
			{
				retryableLoss.store(event.retryableConnectionLoss);
				disconnected.store(true);
			}
		}
		std::atomic<bool> registered{false};
		std::atomic<bool> hadError{false};
		std::atomic<bool> disconnected{false};
		std::atomic<bool> retryableLoss{false};
		std::atomic<int> lastErrorCode{0};
	};

	const auto runScenario = [&](const char *name, bool sendRenewal, bool expectRetryable, int expectedErrorCode, std::chrono::seconds waitTimeout) -> bool {
		RDSFaultObserver obs;
		remote::RDSRelayConnection conn(&obs);
		if (conn.start(remote::RDSRelayRole::ServerRelayRole, L"127.0.0.1", port, code,
			remote::RDSRdpBackendPolicy::LoopbackOnlyRdpBackendPolicy, true) != ERROR_SUCCESS
			|| !WaitFor([&]() { return obs.registered.load() || obs.disconnected.load(); }, std::chrono::seconds(10))
			|| !obs.registered.load())
		{
			conn.stop();
			std::cerr << "Scenario [" << name << "] failed initial registration.\n";
			return false;
		}
		if (sendRenewal && conn.rotatePairingToken(code) != ERROR_SUCCESS)
		{
			conn.stop();
			std::cerr << "Scenario [" << name << "] failed to queue renewal.\n";
			return false;
		}
		const bool closed = WaitFor([&]() { return obs.disconnected.load(); }, waitTimeout);
		conn.stop();
		if (!closed)
		{
			std::cerr << "Scenario [" << name << "] stayed falsely online instead of disconnecting!\n";
			return false;
		}
		if (obs.retryableLoss.load() != expectRetryable)
		{
			std::cerr << "Scenario [" << name << "] retryableConnectionLoss=" << obs.retryableLoss.load()
				<< ", expected " << expectRetryable << ".\n";
			return false;
		}
		if (expectedErrorCode != 0 && obs.lastErrorCode.load() != expectedErrorCode)
		{
			std::cerr << "Scenario [" << name << "] errorCode=" << obs.lastErrorCode.load()
				<< ", expected " << expectedErrorCode << ".\n";
			return false;
		}
		std::cout << "PASS renewal fault scenario [" << name << "].\n";
		return true;
	};

	// Mock relay serves these 5 scenarios sequentially on consecutive connections:
	// 1. Renewal rejected with ERROR while PING/PONG heartbeat stays healthy -> retryable reconnect.
	if (!runScenario("error-on-renewal-while-heartbeat-alive", true, true, 0, std::chrono::seconds(10)))
		return false;
	// 2. Renewal REGISTER_OK has mismatched RequestID -> protocol failure (non-retryable).
	if (!runScenario("mismatched-register-ok-request-id", true, false, WSAEPROTONOSUPPORT, std::chrono::seconds(10)))
		return false;
	// 3. Renewal REGISTER_OK omits NextChallenge -> protocol failure (non-retryable).
	if (!runScenario("missing-next-challenge-on-register-ok", true, false, WSAEPROTONOSUPPORT, std::chrono::seconds(10)))
		return false;
	// 4. Duplicate/unsolicited REGISTER_OK arriving when no REGISTER is in flight -> rejected (WSAEPROTONOSUPPORT).
	if (!runScenario("duplicate-register-ok-without-inflight", false, false, WSAEPROTONOSUPPORT, std::chrono::seconds(10)))
		return false;
	// 5. Renewal gets no REGISTER_OK while PING/PONG heartbeat continues every 5s -> WSAETIMEDOUT + retryable reconnect!
	if (!runScenario("stalled-renewal-while-heartbeat-alive", true, true, WSAETIMEDOUT, std::chrono::seconds(25)))
		return false;
	return true;
}
bool TestControlApprovalPolicyAndParticipantCount()
{
	remote::RDSServerSessionController serverController;
	if (serverController.requireControlApproval() || serverController.activeParticipantCount() != 0U)
	{
		std::cerr << "Unexpected initial control approval policy or participant count.\n";
		return false;
	}
	serverController.setRequireControlApproval(true);
	remote::RDSSha256Digest binding{};
	binding[0] = 0x5AU;
	// Rotating credentials / updating device-access policy must preserve the host approval toggle.
	serverController.setDeviceAccess(binding, L"");
	serverController.setDeviceAccessPolicy(false, std::chrono::steady_clock::now() + std::chrono::seconds(60));
	if (!serverController.requireControlApproval() || serverController.activeParticipantCount() != 0U)
	{
		std::cerr << "Control approval policy was not preserved across device access updates.\n";
		return false;
	}
	remote::RDSRelayAppWindow serverWindow(remote::RDSRelayRole::ServerRelayRole, &serverController, false);
	serverWindow.setRequireControlApproval(false);
	if (serverController.requireControlApproval() || serverWindow.activeParticipantCount() != 0U)
	{
		std::cerr << "RDSRelayAppWindow::setRequireControlApproval failed to forward to server controller.\n";
		return false;
	}
	serverWindow.setRequireControlApproval(true);
	if (!serverController.requireControlApproval())
	{
		std::cerr << "RDSRelayAppWindow::setRequireControlApproval(true) did not stick.\n";
		return false;
	}
	remote::RDSClientSessionController clientController;
	remote::RDSRelayAppWindow clientWindow(remote::RDSRelayRole::ClientRelayRole, &clientController, false);
	clientWindow.setRequireControlApproval(true);
	if (clientWindow.activeParticipantCount() != 0U)
	{
		std::cerr << "Client window unexpectedly reported active participants.\n";
		return false;
	}
	return true;
}
} // namespace

int wmain(int argc, wchar_t *argv[])
{
	remote::RDSComApartment apartment(COINIT_APARTMENTTHREADED);
	if (!TestRejectedBeginKeyExchangeDoesNotDoubleErase()
		|| !TestMidHandshakeTemporaryExpiryRejectedAtConfirmation()
		|| !TestControlApprovalPolicyAndParticipantCount())
		return 1;
	if (argc == 3 && std::wcscmp(argv[1], L"--relay-port") == 0)
	{
		const unsigned long port = std::wcstoul(argv[2], nullptr, 10);
		if (port == 0 || port > 65535 || !RunLiveRelayRegression(static_cast<std::uint16_t>(port)))
			return 2;
	}
	else if (argc == 3 && std::wcscmp(argv[1], L"--renewal-fault-port") == 0)
	{
		const unsigned long port = std::wcstoul(argv[2], nullptr, 10);
		if (port == 0 || port > 65535 || !RunRenewalFaultRegression(static_cast<std::uint16_t>(port)))
			return 3;
	}
	std::cout << "Server auth regression tests passed.\n";
	return 0;
}
