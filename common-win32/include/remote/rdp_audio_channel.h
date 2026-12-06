/*
 * File: rdp_audio_channel.h
 * Purpose: Exchange compressed remote audio frames and control flags over native RDP virtual channel RDSAud.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_RDP_AUDIO_CHANNEL_H_
#define REMOTE_RDP_AUDIO_CHANNEL_H_

#include <windows.h>
#include <ocidl.h>
#include <rdpencomapi.h>
#include <wrl/client.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace remote
{
constexpr std::size_t AUDIO_CHANNEL_MAX_RAW_BYTES = 381U;
constexpr std::size_t AUDIO_CHANNEL_MAX_ERROR_UNITS = 64U;

enum class RDSAudioChannelMessageKind
{
	EnableAudio = 0,
	DisableAudio,
	StateStarted,
	StateStopped,
	StateError,
	AudioData
};

struct RDSAudioChannelMessage
{
	RDSAudioChannelMessageKind kind = RDSAudioChannelMessageKind::DisableAudio;
	std::wstring errorCode;
	std::vector<std::uint8_t> payload;
};

bool EncodeAudioBase64(const std::uint8_t *data, std::size_t length, std::wstring *encoded);
bool DecodeAudioBase64(std::wstring_view encoded, std::vector<std::uint8_t> *decoded);
bool EncodeAudioChannelMessage(const RDSAudioChannelMessage &message, std::wstring *encoded);
bool DecodeAudioChannelMessage(std::wstring_view encoded, RDSAudioChannelMessage *message);

class RDSRdpAudioChannel
{
public:
	using Receive = std::function<void(long, const RDSAudioChannelMessage &)>;

	RDSRdpAudioChannel() = default;
	~RDSRdpAudioChannel();

	HRESULT open(IUnknown *owner, IRDPSRAPIVirtualChannelManager *manager, Receive receive);
	HRESULT setAccess(long attendee, bool allowed);
	HRESULT send(long attendee, const RDSAudioChannelMessage &message);
	HRESULT sendControl(long attendee, RDSAudioChannelMessageKind kind, std::wstring_view errorCode = {});
	HRESULT sendData(long attendee, const std::uint8_t *data, std::size_t length);
	bool isOpen() const;
	void close();

private:
	RDSRdpAudioChannel(const RDSRdpAudioChannel &) = delete;
	RDSRdpAudioChannel &operator=(const RDSRdpAudioChannel &) = delete;

	Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannel> m_channel;
	Microsoft::WRL::ComPtr<IConnectionPoint> m_events;
	DWORD m_cookie = 0;
};
}

#endif // REMOTE_RDP_AUDIO_CHANNEL_H_
