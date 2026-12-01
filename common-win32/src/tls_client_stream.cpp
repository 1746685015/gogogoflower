/*
 * File: tls_client_stream.cpp
 * Purpose: Implement authenticated TLS 1.2-or-later Relay streams with Schannel.
 * SPDX-License-Identifier: MIT
 */

#include "remote/tls_client_stream.h"

#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif

#include <windows.h>
#include <bcrypt.h>
#include <schannel.h>
#include <security.h>
#include <wincrypt.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <limits>
#include <memory>
#include <vector>

namespace
{
constexpr std::size_t TLS_READ_BUFFER_SIZE = 16U * 1024U;
constexpr std::size_t TLS_MAXIMUM_BUFFERED_CIPHERTEXT = 1024U * 1024U;
constexpr auto TLS_HANDSHAKE_TIMEOUT = std::chrono::seconds(15);

struct RDSCertificateContextDeleter
{
	void operator()(CERT_CONTEXT *certificateContext) const
	{
		if (certificateContext != nullptr)
			CertFreeCertificateContext(certificateContext);
	}
};

int HexValue(wchar_t character)
{
	if (character >= L'0' && character <= L'9')
		return character - L'0';
	if (character >= L'a' && character <= L'f')
		return character - L'a' + 10;
	if (character >= L'A' && character <= L'F')
		return character - L'A' + 10;
	return -1;
}

bool ConstantTimeEqual(
	const remote::RDSTlsCertificateSha256 &left,
	const remote::RDSTlsCertificateSha256 &right)
{
	std::uint8_t difference = 0;
	for (std::size_t index = 0; index < left.size(); ++index)
		difference |= left[index] ^ right[index];
	return difference == 0;
}

int TlsFailureResult(SECURITY_STATUS status)
{
	switch (status)
	{
	case CRYPT_E_NO_REVOCATION_CHECK:
	case CRYPT_E_REVOCATION_OFFLINE:
	case CERT_E_REVOCATION_FAILURE:
		// Revocation server outages on restricted or transitioning networks are transient.
		return WSAETIMEDOUT;
	case SEC_E_UNTRUSTED_ROOT:
	case SEC_E_CERT_EXPIRED:
	case SEC_E_CERT_UNKNOWN:
	case SEC_E_WRONG_PRINCIPAL:
	case SEC_E_UNKNOWN_CREDENTIALS:
	case CRYPT_E_REVOKED:
	case CERT_E_EXPIRED:
	case CERT_E_UNTRUSTEDROOT:
	case CERT_E_CHAINING:
	case CERT_E_CN_NO_MATCH:
	case CERT_E_REVOKED:
	case CERT_E_WRONG_USAGE:
	case TRUST_E_EXPLICIT_DISTRUST:
		return ERROR_ACCESS_DENIED;
	default:
		// Only the socket operations report Winsock transport errors.
		return static_cast<int>(status);
	}
}

std::wstring TlsProtocolName(DWORD protocol)
{
#ifdef SP_PROT_TLS1_3_CLIENT
	if ((protocol & SP_PROT_TLS1_3_CLIENT) != 0)
		return L"TLS 1.3";
#endif
	if ((protocol & SP_PROT_TLS1_2_CLIENT) != 0)
		return L"TLS 1.2";
	return L"TLS (unknown version)";
}

int HashCertificate(
	const CERT_CONTEXT *certificateContext,
	remote::RDSTlsCertificateSha256 *certificateSha256)
{
	if (certificateContext == nullptr || certificateSha256 == nullptr)
		return ERROR_INVALID_PARAMETER;
	DWORD hashSize = static_cast<DWORD>(certificateSha256->size());
	if (!CryptHashCertificate2(
		BCRYPT_SHA256_ALGORITHM,
		0,
		nullptr,
		certificateContext->pbCertEncoded,
		certificateContext->cbCertEncoded,
		certificateSha256->data(),
		&hashSize)
		|| hashSize != certificateSha256->size())
	{
		return ERROR_INVALID_DATA;
	}
	return ERROR_SUCCESS;
}

bool SupportsServerAuthentication(const CERT_CONTEXT *certificateContext)
{
	DWORD usageSize = 0;
	if (!CertGetEnhancedKeyUsage(certificateContext, 0, nullptr, &usageSize))
	{
		return GetLastError() == CRYPT_E_NOT_FOUND;
	}

	std::vector<std::uint8_t> usageBuffer(usageSize);
	CERT_ENHKEY_USAGE *usage = reinterpret_cast<CERT_ENHKEY_USAGE *>(usageBuffer.data());
	if (!CertGetEnhancedKeyUsage(certificateContext, 0, usage, &usageSize))
		return false;
	if (usage->cUsageIdentifier == 0)
		return true;

	for (DWORD index = 0; index < usage->cUsageIdentifier; ++index)
	{
		const char *identifier = usage->rgpszUsageIdentifier[index];
		if (identifier != nullptr
			&& (std::strcmp(identifier, szOID_PKIX_KP_SERVER_AUTH) == 0
				|| std::strcmp(identifier, szOID_ANY_ENHANCED_KEY_USAGE) == 0))
		{
			return true;
		}
	}
	return false;
}

int SendSocketBytes(SOCKET socketValue, const std::uint8_t *data, std::size_t size)
{
	std::size_t totalSent = 0;
	while (totalSent < size)
	{
		const std::size_t remaining = size - totalSent;
		const int chunkSize = static_cast<int>((std::min<std::size_t>)(
			remaining,
			static_cast<std::size_t>((std::numeric_limits<int>::max)())));
		const int sent = send(
			socketValue,
			reinterpret_cast<const char *>(data + totalSent),
			chunkSize,
			0);
		if (sent == SOCKET_ERROR)
			return WSAGetLastError();
		if (sent == 0)
			return WSAECONNRESET;
		totalSent += static_cast<std::size_t>(sent);
	}
	return ERROR_SUCCESS;
}
}

