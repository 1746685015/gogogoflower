/*
 * File: whiteboard_protocol_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Validate encoding and reject malformed or oversized presentation messages.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_display_options_channel.h"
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

bool CheckDisplayOptionsProtocol()
{
	using namespace remote;
	std::wstring encoded;
	RDSDisplayOptionOperation decoded = RDSDisplayOptionOperation::RestoreWallpaperDisplayOption;
	for (const auto op : {
		RDSDisplayOptionOperation::RestoreWallpaperDisplayOption,
		RDSDisplayOptionOperation::HideWallpaperDisplayOption,
		RDSDisplayOptionOperation::WallpaperFailedDisplayOption,
		RDSDisplayOptionOperation::QualityFastDisplayOption,
		RDSDisplayOptionOperation::QualityBalancedDisplayOption,
		RDSDisplayOptionOperation::QualityCrispDisplayOption,
		RDSDisplayOptionOperation::ViewerLegacyDisplayOption,
		RDSDisplayOptionOperation::ViewerModernDisplayOption,
		RDSDisplayOptionOperation::CycleSharedDisplayOption})
	{
		if (!EncodeDisplayOptionMessage(op, &encoded)
			|| !DecodeDisplayOptionMessage(encoded, &decoded)
			|| decoded != op)
		{
			return false;
		}
	}
	for (const auto *invalid : {L"", L"1W", L"2W1", L"1W2", L"1W10", L"1Q", L"1Q3", L"1Q01"})
	{
		if (DecodeDisplayOptionMessage(invalid, &decoded))
			return false;
	}
	return true;
}

bool CheckRdpBatchProtocol()
{
	using namespace remote;
	std::wstring encoded;
	RDSRdpBatchMessage decoded;
	const RDSRdpBatchMessage grant{RDSRdpBatchOperation::GrantRdpBatchOperation, 9, 0, {}};
	const RDSRdpBatchMessage submit{RDSRdpBatchOperation::SubmitRdpBatchOperation, 9, 17, L"call \"C:\\test.bat\""};
	if (!EncodeRdpBatchMessage(grant, &encoded) || !DecodeRdpBatchMessage(encoded, &decoded)
		|| decoded.operation != grant.operation || decoded.controlGeneration != grant.controlGeneration
		|| !EncodeRdpBatchMessage(submit, &encoded) || !DecodeRdpBatchMessage(encoded, &decoded)
		|| decoded.operation != submit.operation || decoded.controlGeneration != submit.controlGeneration
		|| decoded.requestId != submit.requestId || decoded.command != submit.command)
		return false;
	for (const auto *invalid : {L"1BS", L"2G0", L"2G18446744073709551616", L"2B9\n0\nver",
		L"2B0\n17\nver", L"2B9\n17\n", L"2B9\n17\nver\nwhoami"})
	{
		if (DecodeRdpBatchMessage(invalid, &decoded))
			return false;
	}
	return true;
}
bool CheckDisplayTelemetryProtocol()
{
	using namespace remote;
	std::wstring encoded;
	RDSDisplayTelemetryMessage decoded;

	RDSDisplayTelemetryMessage status;
	status.operation = RDSDisplayTelemetryOperation::HostStatusDisplayTelemetry;
	status.modernCapture = false;
	status.pacingSupported = false;
	status.colorDepth = 16;
	status.animationsSuppressed = true;
	status.qualityMode = 0;
	status.mirrorCursorSupported = false;
	if (!EncodeDisplayTelemetryMessage(status, &encoded)
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != status.operation
		|| decoded.modernCapture != status.modernCapture
		|| decoded.pacingSupported != status.pacingSupported
		|| decoded.colorDepth != status.colorDepth
		|| decoded.animationsSuppressed != status.animationsSuppressed
		|| decoded.qualityMode != status.qualityMode
		|| decoded.mirrorCursorSupported != status.mirrorCursorSupported)
	{
		return false;
	}

	RDSDisplayTelemetryMessage probe;
	probe.operation = RDSDisplayTelemetryOperation::LatencyProbeDisplayTelemetry;
	probe.sequence = 42;
	if (!EncodeDisplayTelemetryMessage(probe, &encoded)
		|| encoded != L"3P42"
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != probe.operation
		|| decoded.sequence != 42
		|| decoded.clientLagMs != 0)
	{
		return false;
	}
	probe.clientLagMs = 1180;
	if (!EncodeDisplayTelemetryMessage(probe, &encoded)
		|| encoded != L"3P42,1180"
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != probe.operation
		|| decoded.sequence != 42
		|| decoded.clientLagMs != 1180)
	{
		return false;
	}

	RDSDisplayTelemetryMessage reply;
	reply.operation = RDSDisplayTelemetryOperation::LatencyReplyDisplayTelemetry;
	reply.sequence = 42;
	reply.hostQueueMs = 135;
	reply.hostPendingKb = 48;
	if (!EncodeDisplayTelemetryMessage(reply, &encoded)
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != reply.operation
		|| decoded.sequence != 42
		|| decoded.hostQueueMs != 135
		|| decoded.hostPendingKb != 48)
	{
		return false;
	}

	RDSDisplayTelemetryMessage folder;
	folder.operation = RDSDisplayTelemetryOperation::ReceiveFolderDisplayTelemetry;
	folder.text = L"RemoteDesktopReceived";
	if (!EncodeDisplayTelemetryMessage(folder, &encoded)
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != folder.operation
		|| decoded.text != folder.text)
	{
		return false;
	}

	RDSDisplayTelemetryMessage sharedDisplay;
	sharedDisplay.operation = RDSDisplayTelemetryOperation::SharedDisplayStatusDisplayTelemetry;
	sharedDisplay.text = L"显示器 1（主屏） 1920x1080";
	if (!EncodeDisplayTelemetryMessage(sharedDisplay, &encoded)
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != sharedDisplay.operation
		|| decoded.text != sharedDisplay.text)
	{
		return false;
	}

	RDSDisplayTelemetryMessage policy;
	policy.operation = RDSDisplayTelemetryOperation::ControlPolicyDisplayTelemetry;
	policy.requireControlApproval = true;
	policy.controlOccupied = false;
	if (!EncodeDisplayTelemetryMessage(policy, &encoded)
		|| encoded != L"3C1,0"
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.operation != policy.operation
		|| !decoded.requireControlApproval
		|| decoded.controlOccupied)
	{
		return false;
	}
	policy.requireControlApproval = false;
	policy.controlOccupied = true;
	if (!EncodeDisplayTelemetryMessage(policy, &encoded)
		|| encoded != L"3C0,1"
		|| !DecodeDisplayTelemetryMessage(encoded, &decoded)
		|| decoded.requireControlApproval
		|| !decoded.controlOccupied)
	{
		return false;
	}

	for (const auto *invalid : {L"", L"3", L"3S", L"3S0,0,16,1,0", L"3S0,0,99,1,0,0",
		L"3P0", L"3P42,", L"3P42,abc", L"3P42,10,20", L"3P42,99999",
		L"3A0,10,20", L"3A1,10", L"3F", L"3Fbad\nfolder",
		L"3C", L"3C1", L"3C2,0", L"3C0,1,0"})
	{
		if (DecodeDisplayTelemetryMessage(invalid, &decoded))
			return false;
	}
	return true;
}
}

int main()
{
	if (!CheckProtocol() || !CheckDisplayOptionsProtocol()
		|| !CheckRdpBatchProtocol() || !CheckDisplayTelemetryProtocol())
	{
		std::cerr << "Whiteboard / display option message validation failed.\n";
		return 1;
	}
	return 0;
}
