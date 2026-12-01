/*
 * File: rdp_display_options_channel.cpp
 * Created by: Codex
 * Created on: 2026-12-01
 * Purpose: Bind lightweight display performance toggles to a native RDP virtual channel.
 * SPDX-License-Identifier: MIT
 */

#include "remote/rdp_display_options_channel.h"

#include <wrl/implements.h>

#include <limits>
#include <utility>

#include "remote/scoped_bstr.h"

namespace
{
constexpr wchar_t DISPLAY_OPTIONS_CHANNEL_NAME[] = L"RDSOpt";
constexpr std::wstring_view BATCH_GRANT_PREFIX = L"2G";
constexpr std::wstring_view BATCH_SUBMIT_PREFIX = L"2B";
constexpr std::size_t MAXIMUM_BATCH_UNITS = CONST_MAX_CHANNEL_MESSAGE_SIZE / sizeof(wchar_t);

bool IsBatchText(std::wstring_view text)
{
	return !text.empty() && text.find_first_of(L"\r\n") == std::wstring_view::npos
		&& text.find(L'\0') == std::wstring_view::npos;
}

bool ReadBatchNumber(std::wstring_view text, std::uint64_t *number)
{
	*number = 0;
	for (const auto character : text)
	{
		if (character < L'0' || character > L'9')
			return false;
		const auto digit = static_cast<std::uint64_t>(character - L'0');
		if (*number > ((std::numeric_limits<std::uint64_t>::max)() - digit) / 10)
			return false;
		*number = *number * 10 + digit;
	}
	return *number != 0;
}

class RDSDisplayOptionsChannelEvents final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, _IRDPSessionEvents>
{
public:
	RDSDisplayOptionsChannelEvents(remote::RDSRdpDisplayOptionsChannel::Receive receive,
		remote::RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch)
		: m_receive(std::move(receive))
		, m_receiveBatch(std::move(receiveBatch))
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
			|| FAILED(channel->get_Name(name.receive())) || name.string() != DISPLAY_OPTIONS_CHANNEL_NAME)
		{
			return S_OK;
		}
		const auto units = SysStringLen(args[0].bstrVal);
		if (units == 0 || units > MAXIMUM_BATCH_UNITS)
			return S_OK;
		const std::wstring_view message(args[0].bstrVal, units);
		remote::RDSDisplayOptionOperation operation = remote::RDSDisplayOptionOperation::RestoreWallpaperDisplayOption;
		if (remote::DecodeDisplayOptionMessage(message, &operation))
			m_receive(args[1].lVal, operation);
		else if (m_receiveBatch)
		{
			remote::RDSRdpBatchMessage batch;
			if (remote::DecodeRdpBatchMessage(message, &batch))
				m_receiveBatch(args[1].lVal, std::move(batch));
		}
		return S_OK;
	}

private:
	remote::RDSRdpDisplayOptionsChannel::Receive m_receive;
	remote::RDSRdpDisplayOptionsChannel::ReceiveBatch m_receiveBatch;
};
}

