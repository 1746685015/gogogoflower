/*
 * File: rdp_display_options_channel.h
 * Created by: Codex
 * Created on: 2026-12-01
 * Purpose: Exchange lightweight display performance toggles over a native RDP virtual channel.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RDP_DISPLAY_OPTIONS_CHANNEL_H_
#define REMOTE_RDP_DISPLAY_OPTIONS_CHANNEL_H_

#include <windows.h>
#include <ocidl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace remote
{
enum class RDSDisplayOptionOperation
{
	RestoreWallpaperDisplayOption = 0,
	HideWallpaperDisplayOption,
	WallpaperFailedDisplayOption,
	QualityFastDisplayOption,
	QualityBalancedDisplayOption,
	QualityCrispDisplayOption,
	HostCursorArrowDisplayOption,
	HostCursorIBeamDisplayOption,
	HostCursorHandDisplayOption,
	HostCursorSizeWEDisplayOption,
	HostCursorSizeNSDisplayOption,
	HostCursorSizeNWSEDisplayOption,
	HostCursorSizeNESWDisplayOption,
	HostCursorOtherDisplayOption,
	ShowHostCursorDisplayOption,
	HideHostCursorDisplayOption,
	HostCursorWaitDisplayOption,
	HostCursorSizeAllDisplayOption,
	HostCursorCrossDisplayOption,
	BatchSupportedDisplayOption
};

struct RDSRdpBatchRequest
{
	std::uint64_t requestId = 0;
	std::wstring command;
};

bool EncodeDisplayOptionMessage(RDSDisplayOptionOperation operation, std::wstring *encoded);
bool DecodeDisplayOptionMessage(std::wstring_view encoded, RDSDisplayOptionOperation *operation);
bool EncodeRdpBatchRequest(const RDSRdpBatchRequest &request, std::wstring *encoded);
bool DecodeRdpBatchRequest(std::wstring_view encoded, RDSRdpBatchRequest *request);

class RDSRdpDisplayOptionsChannel
{
public:
	using Receive = std::function<void(long, RDSDisplayOptionOperation)>;
	using ReceiveBatch = std::function<void(long, RDSRdpBatchRequest)>;

	RDSRdpDisplayOptionsChannel() = default;
	~RDSRdpDisplayOptionsChannel();

	HRESULT open(IUnknown *owner, IRDPSRAPIVirtualChannelManager *manager, Receive receive,
		ReceiveBatch receiveBatch = {});
	HRESULT setAccess(long attendee, bool allowed);
	HRESULT send(long attendee, RDSDisplayOptionOperation operation);
	HRESULT sendBatch(long attendee, const RDSRdpBatchRequest &request);
	bool isOpen() const;
	void close();

private:
	RDSRdpDisplayOptionsChannel(const RDSRdpDisplayOptionsChannel &) = delete;
	RDSRdpDisplayOptionsChannel &operator=(const RDSRdpDisplayOptionsChannel &) = delete;

	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannel> m_channel;
	Microsoft::WRL::ComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};
}

#endif // REMOTE_RDP_DISPLAY_OPTIONS_CHANNEL_H_
