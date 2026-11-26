/*
 * File: task_protocol.cpp
 * Created by: Codex
 * Created on: 2026-10-31
 * Purpose: Encode and decode bounded task payloads.
 * SPDX-License-Identifier: MIT
 */

#include "remote/task_protocol.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace
{
constexpr std::size_t COMMAND_OFFER_HEADER_SIZE = 4;
constexpr std::size_t COMMAND_RESULT_SIZE = 5;
constexpr std::size_t FILE_OFFER_HEADER_SIZE = 2 + 8 + remote::TASK_SHA256_SIZE;
constexpr std::size_t FILE_CHUNK_HEADER_SIZE = 8;

void WriteUint16(std::uint16_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint32(std::uint32_t value, std::uint8_t *destination)
{
	destination[0] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
	destination[1] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
	destination[2] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
	destination[3] = static_cast<std::uint8_t>(value & 0xFFU);
}

void WriteUint64(std::uint64_t value, std::uint8_t *destination)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
	{
		const std::size_t shift = (sizeof(value) - index - 1U) * 8U;
		destination[index] = static_cast<std::uint8_t>((value >> shift) & 0xFFU);
	}
}

std::uint16_t ReadUint16(const std::uint8_t *source)
{
	return static_cast<std::uint16_t>(
		(static_cast<std::uint16_t>(source[0]) << 8U)
		| static_cast<std::uint16_t>(source[1]));
}

std::uint32_t ReadUint32(const std::uint8_t *source)
{
	return (static_cast<std::uint32_t>(source[0]) << 24U)
		| (static_cast<std::uint32_t>(source[1]) << 16U)
		| (static_cast<std::uint32_t>(source[2]) << 8U)
		| static_cast<std::uint32_t>(source[3]);
}

std::uint64_t ReadUint64(const std::uint8_t *source)
{
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < sizeof(value); ++index)
		value = (value << 8U) | static_cast<std::uint64_t>(source[index]);
	return value;
}

bool WideToUtf8(const std::wstring &value, std::vector<std::uint8_t> *utf8)
{
	if (utf8 == nullptr)
		return false;
	utf8->clear();
	if (value.empty())
		return true;
	if (value.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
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
	utf8->resize(static_cast<std::size_t>(requiredSize));
	return WideCharToMultiByte(
		CP_UTF8,
		WC_ERR_INVALID_CHARS,
		value.data(),
		static_cast<int>(value.size()),
		reinterpret_cast<char *>(utf8->data()),
		requiredSize,
		nullptr,
		nullptr) == requiredSize;
}

bool Utf8ToWide(
	const std::uint8_t *data,
	std::size_t size,
	std::wstring *value)
{
	if (value == nullptr || (data == nullptr && size != 0)
		|| size > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
		return false;
	value->clear();
	if (size == 0)
		return true;
	const int requiredSize = MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		reinterpret_cast<const char *>(data),
		static_cast<int>(size),
		nullptr,
		0);
	if (requiredSize <= 0)
		return false;
	value->resize(static_cast<std::size_t>(requiredSize));
	return MultiByteToWideChar(
		CP_UTF8,
		MB_ERR_INVALID_CHARS,
		reinterpret_cast<const char *>(data),
		static_cast<int>(size),
		value->data(),
		requiredSize) == requiredSize;
}
}