namespace remote
{
RDSTlsClientOptions::RDSTlsClientOptions()
	: serverName()
	, trustMode(RDSTlsTrustMode::SystemTrustTlsTrustMode)
	, pinnedCertificateSha256()
{
}

RDSTlsConnectionInfo::RDSTlsConnectionInfo()
	: protocol()
	, certificateSha256()
{
}

bool ParseTlsCertificateSha256(
	const std::wstring &value,
	RDSTlsCertificateSha256 *certificateSha256)
{
	if (certificateSha256 == nullptr)
		return false;

	std::wstring compactValue;
	compactValue.reserve(value.size());
	for (wchar_t character : value)
	{
		if (character == L':' || character == L'-' || iswspace(character) != 0)
			continue;
		compactValue.push_back(character);
	}
	if (compactValue.size() != TLS_CERTIFICATE_SHA256_SIZE * 2U)
		return false;

	RDSTlsCertificateSha256 parsedValue = {};
	for (std::size_t index = 0; index < parsedValue.size(); ++index)
	{
		const int highValue = HexValue(compactValue[index * 2U]);
		const int lowValue = HexValue(compactValue[index * 2U + 1U]);
		if (highValue < 0 || lowValue < 0)
			return false;
		parsedValue[index] = static_cast<std::uint8_t>((highValue << 4) | lowValue);
	}
	*certificateSha256 = parsedValue;
	return true;
}

class RDSTlsClientStream::RDSTlsClientStreamData
{
public:
	RDSTlsClientStreamData();
	~RDSTlsClientStreamData();

	int start(SOCKET socketValue, const RDSTlsClientOptions &options);
	void reset();
	bool isInitialized() const;
	bool hasBufferedData() const;
	int getConnectionInfo(RDSTlsConnectionInfo *connectionInfo) const;
	int sendAll(const std::uint8_t *data, std::size_t size);
	int receiveAll(std::uint8_t *data, std::size_t size);

private:
	RDSTlsClientStreamData(const RDSTlsClientStreamData &) = delete;
	RDSTlsClientStreamData &operator=(const RDSTlsClientStreamData &) = delete;

