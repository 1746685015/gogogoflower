/*
 * File: task_protocol.h
 * Created by: Codex
 * Created on: 2026-10-31
 * Purpose: Define bounded payload codecs for authorized command and file tasks.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_TASK_PROTOCOL_H_
#define REMOTE_TASK_PROTOCOL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace remote
{
constexpr std::string_view TERMINAL_ONLY_READY_TAG = "RDS_TERM_ONLY_V1";
constexpr std::string_view RDP_DEGRADED_TERM_TAG = "RDS_RDP_DEGRADED_V1";
constexpr std::size_t TASK_SHA256_SIZE = 32;
constexpr std::size_t TASK_MAXIMUM_COMMAND_BYTES = 4096;
constexpr std::size_t TASK_MAXIMUM_TEXT_BYTES = 16U * 1024U;
constexpr std::size_t TASK_MAXIMUM_FILE_NAME_BYTES = 1024;
constexpr std::size_t TASK_MAXIMUM_FILE_FOLDER_BYTES = 4096;
constexpr std::size_t TASK_MAXIMUM_FILE_CHUNK_BYTES = 48U * 1024U;
constexpr std::uint32_t TASK_DEFAULT_COMMAND_TIMEOUT_SECONDS = 30;
constexpr std::uint32_t TASK_MAXIMUM_COMMAND_TIMEOUT_SECONDS = 300;
constexpr std::uint32_t TASK_DEFAULT_TERMINAL_TIMEOUT_SECONDS = 900;
constexpr std::uint32_t TASK_MAXIMUM_TERMINAL_TIMEOUT_SECONDS = 3600;
constexpr std::uint32_t TASK_DIAGNOSTIC_SYSTEM = 1U << 0U;
constexpr std::uint32_t TASK_DIAGNOSTIC_DISPLAYS = 1U << 1U;
constexpr std::uint32_t TASK_DIAGNOSTIC_APPLICATION = 1U << 2U;
constexpr std::uint32_t TASK_DIAGNOSTIC_ALL = TASK_DIAGNOSTIC_SYSTEM
	| TASK_DIAGNOSTIC_DISPLAYS | TASK_DIAGNOSTIC_APPLICATION;

using RDSSha256Digest = std::array<std::uint8_t, TASK_SHA256_SIZE>;

enum class RDSTaskDecodeResult
{
	SuccessTaskDecodeResult = 0,
	InvalidArgumentTaskDecodeResult,
	InvalidEncodingTaskDecodeResult,
	InvalidPayloadTaskDecodeResult,
	PayloadTooLargeTaskDecodeResult
};

enum class RDSCommandCompletionStatus : std::uint8_t
{
	CompletedCommandCompletionStatus = 0,
	TimedOutCommandCompletionStatus,
	CancelledCommandCompletionStatus,
	FailedCommandCompletionStatus
};

struct RDSCommandOffer
{
	RDSCommandOffer();

	std::uint32_t timeoutSeconds;
	std::wstring command;
};

struct RDSCommandResult
{
	RDSCommandResult();

	RDSCommandCompletionStatus status;
	std::int32_t exitCode;
};

enum class RDSFileOfferKind : std::uint8_t
{
	LegacyFileOfferKind = 0,
	ManagedFileOfferKind,
	FolderFileOfferKind
};

struct RDSFileOffer
{
	RDSFileOffer();

	std::wstring fileName;
	std::uint64_t fileSize;
	RDSSha256Digest sha256;
	RDSFileOfferKind kind;
	std::wstring scope;
	std::wstring folder;
};

struct RDSFileChunk
{
	RDSFileChunk();

	std::uint64_t offset;
	std::vector<std::uint8_t> data;
};

RDSTaskDecodeResult EncodeCommandOffer(
	const RDSCommandOffer &offer,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeCommandOffer(
	const std::vector<std::uint8_t> &payload,
	RDSCommandOffer *offer);
RDSTaskDecodeResult EncodeCommandResult(
	const RDSCommandResult &result,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeCommandResult(
	const std::vector<std::uint8_t> &payload,
	RDSCommandResult *result);
RDSTaskDecodeResult EncodeFileOffer(
	const RDSFileOffer &offer,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeFileOffer(
	const std::vector<std::uint8_t> &payload,
	RDSFileOffer *offer);
RDSTaskDecodeResult EncodeFileChunk(
	const RDSFileChunk &chunk,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeFileChunk(
	const std::vector<std::uint8_t> &payload,
	RDSFileChunk *chunk);
RDSTaskDecodeResult EncodeTaskOffset(
	std::uint64_t offset,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeTaskOffset(
	const std::vector<std::uint8_t> &payload,
	std::uint64_t *offset);
RDSTaskDecodeResult EncodeFileVerification(
	bool verified,
	const RDSSha256Digest &sha256,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeFileVerification(
	const std::vector<std::uint8_t> &payload,
	bool *verified,
	RDSSha256Digest *sha256);
RDSTaskDecodeResult EncodeTaskText(
	const std::wstring &text,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeTaskText(
	const std::vector<std::uint8_t> &payload,
	std::wstring *text);
RDSTaskDecodeResult EncodeDiagnosticRequest(
	std::uint32_t categories,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeDiagnosticRequest(
	const std::vector<std::uint8_t> &payload,
	std::uint32_t *categories);
RDSTaskDecodeResult EncodeTerminalOpen(
	std::uint32_t timeoutSeconds,
	std::vector<std::uint8_t> *payload);
RDSTaskDecodeResult DecodeTerminalOpen(
	const std::vector<std::uint8_t> &payload,
	std::uint32_t *timeoutSeconds);
}

#endif // REMOTE_TASK_PROTOCOL_H_
