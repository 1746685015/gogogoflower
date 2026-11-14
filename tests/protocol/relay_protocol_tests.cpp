/*
 * File: relay_protocol_tests.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Verify the C++ Relay protocol codec against the shared wire format.
 * SPDX-License-Identifier: MIT
 */

#include <cstdint>
#include <iostream>
#include <vector>

#include "remote/relay_protocol.h"
#include "remote/task_protocol.h"

namespace
{
bool TestRoundTrip()
{
	remote::RDSRelayFrame input;
	input.type = remote::RDSRelayMessageType::TunnelDataRelayMessageType;
	input.requestId = 0x0102030405060708ULL;
	input.sessionId = {1, 2, 3, 4};
	input.payload = {9, 8, 7, 6, 5};

	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		input,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	if (encoded.size() != remote::RELAY_HEADER_SIZE + input.payload.size())
		return false;
	if (encoded[12] != 0x01 || encoded[19] != 0x08)
		return false;

	remote::RDSRelayFrame output;
	if (remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&output) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	return output.type == input.type
		&& output.requestId == input.requestId
		&& output.sessionId == input.sessionId
		&& output.payload == input.payload;
}

bool TestInvalidMagic()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::PingRelayMessageType;
	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		frame,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	encoded[0] = 'X';

	remote::RDSRelayFrame decoded;
	return remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&decoded) == remote::RDSRelayProtocolResult::InvalidMagicRelayProtocolResult;
}

bool TestPayloadLimit()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::TunnelDataRelayMessageType;
	frame.payload.resize(9);
	std::vector<std::uint8_t> encoded;
	return remote::EncodeRelayFrame(frame, 8, &encoded)
		== remote::RDSRelayProtocolResult::PayloadTooLargeRelayProtocolResult;
}