namespace remote
{
bool EncodeDisplayOptionMessage(RDSDisplayOptionOperation operation, std::wstring *encoded)
{
	if (encoded == nullptr)
		return false;
	switch (operation)
	{
	case RDSDisplayOptionOperation::RestoreWallpaperDisplayOption:
		*encoded = L"1W0";
		return true;
	case RDSDisplayOptionOperation::HideWallpaperDisplayOption:
		*encoded = L"1W1";
		return true;
	case RDSDisplayOptionOperation::WallpaperFailedDisplayOption:
		*encoded = L"1WE";
		return true;
	case RDSDisplayOptionOperation::QualityFastDisplayOption:
		*encoded = L"1Q0";
		return true;
	case RDSDisplayOptionOperation::QualityBalancedDisplayOption:
		*encoded = L"1Q1";
		return true;
	case RDSDisplayOptionOperation::QualityCrispDisplayOption:
		*encoded = L"1Q2";
		return true;
	case RDSDisplayOptionOperation::HostCursorArrowDisplayOption:
		*encoded = L"1C0";
		return true;
	case RDSDisplayOptionOperation::HostCursorIBeamDisplayOption:
		*encoded = L"1C1";
		return true;
	case RDSDisplayOptionOperation::HostCursorHandDisplayOption:
		*encoded = L"1C2";
		return true;
	case RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption:
		*encoded = L"1C3";
		return true;
	case RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption:
		*encoded = L"1C4";
		return true;
	case RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption:
		*encoded = L"1C5";
		return true;
	case RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption:
		*encoded = L"1C6";
		return true;
	case RDSDisplayOptionOperation::HostCursorOtherDisplayOption:
		*encoded = L"1C7";
		return true;
	case RDSDisplayOptionOperation::ShowHostCursorDisplayOption:
		*encoded = L"1H0";
		return true;
	case RDSDisplayOptionOperation::HideHostCursorDisplayOption:
		*encoded = L"1H1";
		return true;
	case RDSDisplayOptionOperation::HostCursorWaitDisplayOption:
		*encoded = L"1C8";
		return true;
	case RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption:
		*encoded = L"1C9";
		return true;
	case RDSDisplayOptionOperation::HostCursorCrossDisplayOption:
		*encoded = L"1CA";
		return true;
	default:
		return false;
	}
}

bool DecodeDisplayOptionMessage(std::wstring_view encoded, RDSDisplayOptionOperation *operation)
{
	if (operation == nullptr)
		return false;
	if (encoded == L"1W0")
	{
		*operation = RDSDisplayOptionOperation::RestoreWallpaperDisplayOption;
		return true;
	}
	if (encoded == L"1W1")
	{
		*operation = RDSDisplayOptionOperation::HideWallpaperDisplayOption;
		return true;
	}
	if (encoded == L"1WE")
	{
		*operation = RDSDisplayOptionOperation::WallpaperFailedDisplayOption;
		return true;
	}
	if (encoded == L"1Q0")
	{
		*operation = RDSDisplayOptionOperation::QualityFastDisplayOption;
		return true;
	}
	if (encoded == L"1Q1")
	{
		*operation = RDSDisplayOptionOperation::QualityBalancedDisplayOption;
		return true;
	}
	if (encoded == L"1Q2")
	{
		*operation = RDSDisplayOptionOperation::QualityCrispDisplayOption;
		return true;
	}
	if (encoded == L"1C0")
	{
		*operation = RDSDisplayOptionOperation::HostCursorArrowDisplayOption;
		return true;
	}
	if (encoded == L"1C1")
	{
		*operation = RDSDisplayOptionOperation::HostCursorIBeamDisplayOption;
		return true;
	}
	if (encoded == L"1C2")
	{
		*operation = RDSDisplayOptionOperation::HostCursorHandDisplayOption;
		return true;
	}
	if (encoded == L"1C3")
	{
		*operation = RDSDisplayOptionOperation::HostCursorSizeWEDisplayOption;
		return true;
	}
	if (encoded == L"1C4")
	{
		*operation = RDSDisplayOptionOperation::HostCursorSizeNSDisplayOption;
		return true;
	}
	if (encoded == L"1C5")
	{
		*operation = RDSDisplayOptionOperation::HostCursorSizeNWSEDisplayOption;
		return true;
	}
	if (encoded == L"1C6")
	{
		*operation = RDSDisplayOptionOperation::HostCursorSizeNESWDisplayOption;
		return true;
	}
	if (encoded == L"1C7")
	{
		*operation = RDSDisplayOptionOperation::HostCursorOtherDisplayOption;
		return true;
	}
	if (encoded == L"1H0")
	{
		*operation = RDSDisplayOptionOperation::ShowHostCursorDisplayOption;
		return true;
	}
	if (encoded == L"1H1")
	{
		*operation = RDSDisplayOptionOperation::HideHostCursorDisplayOption;
		return true;
	}
	if (encoded == L"1C8")
	{
		*operation = RDSDisplayOptionOperation::HostCursorWaitDisplayOption;
		return true;
	}
	if (encoded == L"1C9")
	{
		*operation = RDSDisplayOptionOperation::HostCursorSizeAllDisplayOption;
		return true;
	}
	if (encoded == L"1CA")
	{
		*operation = RDSDisplayOptionOperation::HostCursorCrossDisplayOption;
		return true;
	}
	return false;
}

bool EncodeRdpBatchMessage(const RDSRdpBatchMessage &message, std::wstring *encoded)
{
	if (encoded == nullptr || message.controlGeneration == 0)
		return false;
	if (message.operation == RDSRdpBatchOperation::GrantRdpBatchOperation)
	{
		if (message.requestId != 0 || !message.command.empty())
			return false;
		*encoded = std::wstring(BATCH_GRANT_PREFIX) + std::to_wstring(message.controlGeneration);
		return true;
	}
	if (message.operation != RDSRdpBatchOperation::SubmitRdpBatchOperation || message.requestId == 0
		|| message.command.size() >= MAXIMUM_BATCH_UNITS || !IsBatchText(message.command))
		return false;
	std::wstring header = std::wstring(BATCH_SUBMIT_PREFIX) + std::to_wstring(message.controlGeneration)
		+ L"\n" + std::to_wstring(message.requestId) + L"\n";
	if (header.size() + message.command.size() > MAXIMUM_BATCH_UNITS)
		return false;
	*encoded = std::move(header) + message.command;
	return true;
}

bool DecodeRdpBatchMessage(std::wstring_view encoded, RDSRdpBatchMessage *message)
{
	if (message == nullptr || encoded.size() > MAXIMUM_BATCH_UNITS)
		return false;
	RDSRdpBatchMessage batch;
	if (encoded.substr(0, BATCH_GRANT_PREFIX.size()) == BATCH_GRANT_PREFIX)
	{
		if (!ReadBatchNumber(encoded.substr(BATCH_GRANT_PREFIX.size()), &batch.controlGeneration))
			return false;
		*message = std::move(batch);
		return true;
	}
	if (encoded.substr(0, BATCH_SUBMIT_PREFIX.size()) != BATCH_SUBMIT_PREFIX)
		return false;
	encoded.remove_prefix(BATCH_SUBMIT_PREFIX.size());
	const auto generationEnd = encoded.find(L'\n');
	if (generationEnd == std::wstring_view::npos
		|| !ReadBatchNumber(encoded.substr(0, generationEnd), &batch.controlGeneration))
		return false;
	encoded.remove_prefix(generationEnd + 1);
	const auto requestEnd = encoded.find(L'\n');
	if (requestEnd == std::wstring_view::npos
		|| !ReadBatchNumber(encoded.substr(0, requestEnd), &batch.requestId)
		|| !IsBatchText(encoded.substr(requestEnd + 1)))
		return false;
	batch.operation = RDSRdpBatchOperation::SubmitRdpBatchOperation;
	batch.command.assign(encoded.substr(requestEnd + 1));
	*message = std::move(batch);
	return true;
}

RDSRdpDisplayOptionsChannel::~RDSRdpDisplayOptionsChannel()
{
	close();
}

HRESULT RDSRdpDisplayOptionsChannel::open(
	IUnknown *owner,
	IRDPSRAPIVirtualChannelManager *manager,
	Receive receive,
	ReceiveBatch receiveBatch)
{
	if (m_channel)
		return S_OK;
	if (owner == nullptr || manager == nullptr || !receive)
		return E_INVALIDARG;
	RDSScopedBStr name(DISPLAY_OPTIONS_CHANNEL_NAME);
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
		auto events = Microsoft::WRL::Make<RDSDisplayOptionsChannelEvents>(std::move(receive), std::move(receiveBatch));
		result = events ? m_events->Advise(events.Get(), &m_cookie) : E_OUTOFMEMORY;
	}
	if (FAILED(result))
		close();
	return result;
}

