/*
 * File: whiteboard_protocol_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Validate encoding and reject malformed or oversized presentation messages.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_whiteboard_channel.h"

#include <iostream>

namespace
{
bool CheckProtocol()
{
	using namespace remote;
	RDSWhiteboardMessage packet{RDSWhiteboardOperation::AppendWhiteboardOperation, {{0, 1, 65534, 65535}}};
	packet.segments.resize(MAXIMUM_WHITEBOARD_PACKET_SEGMENTS, packet.segments.front());
	std::wstring encoded;
	RDSWhiteboardMessage decoded;
	if (!EncodeWhiteboardMessage(packet, &encoded) || !DecodeWhiteboardMessage(encoded, &decoded)
		|| decoded.operation != packet.operation || decoded.segments.size() != packet.segments.size())
	{
		return false;
	}
	for (const auto &segment : decoded.segments)
	{
		if (segment.startX != 0 || segment.startY != 1 || segment.endX != 65534 || segment.endY != 65535)
			return false;
	}
	packet.segments.push_back({});
	if (EncodeWhiteboardMessage(packet, &encoded)
		|| DecodeWhiteboardMessage(encoded + L"0000000000000000", &decoded))
	{
		return false;
	}
	for (const auto *value : {L"", L"2O", L"1X", L"1A", L"1O0000000000000000",
		L"1A000000000000000", L"1A000000000000000K"})
	{
		if (DecodeWhiteboardMessage(value, &decoded))
			return false;
	}
	return DecodeWhiteboardMessage(L"1O", &decoded) && decoded.operation == RDSWhiteboardOperation::OpenWhiteboardOperation
		&& DecodeWhiteboardMessage(L"1D", &decoded) && decoded.operation == RDSWhiteboardOperation::ClearWhiteboardOperation
		&& DecodeWhiteboardMessage(L"1C", &decoded) && decoded.operation == RDSWhiteboardOperation::CloseWhiteboardOperation;
}
}

int main()
{
	if (!CheckProtocol())
	{
		std::cerr << "Whiteboard message validation failed.\n";
		return 1;
	}
	return 0;
}