bool TestTruncatedFrame()
{
	remote::RDSRelayFrame frame;
	frame.type = remote::RDSRelayMessageType::PingRelayMessageType;
	std::vector<std::uint8_t> encoded;
	if (remote::EncodeRelayFrame(
		frame,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
		return false;
	encoded.pop_back();

	remote::RDSRelayFrame decoded;
	return remote::DecodeRelayFrame(
		encoded,
		remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
		&decoded) == remote::RDSRelayProtocolResult::TruncatedFrameRelayProtocolResult;
}

bool TestTaskPayloadRoundTrips()
{
	remote::RDSCommandOffer commandInput;
	commandInput.timeoutSeconds = 45;
	commandInput.command = L"cmd.exe /d /c ver";
	std::vector<std::uint8_t> payload;
	if (remote::EncodeCommandOffer(commandInput, &payload)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return false;
	remote::RDSCommandOffer commandOutput;
	if (remote::DecodeCommandOffer(payload, &commandOutput)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		|| commandOutput.timeoutSeconds != commandInput.timeoutSeconds
		|| commandOutput.command != commandInput.command)
		return false;

	remote::RDSFileOffer fileInput;
	fileInput.fileName = L"课程证据.bin";
	fileInput.fileSize = 123456789ULL;
	fileInput.sha256[0] = 0xA5;
	if (remote::EncodeFileOffer(fileInput, &payload)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return false;
	remote::RDSFileOffer fileOutput;
	if (remote::DecodeFileOffer(payload, &fileOutput)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		|| fileOutput.fileName != fileInput.fileName
		|| fileOutput.fileSize != fileInput.fileSize
		|| fileOutput.sha256 != fileInput.sha256)
		return false;

	remote::RDSFileChunk chunkInput;
	chunkInput.offset = 987654321ULL;
	chunkInput.data = {1, 2, 3, 4, 5};
	if (remote::EncodeFileChunk(chunkInput, &payload)
		!= remote::RDSTaskDecodeResult::SuccessTaskDecodeResult)
		return false;
	remote::RDSFileChunk chunkOutput;
	if (remote::DecodeFileChunk(payload, &chunkOutput)
		== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
		&& chunkOutput.offset == chunkInput.offset
		&& chunkOutput.data == chunkInput.data)
	{
		std::uint32_t categories = 0;
		return remote::EncodeDiagnosticRequest(remote::TASK_DIAGNOSTIC_ALL, &payload)
			== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
			&& remote::DecodeDiagnosticRequest(payload, &categories)
				== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
			&& categories == remote::TASK_DIAGNOSTIC_ALL
			&& remote::EncodeTerminalOpen(900, &payload)
				== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
			&& remote::DecodeTerminalOpen(payload, &categories)
				== remote::RDSTaskDecodeResult::SuccessTaskDecodeResult
			&& categories == 900;
	}
	return false;
}

bool TestTaskPayloadRejection()
{
	remote::RDSCommandOffer offer;
	offer.command.assign(remote::TASK_MAXIMUM_COMMAND_BYTES + 1U, L'A');
	std::vector<std::uint8_t> payload;
	if (remote::EncodeCommandOffer(offer, &payload)
		!= remote::RDSTaskDecodeResult::PayloadTooLargeTaskDecodeResult)
		return false;
	payload = {0, 0, 0, 0};
	if (remote::DecodeCommandOffer(payload, &offer)
		!= remote::RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult)
		return false;
	std::uint32_t categories = 0;
	return remote::DecodeDiagnosticRequest(payload, &categories)
		== remote::RDSTaskDecodeResult::InvalidPayloadTaskDecodeResult;
}

bool TestExtendedMessageTypes()
{
	const std::vector<remote::RDSRelayMessageType> messageTypes = {
		remote::RDSRelayMessageType::KeyCommitRelayMessageType,
		remote::RDSRelayMessageType::KeyRevealRelayMessageType,
		remote::RDSRelayMessageType::KeyConfirmationRelayMessageType,
		remote::RDSRelayMessageType::KeyRejectRelayMessageType,
		remote::RDSRelayMessageType::HelloRelayMessageType,
		remote::RDSRelayMessageType::HelloOkRelayMessageType,
		remote::RDSRelayMessageType::TransportReadyRelayMessageType,
		remote::RDSRelayMessageType::ViewerReadyRelayMessageType,
		remote::RDSRelayMessageType::StreamingRelayMessageType,
		remote::RDSRelayMessageType::TransportRestartRelayMessageType,
		remote::RDSRelayMessageType::SessionResetRelayMessageType,
		remote::RDSRelayMessageType::DataLeaseRelayMessageType
	};
	for (remote::RDSRelayMessageType messageType : messageTypes)
	{
		remote::RDSRelayFrame input;
		input.type = messageType;
		input.requestId = 1;
		input.sessionId[0] = 1;
		input.payload = {1, 2, 3};
		std::vector<std::uint8_t> encoded;
		if (remote::EncodeRelayFrame(
			input,
			remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
			&encoded) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult)
			return false;
		remote::RDSRelayFrame output;
		if (remote::DecodeRelayFrame(
			encoded,
			remote::RELAY_DEFAULT_MAXIMUM_PAYLOAD,
			&output) != remote::RDSRelayProtocolResult::SuccessRelayProtocolResult
			|| output.type != messageType || output.payload != input.payload)
			return false;
	}
	return true;
}
}

int main()
{
	if (!TestRoundTrip())
	{
		std::cerr << "Relay protocol round-trip test failed.\n";
		return 1;
	}
	if (!TestInvalidMagic())
	{
		std::cerr << "Relay invalid-magic test failed.\n";
		return 2;
	}
	if (!TestPayloadLimit())
	{
		std::cerr << "Relay payload-limit test failed.\n";
		return 3;
	}
	if (!TestTruncatedFrame())
	{
		std::cerr << "Relay truncated-frame test failed.\n";
		return 4;
	}
	if (!TestTaskPayloadRoundTrips())
	{
		std::cerr << "Task payload round-trip test failed.\n";
		return 5;
	}
	if (!TestTaskPayloadRejection())
	{
		std::cerr << "Task payload rejection test failed.\n";
		return 6;
	}
	if (!TestExtendedMessageTypes())
	{
		std::cerr << "Extended message-type test failed.\n";
		return 7;
	}

	std::cout << "Relay protocol tests passed.\n";
	return 0;
}