namespace remote
{
RDSCommandOffer::RDSCommandOffer()
	: timeoutSeconds(TASK_DEFAULT_COMMAND_TIMEOUT_SECONDS)
	, command()
{
}

RDSCommandResult::RDSCommandResult()
	: status(RDSCommandCompletionStatus::FailedCommandCompletionStatus)
	, exitCode(-1)
{
}

RDSFileOffer::RDSFileOffer()
	: fileName()
	, fileSize(0)
	, sha256()
	, kind(RDSFileOfferKind::LegacyFileOfferKind)
	, scope()
	, folder()
{
}

RDSFileChunk::RDSFileChunk()
	: offset(0)
	, data()
{
}

RDSTaskDecodeResult EncodeCommandOffer(
	const RDSCommandOffer &offer,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || offer.command.empty()
		|| offer.timeoutSeconds == 0
		|| offer.timeoutSeconds > TASK_MAXIMUM_COMMAND_TIMEOUT_SECONDS)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	std::vector<std::uint8_t> command;
	if (!WideToUtf8(offer.command, &command))
		return RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
	if (command.size() > TASK_MAXIMUM_COMMAND_BYTES)
		return RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult;
	payload->resize(COMMAND_OFFER_HEADER_SIZE + command.size());
	WriteUint32(offer.timeoutSeconds, payload->data());
	std::copy(command.begin(), command.end(), payload->begin() + COMMAND_OFFER_HEADER_SIZE);
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeCommandOffer(
	const std::vector<std::uint8_t> &payload,
	RDSCommandOffer *offer)
{
	if (offer == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() <= COMMAND_OFFER_HEADER_SIZE
		|| payload.size() - COMMAND_OFFER_HEADER_SIZE > TASK_MAXIMUM_COMMAND_BYTES)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	const std::uint32_t timeoutSeconds = ReadUint32(payload.data());
	if (timeoutSeconds == 0 || timeoutSeconds > TASK_MAXIMUM_COMMAND_TIMEOUT_SECONDS)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	std::wstring command;
	if (!Utf8ToWide(
		payload.data() + COMMAND_OFFER_HEADER_SIZE,
		payload.size() - COMMAND_OFFER_HEADER_SIZE,
		&command) || command.empty())
		return RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
	offer->timeoutSeconds = timeoutSeconds;
	offer->command = command;
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeCommandResult(
	const RDSCommandResult &result,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr
		|| result.status > RDSCommandCompletionStatus::FailedCommandCompletionStatus)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	payload->resize(COMMAND_RESULT_SIZE);
	(*payload)[0] = static_cast<std::uint8_t>(result.status);
	WriteUint32(static_cast<std::uint32_t>(result.exitCode), payload->data() + 1);
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeCommandResult(
	const std::vector<std::uint8_t> &payload,
	RDSCommandResult *result)
{
	if (result == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() != COMMAND_RESULT_SIZE
		|| payload[0] > static_cast<std::uint8_t>(
			RDSCommandCompletionStatus::FailedCommandCompletionStatus))
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	result->status = static_cast<RDSCommandCompletionStatus>(payload[0]);
	result->exitCode = static_cast<std::int32_t>(ReadUint32(payload.data() + 1));
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeFileOffer(
	const RDSFileOffer &offer,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || offer.fileName.empty())
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	std::vector<std::uint8_t> fileName;
	if (!WideToUtf8(offer.fileName, &fileName))
		return RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
	if (fileName.empty() || fileName.size() > TASK_MAXIMUM_FILE_NAME_BYTES)
		return RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult;
	const bool managed = offer.kind != RDSFileOfferKind::LegacyFileOfferKind;
	std::vector<std::uint8_t> folder;
	if (managed && (offer.kind > RDSFileOfferKind::FolderFileOfferKind || offer.scope.size() != 64
		|| offer.scope.find_first_not_of(L"0123456789abcdef") != std::wstring::npos
		|| !WideToUtf8(offer.folder, &folder) || folder.size() > TASK_MAXIMUM_FILE_FOLDER_BYTES))
	{
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	}
	payload->resize(FILE_OFFER_HEADER_SIZE + fileName.size());
	WriteUint16(static_cast<std::uint16_t>(fileName.size()), payload->data());
	WriteUint64(offer.fileSize, payload->data() + 2);
	std::copy(offer.sha256.begin(), offer.sha256.end(), payload->begin() + 10);
	std::copy(fileName.begin(), fileName.end(), payload->begin() + FILE_OFFER_HEADER_SIZE);
	if (managed)
	{
		payload->push_back(static_cast<std::uint8_t>(offer.kind));
		for (const wchar_t character : offer.scope)
			payload->push_back(static_cast<std::uint8_t>(character));
		payload->insert(payload->end(), folder.begin(), folder.end());
	}
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeFileOffer(
	const std::vector<std::uint8_t> &payload,
	RDSFileOffer *offer)
{
	if (offer == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() <= FILE_OFFER_HEADER_SIZE)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	const std::size_t nameSize = ReadUint16(payload.data());
	const std::size_t legacySize = FILE_OFFER_HEADER_SIZE + nameSize;
	if (nameSize == 0 || nameSize > TASK_MAXIMUM_FILE_NAME_BYTES
		|| payload.size() < legacySize)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	std::wstring fileName;
	if (!Utf8ToWide(
		payload.data() + FILE_OFFER_HEADER_SIZE,
		nameSize,
		&fileName) || fileName.empty())
		return RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
	RDSFileOffer decoded;
	decoded.fileName = std::move(fileName);
	decoded.fileSize = ReadUint64(payload.data() + 2);
	std::copy_n(payload.begin() + 10, TASK_SHA256_SIZE, decoded.sha256.begin());
	if (payload.size() != legacySize)
	{
		constexpr std::size_t EXTENSION_SIZE = 65;
		if (payload.size() < legacySize + EXTENSION_SIZE
			|| payload.size() > legacySize + EXTENSION_SIZE + TASK_MAXIMUM_FILE_FOLDER_BYTES)
			return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
		decoded.kind = static_cast<RDSFileOfferKind>(payload[legacySize]);
		const auto scope = payload.begin() + legacySize + 1;
		decoded.scope.assign(scope, scope + 64);
		if (decoded.kind < RDSFileOfferKind::ManagedFileOfferKind || decoded.kind > RDSFileOfferKind::FolderFileOfferKind
			|| decoded.scope.find_first_not_of(L"0123456789abcdef") != std::wstring::npos
			|| !Utf8ToWide(payload.data() + legacySize + EXTENSION_SIZE,
				payload.size() - legacySize - EXTENSION_SIZE, &decoded.folder))
		{
			return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
		}
	}
	*offer = std::move(decoded);
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeFileChunk(
	const RDSFileChunk &chunk,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || chunk.data.empty())
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (chunk.data.size() > TASK_MAXIMUM_FILE_CHUNK_BYTES)
		return RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult;
	payload->resize(FILE_CHUNK_HEADER_SIZE + chunk.data.size());
	WriteUint64(chunk.offset, payload->data());
	std::copy(chunk.data.begin(), chunk.data.end(), payload->begin() + FILE_CHUNK_HEADER_SIZE);
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeFileChunk(
	const std::vector<std::uint8_t> &payload,
	RDSFileChunk *chunk)
{
	if (chunk == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() <= FILE_CHUNK_HEADER_SIZE
		|| payload.size() - FILE_CHUNK_HEADER_SIZE > TASK_MAXIMUM_FILE_CHUNK_BYTES)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	chunk->offset = ReadUint64(payload.data());
	chunk->data.assign(payload.begin() + FILE_CHUNK_HEADER_SIZE, payload.end());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeTaskOffset(
	std::uint64_t offset,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	payload->resize(sizeof(offset));
	WriteUint64(offset, payload->data());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeTaskOffset(
	const std::vector<std::uint8_t> &payload,
	std::uint64_t *offset)
{
	if (offset == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() != sizeof(*offset))
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	*offset = ReadUint64(payload.data());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeFileVerification(
	bool verified,
	const RDSSha256Digest &sha256,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	payload->resize(1U + sha256.size());
	(*payload)[0] = verified ? 1U : 0U;
	std::copy(sha256.begin(), sha256.end(), payload->begin() + 1);
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeFileVerification(
	const std::vector<std::uint8_t> &payload,
	bool *verified,
	RDSSha256Digest *sha256)
{
	if (verified == nullptr || sha256 == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() != 1U + sha256->size() || payload[0] > 1U)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	*verified = payload[0] != 0;
	std::copy(payload.begin() + 1, payload.end(), sha256->begin());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeTaskText(
	const std::wstring &text,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (!WideToUtf8(text, payload))
		return RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
	if (payload->size() > TASK_MAXIMUM_TEXT_BYTES)
	{
		payload->clear();
		return RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult;
	}
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeTaskText(
	const std::vector<std::uint8_t> &payload,
	std::wstring *text)
{
	if (text == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() > TASK_MAXIMUM_TEXT_BYTES)
		return RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult;
	return Utf8ToWide(payload.data(), payload.size(), text)
		? RDSTaskDecodeResult::SuccessTaskDecodeResult
		: RDSTaskDecodeResult::InvalidEncodingTaskDecodeResult;
}

RDSTaskDecodeResult EncodeDiagnosticRequest(
	std::uint32_t categories,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || categories == 0
		|| (categories & ~TASK_DIAGNOSTIC_ALL) != 0)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	payload->resize(sizeof(categories));
	WriteUint32(categories, payload->data());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeDiagnosticRequest(
	const std::vector<std::uint8_t> &payload,
	std::uint32_t *categories)
{
	if (categories == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() != sizeof(*categories))
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	const std::uint32_t decoded = ReadUint32(payload.data());
	if (decoded == 0 || (decoded & ~TASK_DIAGNOSTIC_ALL) != 0)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	*categories = decoded;
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult EncodeTerminalOpen(
	std::uint32_t timeoutSeconds,
	std::vector<std::uint8_t> *payload)
{
	if (payload == nullptr || timeoutSeconds == 0
		|| timeoutSeconds > TASK_MAXIMUM_TERMINAL_TIMEOUT_SECONDS)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	payload->resize(sizeof(timeoutSeconds));
	WriteUint32(timeoutSeconds, payload->data());
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}

RDSTaskDecodeResult DecodeTerminalOpen(
	const std::vector<std::uint8_t> &payload,
	std::uint32_t *timeoutSeconds)
{
	if (timeoutSeconds == nullptr)
		return RDSTaskDecodeResult::InvalidArgumentTaskDecodeResult;
	if (payload.size() != sizeof(*timeoutSeconds))
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	const std::uint32_t decoded = ReadUint32(payload.data());
	if (decoded == 0 || decoded > TASK_MAXIMUM_TERMINAL_TIMEOUT_SECONDS)
		return RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
	*timeoutSeconds = decoded;
	return RDSTaskDecodeResult::SuccessTaskDecodeResult;
}
}
