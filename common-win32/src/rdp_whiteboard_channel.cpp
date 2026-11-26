/*
 * File: rdp_whiteboard_channel.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Bind a small, versioned whiteboard protocol to a native RDP virtual channel.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_whiteboard_channel.h"

#include <wrl/implements.h>

#include <utility>

#include "remote/scoped_bstr.h"

namespace
{
constexpr wchar_t CHANNEL_NAME[] = L"RDSInk";
constexpr wchar_t HEX_DIGITS[] = L"0123456789ABCDEF";
constexpr std::wstring_view OPERATIONS = L"OADC";
constexpr std::size_t SECTION_UNITS = 16;
constexpr std::size_t HEADER_UNITS = 2;
constexpr std::size_t MAXIMUM_MESSAGE_UNITS = HEADER_UNITS + SECTION_UNITS * remote::MAXIMUM_WHITEBOARD_PACKET_SEGMENTS;
static_assert(MAXIMUM_MESSAGE_UNITS * sizeof(wchar_t) <= CONST_MAX_CHANNEL_MESSAGE_SIZE);

void AppendCoordinate(std::wstring *value, std::uint16_t coordinate)
{
	for (int shift = 12; shift >= 0; shift -= 4)
		value->push_back(HEX_DIGITS[(coordinate >> shift) & 0x0FU]);
}

bool ReadCoordinate(std::wstring_view text, std::uint16_t *coordinate)
{
	*coordinate = 0;
	for (const wchar_t unit : text)
	{
		const auto value = std::wstring_view(HEX_DIGITS).find(unit);
		if (value == std::wstring_view::npos)
			return false;
		*coordinate = static_cast<std::uint16_t>((*coordinate << 4) | value);
	}
	return true;
}

class RDSWhiteboardChannelEvents final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, _IRDPSessionEvents>
{
public:
	explicit RDSWhiteboardChannelEvents(remote::RDSRdpWhiteboardChannel::Receive receive)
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
			|| FAILED(channel->get_Name(name.receive())) || name.string() != CHANNEL_NAME)
		{
			return S_OK;
		}
		remote::RDSWhiteboardMessage message;
		const auto units = SysStringLen(args[0].bstrVal);
		if (units != 0 && remote::DecodeWhiteboardMessage(std::wstring_view(args[0].bstrVal, units), &message))
			m_receive(args[1].lVal, message);
		return S_OK;
	}

private:
	remote::RDSRdpWhiteboardChannel::Receive m_receive;
};
}

namespace remote
{
bool EncodeWhiteboardMessage(const RDSWhiteboardMessage &message, std::wstring *encoded)
{
	const auto operation = static_cast<std::size_t>(message.operation);
	if (encoded == nullptr || operation >= OPERATIONS.size()
		|| message.segments.size() > MAXIMUM_WHITEBOARD_PACKET_SEGMENTS
		|| (message.operation == RDSWhiteboardOperation::AppendWhiteboardOperation) != !message.segments.empty())
	{
		return false;
	}
	encoded->assign({L'1', OPERATIONS[operation]});
	for (const auto &segment : message.segments)
	{
		AppendCoordinate(encoded, segment.startX);
		AppendCoordinate(encoded, segment.startY);
		AppendCoordinate(encoded, segment.endX);
		AppendCoordinate(encoded, segment.endY);
	}
	return true;
}

bool DecodeWhiteboardMessage(std::wstring_view encoded, RDSWhiteboardMessage *message)
{
	if (message == nullptr || encoded.size() < HEADER_UNITS || encoded.size() > MAXIMUM_MESSAGE_UNITS
		|| encoded.front() != L'1' || (encoded.size() - HEADER_UNITS) % SECTION_UNITS != 0)
	{
		return false;
	}
	const auto operation = OPERATIONS.find(encoded[1]);
	if (operation == std::wstring_view::npos)
		return false;
	RDSWhiteboardMessage decoded{static_cast<RDSWhiteboardOperation>(operation), {}};
	if ((decoded.operation == RDSWhiteboardOperation::AppendWhiteboardOperation) != (encoded.size() > HEADER_UNITS))
		return false;
	for (std::size_t offset = HEADER_UNITS; offset < encoded.size(); offset += SECTION_UNITS)
	{
		RDSWhiteboardSegment segment{};
		if (!ReadCoordinate(encoded.substr(offset, 4), &segment.startX)
			|| !ReadCoordinate(encoded.substr(offset + 4, 4), &segment.startY)
			|| !ReadCoordinate(encoded.substr(offset + 8, 4), &segment.endX)
			|| !ReadCoordinate(encoded.substr(offset + 12, 4), &segment.endY))
		{
			return false;
		}
		decoded.segments.push_back(segment);
	}
	*message = std::move(decoded);
	return true;
}

RDSRdpWhiteboardChannel::~RDSRdpWhiteboardChannel()
{
	close();
}

HRESULT RDSRdpWhiteboardChannel::open(IUnknown *owner, IRDPSRAPIVirtualChannelManager *manager, Receive receive)
{
	if (m_channel)
		return S_OK;
	if (owner == nullptr || manager == nullptr || !receive)
		return E_INVALIDARG;
	RDSScopedBStr name(CHANNEL_NAME);
	if (!name.isValid())
		return E_OUTOFMEMORY;
	Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
	HRESULT result = owner->QueryInterface(IID_PPV_ARGS(container.GetAddressOf()));
	if (SUCCEEDED(result))
		result = container->FindConnectionPoint(__uuidof(_IRDPSessionEvents), m_events.GetAddressOf());
	if (SUCCEEDED(result))
		result = manager->CreateVirtualChannel(name.value(), CHANNEL_PRIORITY_MED, CHANNEL_FLAGS_LEGACY, m_channel.GetAddressOf());
	if (SUCCEEDED(result))
	{
		auto events = Microsoft::WRL::Make<RDSWhiteboardChannelEvents>(std::move(receive));
		result = events ? m_events->Advise(events.Get(), &m_cookie) : E_OUTOFMEMORY;
	}
	if (FAILED(result))
		close();
	return result;
}

HRESULT RDSRdpWhiteboardChannel::setAccess(long attendee, bool allowed)
{
	return m_channel ? m_channel->SetAccess(attendee, allowed ? CHANNEL_ACCESS_ENUM_SENDRECEIVE : CHANNEL_ACCESS_ENUM_NONE)
		: CO_E_NOTINITIALIZED;
}

HRESULT RDSRdpWhiteboardChannel::send(long attendee, const RDSWhiteboardMessage &message)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	std::wstring encoded;
	if (!EncodeWhiteboardMessage(message, &encoded))
		return E_INVALIDARG;
	RDSScopedBStr data(encoded.c_str());
	return data.isValid() ? m_channel->SendData(data.value(), attendee, 0) : E_OUTOFMEMORY;
}

bool RDSRdpWhiteboardChannel::isOpen() const
{
	return m_channel != nullptr;
}

void RDSRdpWhiteboardChannel::close()
{
	if (m_events && m_cookie != 0)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Reset();
	m_channel.Reset();
}
}
