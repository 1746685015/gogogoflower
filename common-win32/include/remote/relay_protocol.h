/*
 * File: relay_protocol.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Define the cross-language Relay protocol representation.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RELAY_PROTOCOL_H_
#define REMOTE_RELAY_PROTOCOL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace remote
{
constexpr std::size_t RELAY_HEADER_SIZE = 36;
constexpr std::uint16_t RELAY_PROTOCOL_VERSION = 1;
constexpr std::uint32_t RELAY_DEFAULT_MAXIMUM_PAYLOAD = 64U * 1024U;
using RDSRelaySessionId = std::array<std::uint8_t, 16>;

enum class RDSRelayMessageType : std::uint16_t
{
	RegisterRelayMessageType = 1,
	RegisterOkRelayMessageType,
	ConnectRelayMessageType,
	PairOkRelayMessageType,
	PairFailedRelayMessageType,
	PingRelayMessageType,
	PongRelayMessageType,
	TunnelDataRelayMessageType,
	CloseRelayMessageType,
	ErrorRelayMessageType,
	InvitationRelayMessageType,
	ControlRequestRelayMessageType,
	ControlGrantedRelayMessageType,
	ControlDeniedRelayMessageType,
	ControlReleaseRelayMessageType,
	ControlRevokedRelayMessageType,
	CommandOfferRelayMessageType,
	CommandAcceptRelayMessageType,
	CommandRejectRelayMessageType,
	CommandCancelRelayMessageType,
	CommandOutputRelayMessageType,
	CommandResultRelayMessageType,
	FileOfferRelayMessageType,
	FileAcceptRelayMessageType,
	FileChunkRelayMessageType,
	FileAckRelayMessageType,
	FileFinishRelayMessageType,
	FileVerifyRelayMessageType,
	FileCancelRelayMessageType,
	TaskErrorRelayMessageType,
	DiagnosticRequestRelayMessageType,
	DiagnosticResultRelayMessageType,
	TerminalOpenRelayMessageType,
	TerminalAcceptRelayMessageType,
	TerminalRejectRelayMessageType,
	TerminalInputRelayMessageType,
	TerminalOutputRelayMessageType,
	TerminalCloseRelayMessageType,
	TerminalResultRelayMessageType,
	FileListRequestRelayMessageType,
	FileListResultRelayMessageType,
	FilePullRequestRelayMessageType,
	DataOfferRelayMessageType,
	KeyCommitRelayMessageType,
	KeyRevealRelayMessageType,
	KeyConfirmationRelayMessageType,
	KeyRejectRelayMessageType,
	HelloRelayMessageType,
	HelloOkRelayMessageType,
	TransportReadyRelayMessageType,
	ViewerReadyRelayMessageType,
	StreamingRelayMessageType,
	TransportRestartRelayMessageType,
	SessionResetRelayMessageType,
	DataLeaseRelayMessageType
};

enum class RDSRelayProtocolResult
{
	SuccessRelayProtocolResult = 0,
	InvalidArgumentRelayProtocolResult,
	InvalidMagicRelayProtocolResult,
	InvalidVersionRelayProtocolResult,
	UnknownTypeRelayProtocolResult,
	PayloadTooLargeRelayProtocolResult,
	TruncatedFrameRelayProtocolResult
};

constexpr std::array<std::uint8_t, 4> FILE_SESSION_READY_TAG{'R', 'F', 'R', '1'};
constexpr std::array<std::uint8_t, 4> FILE_SESSION_MANAGED_TAG{'R', 'F', 'R', '2'};

inline bool IsFileSessionTask(RDSRelayMessageType type)
{
	switch (type)
	{
	case RDSRelayMessageType::FileOfferRelayMessageType:
	case RDSRelayMessageType::FileAcceptRelayMessageType:
	case RDSRelayMessageType::FileChunkRelayMessageType:
	case RDSRelayMessageType::FileAckRelayMessageType:
	case RDSRelayMessageType::FileFinishRelayMessageType:
	case RDSRelayMessageType::FileVerifyRelayMessageType:
	case RDSRelayMessageType::FileCancelRelayMessageType:
	case RDSRelayMessageType::TaskErrorRelayMessageType:
	case RDSRelayMessageType::FileListRequestRelayMessageType:
	case RDSRelayMessageType::FileListResultRelayMessageType:
	case RDSRelayMessageType::FilePullRequestRelayMessageType:
		return true;
	default:
		return false;
	}
}

struct RDSRelayHeader
{
	RDSRelayHeader();

	RDSRelayMessageType type;
	std::uint64_t requestId;
	RDSRelaySessionId sessionId;
	std::uint32_t payloadLength;
};

struct RDSRelayFrame
{
	RDSRelayFrame();

	RDSRelayMessageType type;
	std::uint64_t requestId;
	RDSRelaySessionId sessionId;
	std::vector<std::uint8_t> payload;
};

RDSRelayProtocolResult EncodeRelayFrame(
	const RDSRelayFrame &frame,
	std::uint32_t maximumPayload,
	std::vector<std::uint8_t> *encodedFrame);
RDSRelayProtocolResult DecodeRelayHeader(
	const std::array<std::uint8_t, RELAY_HEADER_SIZE> &encodedHeader,
	std::uint32_t maximumPayload,
	RDSRelayHeader *header);
RDSRelayProtocolResult DecodeRelayFrame(
	const std::vector<std::uint8_t> &encodedFrame,
	std::uint32_t maximumPayload,
	RDSRelayFrame *frame);
}

#endif // REMOTE_RELAY_PROTOCOL_H_

