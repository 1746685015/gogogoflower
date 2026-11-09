/*
 * File: tls_client_stream.h
 * Purpose: Provide a fail-closed Schannel TLS client stream for Relay control traffic.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TLS_CLIENT_STREAM_H_
#define REMOTE_TLS_CLIENT_STREAM_H_

#include <winsock2.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace remote
{
constexpr std::size_t TLS_CERTIFICATE_SHA256_SIZE = 32U;
using RDSTlsCertificateSha256 = std::array<std::uint8_t, TLS_CERTIFICATE_SHA256_SIZE>;

enum class RDSTlsTrustMode
{
	SystemTrustTlsTrustMode,
	PinnedCertificateTlsTrustMode
};

struct RDSTlsClientOptions
{
	RDSTlsClientOptions();

	std::wstring serverName;
	RDSTlsTrustMode trustMode;
	RDSTlsCertificateSha256 pinnedCertificateSha256;
};

struct RDSTlsConnectionInfo
{
	RDSTlsConnectionInfo();

	std::wstring protocol;
	RDSTlsCertificateSha256 certificateSha256;
};

bool ParseTlsCertificateSha256(
	const std::wstring &value,
	RDSTlsCertificateSha256 *certificateSha256);

class RDSTlsClientStream final
{
public:
	RDSTlsClientStream();
	~RDSTlsClientStream();

	int start(SOCKET socketValue, const RDSTlsClientOptions &options);
	void reset();
	bool isInitialized() const;
	bool hasBufferedData() const;
	int getConnectionInfo(RDSTlsConnectionInfo *connectionInfo) const;
	int sendAll(const std::uint8_t *data, std::size_t size);
	int receiveAll(std::uint8_t *data, std::size_t size);

private:
	class RDSTlsClientStreamData;

	RDSTlsClientStream(const RDSTlsClientStream &) = delete;
	RDSTlsClientStream &operator=(const RDSTlsClientStream &) = delete;

	std::unique_ptr<RDSTlsClientStreamData> m_data;
};
}

#endif // REMOTE_TLS_CLIENT_STREAM_H_
