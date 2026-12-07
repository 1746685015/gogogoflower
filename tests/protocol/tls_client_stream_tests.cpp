/*
 * File: tls_client_stream_tests.cpp
 * Purpose: Verify strict Relay TLS certificate fingerprint parsing.
 * SPDX-License-Identifier: MIT
 */

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <iostream>
#include <string>

#include "remote/relay_connection.h"
#include "remote/tls_client_stream.h"

namespace
{
int Fail(const std::string &message)
{
	std::cerr << "FAILED: " << message << '\n';
	return 1;
}
}

int wmain()
{
	remote::RDSTlsClientStream stream;
	remote::RDSTlsConnectionInfo connectionInfo;
	if (stream.getConnectionInfo(nullptr) != ERROR_INVALID_PARAMETER)
		return Fail("a null TLS connection-info output was accepted");
	if (stream.getConnectionInfo(&connectionInfo) != ERROR_INVALID_STATE)
		return Fail("TLS connection info was available before a handshake");

	remote::RDSTlsCertificateSha256 fingerprint = {};
	const std::wstring compact =
		L"000102030405060708090A0B0C0D0E0F"
		L"101112131415161718191A1B1C1D1E1F";
	if (!remote::ParseTlsCertificateSha256(compact, &fingerprint))
		return Fail("a valid compact fingerprint was rejected");
	for (std::size_t index = 0; index < fingerprint.size(); ++index)
	{
		if (fingerprint[index] != static_cast<std::uint8_t>(index))
			return Fail("a compact fingerprint was decoded incorrectly");
	}

	const std::wstring separated =
		L"00:01:02:03:04:05:06:07:08:09:0a:0b:0c:0d:0e:0f:"
		L"10:11:12:13:14:15:16:17:18:19:1a:1b:1c:1d:1e:1f";
	if (!remote::ParseTlsCertificateSha256(separated, &fingerprint))
		return Fail("a valid separated fingerprint was rejected");
	if (remote::ParseTlsCertificateSha256(L"0011", &fingerprint))
		return Fail("a short fingerprint was accepted");
	if (remote::ParseTlsCertificateSha256(
		L"GG0102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F",
		&fingerprint))
	{
		return Fail("a non-hexadecimal fingerprint was accepted");
	}
	if (remote::ParseTlsCertificateSha256(compact, nullptr))
		return Fail("a null output pointer was accepted");

	const int retryableErrors[] = {
		WSAECONNRESET,
		WSAECONNABORTED,
		WSAECONNREFUSED,
		WSAENETDOWN,
		WSAENETRESET,
		WSAENETUNREACH,
		WSAEHOSTUNREACH,
		WSAETIMEDOUT,
		WSATRY_AGAIN,
		WSAHOST_NOT_FOUND,
		WSANO_DATA,
		WSANO_RECOVERY,
		WSAEADDRNOTAVAIL,
		WSAEWOULDBLOCK,
		WSAENOBUFS,
		WSAENOTCONN,
		WSAESHUTDOWN,
	};
	for (const int code : retryableErrors)
	{
		if (!remote::IsRetryableRelayNetworkError(code))
			return Fail("retryable network error was rejected: " + std::to_string(code));
	}
	const int nonRetryableErrors[] = {
		ERROR_SUCCESS,
		ERROR_ACCESS_DENIED,
		WSAEINVAL,
		WSAEPROTONOSUPPORT,
	};
	for (const int code : nonRetryableErrors)
	{
		if (remote::IsRetryableRelayNetworkError(code))
			return Fail("non-retryable error was marked retryable: " + std::to_string(code));
	}

	std::cout << "TLS client stream tests passed.\n";
	return 0;
}
