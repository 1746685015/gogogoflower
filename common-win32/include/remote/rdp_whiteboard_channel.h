/*
 * File: rdp_whiteboard_channel.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Exchange presentation marks through the authenticated RDP session.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RDP_WHITEBOARD_CHANNEL_H_
#define REMOTE_RDP_WHITEBOARD_CHANNEL_H_

#include <windows.h>
#include <ocidl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace remote
{
constexpr std::size_t MAXIMUM_WHITEBOARD_PACKET_SEGMENTS = 30;
constexpr std::size_t MAXIMUM_WHITEBOARD_SEGMENTS = 24576;

enum class RDSWhiteboardOperation
{
	OpenWhiteboardOperation,
	AppendWhiteboardOperation,
	ClearWhiteboardOperation,
	CloseWhiteboardOperation
};

struct RDSWhiteboardSegment
{
	std::uint16_t startX = 0;
	std::uint16_t startY = 0;
	std::uint16_t endX = 0;
	std::uint16_t endY = 0;
};

struct RDSWhiteboardMessage
{
	RDSWhiteboardOperation operation = RDSWhiteboardOperation::OpenWhiteboardOperation;
	std::vector<RDSWhiteboardSegment> segments;
};

bool EncodeWhiteboardMessage(const RDSWhiteboardMessage &message, std::wstring *encoded);
bool DecodeWhiteboardMessage(std::wstring_view encoded, RDSWhiteboardMessage *message);

class RDSRdpWhiteboardChannel
{
public:
	using Receive = std::function<void(long, const RDSWhiteboardMessage &)>;

	RDSRdpWhiteboardChannel() = default;
	~RDSRdpWhiteboardChannel();
	HRESULT open(IUnknown *owner, IRDPSRAPIVirtualChannelManager *manager, Receive receive);
	HRESULT setAccess(long attendee, bool allowed);
	HRESULT send(long attendee, const RDSWhiteboardMessage &message);
	bool isOpen() const;
	void close();

private:
	RDSRdpWhiteboardChannel(const RDSRdpWhiteboardChannel &) = delete;
	RDSRdpWhiteboardChannel &operator=(const RDSRdpWhiteboardChannel &) = delete;

	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannel> m_channel;
	Microsoft::WRL::ComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};
}

#endif // REMOTE_RDP_WHITEBOARD_CHANNEL_H_
