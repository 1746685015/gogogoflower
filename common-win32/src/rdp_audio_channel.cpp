/*
 * File: rdp_audio_channel.cpp
 * Purpose: Bind a lightweight audio control and IMA-ADPCM packet stream to native RDP virtual channel RDSAud.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_audio_channel.h"

#include <wrl/implements.h>

#include <array>
#include <utility>

#include "remote/scoped_bstr.h"

namespace
{
constexpr wchar_t AUDIO_CHANNEL_NAME[] = L"RDSAud";
constexpr wchar_t BASE64_ALPHABET[] = L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::size_t MAX_BASE64_UNITS = ((remote::AUDIO_CHANNEL_MAX_RAW_BYTES + 2U) / 3U) * 4U;
constexpr std::size_t MAX_MESSAGE_UNITS = 1U + MAX_BASE64_UNITS;
static_assert(MAX_MESSAGE_UNITS * sizeof(wchar_t) <= CONST_MAX_CHANNEL_MESSAGE_SIZE);
static_assert((3U + remote::AUDIO_CHANNEL_MAX_ERROR_UNITS) * sizeof(wchar_t) <= CONST_MAX_CHANNEL_MESSAGE_SIZE);

int DecodeBase64Digit(wchar_t unit)
{
	if (unit >= L'A' && unit <= L'Z')
		return static_cast<int>(unit - L'A');
	if (unit >= L'a' && unit <= L'z')
		return 26 + static_cast<int>(unit - L'a');
	if (unit >= L'0' && unit <= L'9')
		return 52 + static_cast<int>(unit - L'0');
	if (unit == L'+')
		return 62;
	if (unit == L'/')
		return 63;
	return -1;
}

bool IsSafeErrorCode(std::wstring_view text)
{
	if (text.empty() || text.size() > remote::AUDIO_CHANNEL_MAX_ERROR_UNITS)
		return false;
	for (const wchar_t unit : text)
	{
		const bool ok = (unit >= L'a' && unit <= L'z')
			|| (unit >= L'A' && unit <= L'Z')
			|| (unit >= L'0' && unit <= L'9')
			|| unit == L'_' || unit == L'-';
		if (!ok)
			return false;
	}
	return true;
}

class RDSAudioChannelEvents final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, _IRDPSessionEvents>
{
public:
	explicit RDSAudioChannelEvents(remote::RDSRdpAudioChannel::Receive receive)
		: m_receive(std::move(receive))
	{
	}

	virtual HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *count) override
	{
		if (count == nullptr)
			return E_POINTER;
		*count = 0;
		return S_OK;
	}

	virtual HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **) override
	{
		return E_NOTIMPL;
	}

	virtual HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *, UINT, LCID, DISPID *) override
	{
		return E_NOTIMPL;
	}

	virtual HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD, DISPPARAMS *parameters,
		VARIANT *, EXCEPINFO *, UINT *) override
	{
		if (id != DISPID_RDPSRAPI_EVENT_ON_VIRTUAL_CHANNEL_DATARECEIVED)
			return S_OK;
		if (parameters == nullptr || parameters->cArgs != 3 || parameters->rgvarg == nullptr)
			return DISP_E_BADPARAMCOUNT;
		const VARIANTARG *args = parameters->rgvarg;
		if (args[0].vt != VT_BSTR || args[1].vt != VT_I4
			|| (args[2].vt != VT_UNKNOWN && args[2].vt != VT_DISPATCH))
		{
			return DISP_E_TYPEMISMATCH;
		}
		IUnknown *source = args[2].vt == VT_UNKNOWN ? args[2].punkVal : args[2].pdispVal;
		Microsoft::WRL::ComPtr<IRDPSRAPIVirtualChannel> channel;
		remote::RDSScopedBStr name;
		if (source == nullptr || FAILED(source->QueryInterface(IID_PPV_ARGS(channel.GetAddressOf())))
			|| FAILED(channel->get_Name(name.receive())) || name.string() != AUDIO_CHANNEL_NAME)
		{
			return S_OK;
		}
		remote::RDSAudioChannelMessage message;
		const auto units = SysStringLen(args[0].bstrVal);
		if (units != 0 && remote::DecodeAudioChannelMessage(std::wstring_view(args[0].bstrVal, units), &message))
			m_receive(args[1].lVal, message);
		return S_OK;
	}

private:
	remote::RDSRdpAudioChannel::Receive m_receive;
};
}

namespace remote
{
bool EncodeAudioBase64(const std::uint8_t *data, std::size_t length, std::wstring *encoded)
{
	if (encoded == nullptr || (length > 0U && data == nullptr) || length > AUDIO_CHANNEL_MAX_RAW_BYTES)
		return false;
	const std::size_t outputUnits = ((length + 2U) / 3U) * 4U;
	encoded->clear();
	encoded->reserve(outputUnits);
	for (std::size_t i = 0; i < length; i += 3U)
	{
		const std::uint32_t b0 = data[i];
		const bool has1 = (i + 1U) < length;
		const bool has2 = (i + 2U) < length;
		const std::uint32_t b1 = has1 ? data[i + 1U] : 0U;
		const std::uint32_t b2 = has2 ? data[i + 2U] : 0U;
		const std::uint32_t triple = (b0 << 16U) | (b1 << 8U) | b2;
		encoded->push_back(BASE64_ALPHABET[(triple >> 18U) & 0x3FU]);
		encoded->push_back(BASE64_ALPHABET[(triple >> 12U) & 0x3FU]);
		encoded->push_back(has1 ? BASE64_ALPHABET[(triple >> 6U) & 0x3FU] : L'=');
		encoded->push_back(has2 ? BASE64_ALPHABET[triple & 0x3FU] : L'=');
	}
	return true;
}

bool DecodeAudioBase64(std::wstring_view encoded, std::vector<std::uint8_t> *decoded)
{
	if (decoded == nullptr || encoded.size() > MAX_BASE64_UNITS || (encoded.size() % 4U) != 0U)
		return false;
	decoded->clear();
	if (encoded.empty())
		return true;
	decoded->reserve((encoded.size() / 4U) * 3U);
	for (std::size_t i = 0; i < encoded.size(); i += 4U)
	{
		const int c0 = DecodeBase64Digit(encoded[i]);
		const int c1 = DecodeBase64Digit(encoded[i + 1U]);
		if (c0 < 0 || c1 < 0)
			return false;
		const bool pad2 = encoded[i + 2U] == L'=';
		const bool pad3 = encoded[i + 3U] == L'=';
		if ((pad2 && !pad3) || ((pad2 || pad3) && (i + 4U) != encoded.size()))
			return false;
		const int c2 = pad2 ? 0 : DecodeBase64Digit(encoded[i + 2U]);
		const int c3 = pad3 ? 0 : DecodeBase64Digit(encoded[i + 3U]);
		if (c2 < 0 || c3 < 0)
			return false;
		const std::uint32_t triple = (static_cast<std::uint32_t>(c0) << 18U)
			| (static_cast<std::uint32_t>(c1) << 12U)
			| (static_cast<std::uint32_t>(c2) << 6U)
			| static_cast<std::uint32_t>(c3);
		decoded->push_back(static_cast<std::uint8_t>((triple >> 16U) & 0xFFU));
		if (!pad2)
			decoded->push_back(static_cast<std::uint8_t>((triple >> 8U) & 0xFFU));
		if (!pad3)
			decoded->push_back(static_cast<std::uint8_t>(triple & 0xFFU));
	}
	return decoded->size() <= AUDIO_CHANNEL_MAX_RAW_BYTES;
}

bool EncodeAudioChannelMessage(const RDSAudioChannelMessage &message, std::wstring *encoded)
{
	if (encoded == nullptr)
		return false;
	switch (message.kind)
	{
	case RDSAudioChannelMessageKind::EnableAudio:
		encoded->assign(L"A1");
		return true;
	case RDSAudioChannelMessageKind::DisableAudio:
		encoded->assign(L"A0");
		return true;
	case RDSAudioChannelMessageKind::StateStarted:
		encoded->assign(L"S1");
		return true;
	case RDSAudioChannelMessageKind::StateStopped:
		encoded->assign(L"S0");
		return true;
	case RDSAudioChannelMessageKind::StateError:
		if (!IsSafeErrorCode(message.errorCode))
			return false;
		encoded->assign(L"SE:");
		encoded->append(message.errorCode);
		return true;
	case RDSAudioChannelMessageKind::AudioData:
	{
		if (message.payload.empty() || message.payload.size() > AUDIO_CHANNEL_MAX_RAW_BYTES)
			return false;
		std::wstring base64;
		if (!EncodeAudioBase64(message.payload.data(), message.payload.size(), &base64))
			return false;
		encoded->clear();
		encoded->reserve(1U + base64.size());
		encoded->push_back(L'D');
		encoded->append(base64);
		return true;
	}
	default:
		return false;
	}
}

bool DecodeAudioChannelMessage(std::wstring_view encoded, RDSAudioChannelMessage *message)
{
	if (message == nullptr || encoded.empty() || encoded.size() > MAX_MESSAGE_UNITS)
		return false;
	RDSAudioChannelMessage decoded{};
	if (encoded == L"A1")
	{
		decoded.kind = RDSAudioChannelMessageKind::EnableAudio;
	}
	else if (encoded == L"A0")
	{
		decoded.kind = RDSAudioChannelMessageKind::DisableAudio;
	}
	else if (encoded == L"S1")
	{
		decoded.kind = RDSAudioChannelMessageKind::StateStarted;
	}
	else if (encoded == L"S0")
	{
		decoded.kind = RDSAudioChannelMessageKind::StateStopped;
	}
	else if (encoded.size() > 3U && encoded.substr(0, 3U) == L"SE:")
	{
		const std::wstring_view code = encoded.substr(3U);
		if (!IsSafeErrorCode(code))
			return false;
		decoded.kind = RDSAudioChannelMessageKind::StateError;
		decoded.errorCode.assign(code);
	}
	else if (encoded.size() >= 5U && encoded.front() == L'D')
	{
		decoded.kind = RDSAudioChannelMessageKind::AudioData;
		if (!DecodeAudioBase64(encoded.substr(1U), &decoded.payload) || decoded.payload.empty())
			return false;
	}
	else
	{
		return false;
	}
	*message = std::move(decoded);
	return true;
}

RDSRdpAudioChannel::~RDSRdpAudioChannel()
{
	close();
}

HRESULT RDSRdpAudioChannel::open(IUnknown *owner, IRDPSRAPIVirtualChannelManager *manager, Receive receive)
{
	if (m_channel)
		return S_OK;
	if (owner == nullptr || manager == nullptr || !receive)
		return E_INVALIDARG;
	RDSScopedBStr name(AUDIO_CHANNEL_NAME);
	if (!name.isValid())
		return E_OUTOFMEMORY;
	Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
	HRESULT result = owner->QueryInterface(IID_PPV_ARGS(container.GetAddressOf()));
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), m_events.GetAddressOf());
	if (SUCCEEDED(result))
		result = manager->CreateVirtualChannel(name.value(), CHANNEL_PRIORITY_HI, CHANNEL_FLAGS_LEGACY, m_channel.GetAddressOf());
	if (SUCCEEDED(result))
	{
		auto events = Microsoft::WRL::Make<RDSAudioChannelEvents>(std::move(receive));
		result = events ? m_events->Advise(events.Get(), &m_cookie) : E_OUTOFMEMORY;
	}
	if (FAILED(result))
		close();
	return result;
}

HRESULT RDSRdpAudioChannel::setAccess(long attendee, bool allowed)
{
	return m_channel ? m_channel->SetAccess(attendee, allowed ? CHANNEL_ACCESS_ENUM_SENDRECEIVE : CHANNEL_ACCESS_ENUM_NONE)
		: CO_E_NOTINITIALIZED;
}

HRESULT RDSRdpAudioChannel::send(long attendee, const RDSAudioChannelMessage &message)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	std::wstring encoded;
	if (!EncodeAudioChannelMessage(message, &encoded))
		return E_INVALIDARG;
	RDSScopedBStr data(encoded.c_str());
	return data.isValid() ? m_channel->SendData(data.value(), attendee, 0) : E_OUTOFMEMORY;
}

HRESULT RDSRdpAudioChannel::sendControl(long attendee, RDSAudioChannelMessageKind kind, std::wstring_view errorCode)
{
	RDSAudioChannelMessage message{};
	message.kind = kind;
	message.errorCode.assign(errorCode);
	return send(attendee, message);
}

HRESULT RDSRdpAudioChannel::sendData(long attendee, const std::uint8_t *data, std::size_t length)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	if (data == nullptr || length == 0U || length > AUDIO_CHANNEL_MAX_RAW_BYTES)
		return E_INVALIDARG;
	std::wstring base64;
	if (!EncodeAudioBase64(data, length, &base64))
		return E_INVALIDARG;
	std::wstring encoded;
	encoded.reserve(1U + base64.size());
	encoded.push_back(L'D');
	encoded.append(base64);
	RDSScopedBStr packet(encoded.c_str());
	return packet.isValid() ? m_channel->SendData(packet.value(), attendee, 0) : E_OUTOFMEMORY;
}

bool RDSRdpAudioChannel::isOpen() const
{
	return m_channel != nullptr;
}

void RDSRdpAudioChannel::close()
{
	if (m_events && m_cookie != 0)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Reset();
	m_channel.Reset();
}
}