HRESULT RDSRdpDisplayOptionsChannel::setAccess(long attendee, bool allowed)
{
	return m_channel ? m_channel->SetAccess(attendee, allowed ? CHANNEL_ACCESS_ENUM_SENDRECEIVE : CHANNEL_ACCESS_ENUM_NONE)
		: CO_E_NOTINITIALIZED;
}

HRESULT RDSRdpDisplayOptionsChannel::send(long attendee, RDSDisplayOptionOperation operation)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	std::wstring encoded;
	if (!EncodeDisplayOptionMessage(operation, &encoded))
		return E_INVALIDARG;
	RDSScopedBStr data(encoded.c_str());
	return data.isValid() ? m_channel->SendData(data.value(), attendee, 0) : E_OUTOFMEMORY;
}

HRESULT RDSRdpDisplayOptionsChannel::sendBatch(long attendee, const RDSRdpBatchMessage &message)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	std::wstring encoded;
	if (!EncodeRdpBatchMessage(message, &encoded))
		return E_INVALIDARG;
	RDSScopedBStr data(encoded.c_str());
	return data.isValid() ? m_channel->SendData(data.value(), attendee, 0) : E_OUTOFMEMORY;
}

bool RDSRdpDisplayOptionsChannel::isOpen() const
{
	return m_channel != nullptr;
}

void RDSRdpDisplayOptionsChannel::close()
{
	if (m_events && m_cookie != 0)
		m_events->Unadvise(m_cookie);
	m_cookie = 0;
	m_events.Reset();
	m_channel.Reset();
}
}