	int acquireCredentials(const RDSTlsClientOptions &options);
	int performHandshake(const RDSTlsClientOptions &options);
	int validatePinnedCertificate(const RDSTlsClientOptions &options);
	int queryConnectionInfo();
	int sendHandshakeToken(const SecBuffer &outputBuffer);
	int receiveCiphertext();
	int decryptNextRecord();

	SOCKET m_socket;
	CredHandle m_credentials;
	CtxtHandle m_context;
	bool m_credentialsInitialized;
	bool m_contextInitialized;
	SecPkgContext_StreamSizes m_streamSizes;
	RDSTlsConnectionInfo m_connectionInfo;
	std::vector<std::uint8_t> m_ciphertext;
	std::vector<std::uint8_t> m_plaintext;
	std::size_t m_plaintextOffset;
};

RDSTlsClientStream::RDSTlsClientStreamData::RDSTlsClientStreamData()
	: m_socket(INVALID_SOCKET)
	, m_credentials()
	, m_context()
	, m_credentialsInitialized(false)
	, m_contextInitialized(false)
	, m_streamSizes()
	, m_connectionInfo()
	, m_ciphertext()
	, m_plaintext()
	, m_plaintextOffset(0)
{
	SecInvalidateHandle(&m_credentials);
	SecInvalidateHandle(&m_context);
}

RDSTlsClientStream::RDSTlsClientStreamData::~RDSTlsClientStreamData()
{
	reset();
}

int RDSTlsClientStream::RDSTlsClientStreamData::start(
	SOCKET socketValue,
	const RDSTlsClientOptions &options)
{
	reset();
	if (socketValue == INVALID_SOCKET || options.serverName.empty())
		return WSAEINVAL;

	m_socket = socketValue;
	int result = acquireCredentials(options);
	if (result == ERROR_SUCCESS)
		result = performHandshake(options);
	if (result == ERROR_SUCCESS)
	{
		const SECURITY_STATUS status = QueryContextAttributesW(
			&m_context,
			SECPKG_ATTR_STREAM_SIZES,
			&m_streamSizes);
		if (status != SEC_E_OK)
			result = TlsFailureResult(status);
		else if (m_streamSizes.cbMaximumMessage == 0)
			result = ERROR_INVALID_DATA;
	}
	if (result == ERROR_SUCCESS)
		result = queryConnectionInfo();
	if (result != ERROR_SUCCESS)
		reset();
	return result;
}

void RDSTlsClientStream::RDSTlsClientStreamData::reset()
{
	if (m_contextInitialized)
		DeleteSecurityContext(&m_context);
	if (m_credentialsInitialized)
		FreeCredentialsHandle(&m_credentials);

	m_socket = INVALID_SOCKET;
	SecInvalidateHandle(&m_credentials);
	SecInvalidateHandle(&m_context);
	m_credentialsInitialized = false;
	m_contextInitialized = false;
	m_streamSizes = {};
	m_connectionInfo = RDSTlsConnectionInfo();
	m_ciphertext.clear();
	m_plaintext.clear();
	m_plaintextOffset = 0;
}

bool RDSTlsClientStream::RDSTlsClientStreamData::isInitialized() const
{
	return m_contextInitialized;
}

bool RDSTlsClientStream::RDSTlsClientStreamData::hasBufferedData() const
{
	return m_plaintextOffset < m_plaintext.size() || !m_ciphertext.empty();
}

int RDSTlsClientStream::RDSTlsClientStreamData::getConnectionInfo(
	RDSTlsConnectionInfo *connectionInfo) const
{
	if (connectionInfo == nullptr)
		return ERROR_INVALID_PARAMETER;
	if (!m_contextInitialized || m_connectionInfo.protocol.empty())
		return ERROR_INVALID_STATE;
	*connectionInfo = m_connectionInfo;
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::acquireCredentials(
	const RDSTlsClientOptions &options)
{
	SCHANNEL_CRED credentials = {};
	credentials.dwVersion = SCHANNEL_CRED_VERSION;
	credentials.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
#ifdef SP_PROT_TLS1_3_CLIENT
	credentials.grbitEnabledProtocols |= SP_PROT_TLS1_3_CLIENT;
#endif
	credentials.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
	if (options.trustMode == RDSTlsTrustMode::PinnedCertificateTlsTrustMode)
		credentials.dwFlags |= SCH_CRED_MANUAL_CRED_VALIDATION;
	else
	{
		credentials.dwFlags |= SCH_CRED_AUTO_CRED_VALIDATION
			| SCH_CRED_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;
	}
	TimeStamp expiry = {};
	SECURITY_STATUS status = AcquireCredentialsHandleW(
		nullptr,
		const_cast<wchar_t *>(UNISP_NAME_W),
		SECPKG_CRED_OUTBOUND,
		nullptr,
		&credentials,
		nullptr,
		nullptr,
		&m_credentials,
		&expiry);
#ifdef SP_PROT_TLS1_3_CLIENT
	if (status != SEC_E_OK && (credentials.grbitEnabledProtocols & SP_PROT_TLS1_3_CLIENT) != 0)
	{
		// Older Windows builds reject SP_PROT_TLS1_3_CLIENT; retry cleanly with TLS 1.2.
		credentials.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
		status = AcquireCredentialsHandleW(
			nullptr,
			const_cast<wchar_t *>(UNISP_NAME_W),
			SECPKG_CRED_OUTBOUND,
			nullptr,
			&credentials,
			nullptr,
			nullptr,
			&m_credentials,
			&expiry);
	}
#endif
	if (status != SEC_E_OK)
		return TlsFailureResult(status);
	m_credentialsInitialized = true;
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::performHandshake(
	const RDSTlsClientOptions &options)
{
	DWORD requestFlags = ISC_REQ_SEQUENCE_DETECT
		| ISC_REQ_REPLAY_DETECT
		| ISC_REQ_CONFIDENTIALITY
		| ISC_REQ_EXTENDED_ERROR
		| ISC_REQ_ALLOCATE_MEMORY
		| ISC_REQ_STREAM;
	if (options.trustMode == RDSTlsTrustMode::PinnedCertificateTlsTrustMode)
		requestFlags |= ISC_REQ_MANUAL_CRED_VALIDATION;

	SecBuffer outputBuffer = {};
	outputBuffer.BufferType = SECBUFFER_TOKEN;
	SecBufferDesc outputDescriptor = {};
	outputDescriptor.ulVersion = SECBUFFER_VERSION;
	outputDescriptor.cBuffers = 1;
	outputDescriptor.pBuffers = &outputBuffer;
	DWORD contextAttributes = 0;
	TimeStamp expiry = {};
	SECURITY_STATUS status = InitializeSecurityContextW(
		&m_credentials,
		nullptr,
		const_cast<wchar_t *>(options.serverName.c_str()),
		requestFlags,
		0,
		SECURITY_NATIVE_DREP,
		nullptr,
		0,
		&m_context,
		&outputDescriptor,
		&contextAttributes,
		&expiry);
	if (SecIsValidHandle(&m_context))
		m_contextInitialized = true;
	int result = sendHandshakeToken(outputBuffer);
	if (outputBuffer.pvBuffer != nullptr)
		FreeContextBuffer(outputBuffer.pvBuffer);
	if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED)
		return TlsFailureResult(status);
	if (result != ERROR_SUCCESS)
		return result;

	const auto handshakeDeadline = std::chrono::steady_clock::now() + TLS_HANDSHAKE_TIMEOUT;
	while (status == SEC_I_CONTINUE_NEEDED || status == SEC_E_INCOMPLETE_MESSAGE)
	{
		if (std::chrono::steady_clock::now() >= handshakeDeadline)
			return WSAETIMEDOUT;
		if (status == SEC_E_INCOMPLETE_MESSAGE || m_ciphertext.empty())
		{
			result = receiveCiphertext();
			if (result != ERROR_SUCCESS)
				return result;
		}

		std::array<SecBuffer, 2> inputBuffers = {};
		inputBuffers[0].BufferType = SECBUFFER_TOKEN;
		inputBuffers[0].pvBuffer = m_ciphertext.data();
		inputBuffers[0].cbBuffer = static_cast<unsigned long>(m_ciphertext.size());
		inputBuffers[1].BufferType = SECBUFFER_EMPTY;
		SecBufferDesc inputDescriptor = {};
		inputDescriptor.ulVersion = SECBUFFER_VERSION;
		inputDescriptor.cBuffers = static_cast<unsigned long>(inputBuffers.size());
		inputDescriptor.pBuffers = inputBuffers.data();

		outputBuffer = {};
		outputBuffer.BufferType = SECBUFFER_TOKEN;
		outputDescriptor.pBuffers = &outputBuffer;
		status = InitializeSecurityContextW(
			&m_credentials,
			&m_context,
			const_cast<wchar_t *>(options.serverName.c_str()),
			requestFlags,
			0,
			SECURITY_NATIVE_DREP,
			&inputDescriptor,
			0,
			nullptr,
			&outputDescriptor,
			&contextAttributes,
			&expiry);

		result = sendHandshakeToken(outputBuffer);
		if (outputBuffer.pvBuffer != nullptr)
			FreeContextBuffer(outputBuffer.pvBuffer);
		if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED && status != SEC_E_INCOMPLETE_MESSAGE)
			return TlsFailureResult(status);
		if (result != ERROR_SUCCESS)
			return result;
		if (status == SEC_E_INCOMPLETE_MESSAGE)
			continue;

		if (inputBuffers[1].BufferType == SECBUFFER_EXTRA)
		{
			const std::size_t extraSize = inputBuffers[1].cbBuffer;
			std::vector<std::uint8_t> extra(
				m_ciphertext.end() - static_cast<std::ptrdiff_t>(extraSize),
				m_ciphertext.end());
			m_ciphertext.swap(extra);
		}
		else
		{
			m_ciphertext.clear();
		}
	}

	if (options.trustMode == RDSTlsTrustMode::PinnedCertificateTlsTrustMode)
		return validatePinnedCertificate(options);
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::validatePinnedCertificate(
	const RDSTlsClientOptions &options)
{
	CERT_CONTEXT *rawCertificateContext = nullptr;
	const SECURITY_STATUS status = QueryContextAttributesW(
		&m_context,
		SECPKG_ATTR_REMOTE_CERT_CONTEXT,
		&rawCertificateContext);
	if (status != SEC_E_OK || rawCertificateContext == nullptr)
		return ERROR_ACCESS_DENIED;
	std::unique_ptr<CERT_CONTEXT, RDSCertificateContextDeleter> certificateContext(
		rawCertificateContext);

	if (CertVerifyTimeValidity(nullptr, certificateContext->pCertInfo) != 0
		|| !SupportsServerAuthentication(certificateContext.get()))
	{
		return ERROR_ACCESS_DENIED;
	}

	RDSTlsCertificateSha256 actualSha256 = {};
	if (HashCertificate(certificateContext.get(), &actualSha256) != ERROR_SUCCESS
		|| !ConstantTimeEqual(actualSha256, options.pinnedCertificateSha256))
	{
		return ERROR_ACCESS_DENIED;
	}
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::queryConnectionInfo()
{
	SecPkgContext_ConnectionInfo connectionInfo = {};
	SECURITY_STATUS status = QueryContextAttributesW(
		&m_context,
		SECPKG_ATTR_CONNECTION_INFO,
		&connectionInfo);
	if (status != SEC_E_OK)
		return TlsFailureResult(status);

	CERT_CONTEXT *rawCertificateContext = nullptr;
	status = QueryContextAttributesW(
		&m_context,
		SECPKG_ATTR_REMOTE_CERT_CONTEXT,
		&rawCertificateContext);
	if (status != SEC_E_OK)
		return TlsFailureResult(status);
	if (rawCertificateContext == nullptr)
		return ERROR_ACCESS_DENIED;
	std::unique_ptr<CERT_CONTEXT, RDSCertificateContextDeleter> certificateContext(
		rawCertificateContext);

	RDSTlsConnectionInfo result;
	result.protocol = TlsProtocolName(connectionInfo.dwProtocol);
	const int hashResult = HashCertificate(
		certificateContext.get(),
		&result.certificateSha256);
	if (hashResult != ERROR_SUCCESS)
		return hashResult;
	m_connectionInfo = result;
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::sendHandshakeToken(
	const SecBuffer &outputBuffer)
{
	if (outputBuffer.pvBuffer == nullptr || outputBuffer.cbBuffer == 0)
		return ERROR_SUCCESS;
	return SendSocketBytes(
		m_socket,
		reinterpret_cast<const std::uint8_t *>(outputBuffer.pvBuffer),
		outputBuffer.cbBuffer);
}

int RDSTlsClientStream::RDSTlsClientStreamData::receiveCiphertext()
{
	if (m_ciphertext.size() >= TLS_MAXIMUM_BUFFERED_CIPHERTEXT)
		return WSAEMSGSIZE;

	std::array<std::uint8_t, TLS_READ_BUFFER_SIZE> readBuffer = {};
	const int received = recv(
		m_socket,
		reinterpret_cast<char *>(readBuffer.data()),
		static_cast<int>(readBuffer.size()),
		0);
	if (received == SOCKET_ERROR)
		return WSAGetLastError();
	if (received == 0)
		return WSAECONNRESET;
	m_ciphertext.insert(
		m_ciphertext.end(),
		readBuffer.begin(),
		readBuffer.begin() + received);
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::decryptNextRecord()
{
	while (m_plaintext.empty())
	{
		if (m_ciphertext.empty())
		{
			const int receiveResult = receiveCiphertext();
			if (receiveResult != ERROR_SUCCESS)
				return receiveResult;
		}

		std::array<SecBuffer, 4> buffers = {};
		buffers[0].BufferType = SECBUFFER_DATA;
		buffers[0].pvBuffer = m_ciphertext.data();
		buffers[0].cbBuffer = static_cast<unsigned long>(m_ciphertext.size());
		for (std::size_t index = 1; index < buffers.size(); ++index)
			buffers[index].BufferType = SECBUFFER_EMPTY;
		SecBufferDesc descriptor = {};
		descriptor.ulVersion = SECBUFFER_VERSION;
		descriptor.cBuffers = static_cast<unsigned long>(buffers.size());
		descriptor.pBuffers = buffers.data();

		const SECURITY_STATUS status = DecryptMessage(&m_context, &descriptor, 0, nullptr);
		if (status == SEC_E_INCOMPLETE_MESSAGE)
		{
			const int receiveResult = receiveCiphertext();
			if (receiveResult != ERROR_SUCCESS)
				return receiveResult;
			continue;
		}
		if (status == SEC_I_CONTEXT_EXPIRED)
			return WSAECONNRESET;
		if (status == SEC_I_RENEGOTIATE)
			return WSAEPROTONOSUPPORT;
		if (status != SEC_E_OK)
			return TlsFailureResult(status);

		std::vector<std::uint8_t> extra;
		for (const SecBuffer &buffer : buffers)
		{
			if (buffer.BufferType == SECBUFFER_DATA && buffer.cbBuffer > 0)
			{
				const std::uint8_t *plainData =
					reinterpret_cast<const std::uint8_t *>(buffer.pvBuffer);
				m_plaintext.assign(plainData, plainData + buffer.cbBuffer);
			}
			else if (buffer.BufferType == SECBUFFER_EXTRA && buffer.cbBuffer > 0)
			{
				extra.assign(
					m_ciphertext.end() - static_cast<std::ptrdiff_t>(buffer.cbBuffer),
					m_ciphertext.end());
			}
		}
		m_ciphertext.swap(extra);
		m_plaintextOffset = 0;
	}
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::sendAll(
	const std::uint8_t *data,
	std::size_t size)
{
	if (!m_contextInitialized || (data == nullptr && size > 0))
		return WSAEINVAL;

	std::size_t totalSent = 0;
	while (totalSent < size)
	{
		const std::size_t chunkSize = (std::min<std::size_t>)(
			size - totalSent,
			m_streamSizes.cbMaximumMessage);
		const std::size_t encryptedSize = m_streamSizes.cbHeader
			+ chunkSize
			+ m_streamSizes.cbTrailer;
		std::vector<std::uint8_t> encrypted(encryptedSize);
		std::memcpy(
			encrypted.data() + m_streamSizes.cbHeader,
			data + totalSent,
			chunkSize);

		std::array<SecBuffer, 4> buffers = {};
		buffers[0].BufferType = SECBUFFER_STREAM_HEADER;
		buffers[0].pvBuffer = encrypted.data();
		buffers[0].cbBuffer = m_streamSizes.cbHeader;
		buffers[1].BufferType = SECBUFFER_DATA;
		buffers[1].pvBuffer = encrypted.data() + m_streamSizes.cbHeader;
		buffers[1].cbBuffer = static_cast<unsigned long>(chunkSize);
		buffers[2].BufferType = SECBUFFER_STREAM_TRAILER;
		buffers[2].pvBuffer = encrypted.data() + m_streamSizes.cbHeader + chunkSize;
		buffers[2].cbBuffer = m_streamSizes.cbTrailer;
		buffers[3].BufferType = SECBUFFER_EMPTY;
		SecBufferDesc descriptor = {};
		descriptor.ulVersion = SECBUFFER_VERSION;
		descriptor.cBuffers = static_cast<unsigned long>(buffers.size());
		descriptor.pBuffers = buffers.data();

		const SECURITY_STATUS status = EncryptMessage(&m_context, 0, &descriptor, 0);
		if (status != SEC_E_OK)
			return TlsFailureResult(status);
		const std::size_t bytesToSend = buffers[0].cbBuffer
			+ buffers[1].cbBuffer
			+ buffers[2].cbBuffer;
		const int result = SendSocketBytes(m_socket, encrypted.data(), bytesToSend);
		if (result != ERROR_SUCCESS)
			return result;
		totalSent += chunkSize;
	}
	return ERROR_SUCCESS;
}

int RDSTlsClientStream::RDSTlsClientStreamData::receiveAll(
	std::uint8_t *data,
	std::size_t size)
{
	if (!m_contextInitialized || (data == nullptr && size > 0))
		return WSAEINVAL;

	std::size_t totalReceived = 0;
	while (totalReceived < size)
	{
		if (m_plaintextOffset >= m_plaintext.size())
		{
			m_plaintext.clear();
			m_plaintextOffset = 0;
			const int result = decryptNextRecord();
			if (result != ERROR_SUCCESS)
				return result;
		}

		const std::size_t available = m_plaintext.size() - m_plaintextOffset;
		const std::size_t copySize = (std::min<std::size_t>)(
			size - totalReceived,
			available);
		std::memcpy(data + totalReceived, m_plaintext.data() + m_plaintextOffset, copySize);
		m_plaintextOffset += copySize;
		totalReceived += copySize;
	}
	return ERROR_SUCCESS;
}

RDSTlsClientStream::RDSTlsClientStream()
	: m_data(std::make_unique<RDSTlsClientStreamData>())
{
}

RDSTlsClientStream::~RDSTlsClientStream() = default;

int RDSTlsClientStream::start(SOCKET socketValue, const RDSTlsClientOptions &options)
{
	return m_data->start(socketValue, options);
}

void RDSTlsClientStream::reset()
{
	m_data->reset();
}

bool RDSTlsClientStream::isInitialized() const
{
	return m_data->isInitialized();
}

bool RDSTlsClientStream::hasBufferedData() const
{
	return m_data->hasBufferedData();
}

int RDSTlsClientStream::getConnectionInfo(
	RDSTlsConnectionInfo *connectionInfo) const
{
	return m_data->getConnectionInfo(connectionInfo);
}

int RDSTlsClientStream::sendAll(const std::uint8_t *data, std::size_t size)
{
	return m_data->sendAll(data, size);
}

int RDSTlsClientStream::receiveAll(std::uint8_t *data, std::size_t size)
{
	return m_data->receiveAll(data, size);
}
}
