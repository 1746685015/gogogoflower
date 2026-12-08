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
constexpr std::wstring_view TELEMETRY_STATUS_PREFIX = L"3S";
constexpr std::wstring_view TELEMETRY_PROBE_PREFIX = L"3P";
constexpr std::wstring_view TELEMETRY_REPLY_PREFIX = L"3A";
constexpr std::wstring_view TELEMETRY_FOLDER_PREFIX = L"3F";
constexpr std::wstring_view TELEMETRY_CONTROL_POLICY_PREFIX = L"3C";
constexpr std::wstring_view TELEMETRY_SHARED_DISPLAY_PREFIX = L"3M";
constexpr std::size_t MAXIMUM_BATCH_UNITS = CONST_MAX_CHANNEL_MESSAGE_SIZE / sizeof(wchar_t);
constexpr std::size_t MAXIMUM_TELEMETRY_TEXT_UNITS = 96U;

bool IsBatchText(std::wstring_view text)
{
	return !text.empty() && text.find_first_of(L"\r\n") == std::wstring_view::npos
		&& text.find(L'\0') == std::wstring_view::npos;
}

bool ReadUnsignedNumber(std::wstring_view text, std::uint64_t *number)
{
	if (text.empty())
		return false;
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
	return true;
}

bool ReadBatchNumber(std::wstring_view text, std::uint64_t *number)
{
	return ReadUnsignedNumber(text, number) && *number != 0;
}

class RDSDisplayOptionsChannelEvents final : public Microsoft::WRL::RuntimeClass<
	Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, _IRDPSessionEvents>
{
public:
	RDSDisplayOptionsChannelEvents(remote::RDSRdpDisplayOptionsChannel::Receive receive,
		remote::RDSRdpDisplayOptionsChannel::ReceiveBatch receiveBatch,
		remote::RDSRdpDisplayOptionsChannel::ReceiveTelemetry receiveTelemetry)
		: m_receive(std::move(receive))
		, m_receiveBatch(std::move(receiveBatch))
		, m_receiveTelemetry(std::move(receiveTelemetry))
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
		else if (m_receiveTelemetry && !message.empty() && message[0] == L'3')
		{
			remote::RDSDisplayTelemetryMessage telemetry;
			if (remote::DecodeDisplayTelemetryMessage(message, &telemetry))
				m_receiveTelemetry(args[1].lVal, std::move(telemetry));
		}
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
	remote::RDSRdpDisplayOptionsChannel::ReceiveTelemetry m_receiveTelemetry;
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
	case RDSDisplayOptionOperation::ViewerLegacyDisplayOption:
		*encoded = L"1V0";
		return true;
	case RDSDisplayOptionOperation::ViewerModernDisplayOption:
		*encoded = L"1V1";
		return true;
	case RDSDisplayOptionOperation::CycleSharedDisplayOption:
		*encoded = L"1M0";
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
	if (encoded == L"1V0")
	{
		*operation = RDSDisplayOptionOperation::ViewerLegacyDisplayOption;
		return true;
	}
	if (encoded == L"1V1")
	{
		*operation = RDSDisplayOptionOperation::ViewerModernDisplayOption;
		return true;
	}
	if (encoded == L"1M0")
	{
		*operation = RDSDisplayOptionOperation::CycleSharedDisplayOption;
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

bool EncodeDisplayTelemetryMessage(const RDSDisplayTelemetryMessage &message, std::wstring *encoded)
{
	if (encoded == nullptr)
		return false;
	switch (message.operation)
	{
	case RDSDisplayTelemetryOperation::HostStatusDisplayTelemetry:
		if ((message.colorDepth != 8 && message.colorDepth != 16 && message.colorDepth != 24 && message.colorDepth != 32)
			|| message.qualityMode < 0 || message.qualityMode > 2)
		{
			return false;
		}
		*encoded = std::wstring(TELEMETRY_STATUS_PREFIX)
			+ (message.modernCapture ? L"1," : L"0,")
			+ (message.pacingSupported ? L"1," : L"0,")
			+ std::to_wstring(message.colorDepth) + L","
			+ (message.animationsSuppressed ? L"1," : L"0,")
			+ std::to_wstring(message.qualityMode) + L","
			+ (message.mirrorCursorSupported ? L"1" : L"0");
		return true;
	case RDSDisplayTelemetryOperation::LatencyProbeDisplayTelemetry:
		if (message.sequence == 0)
			return false;
		*encoded = std::wstring(TELEMETRY_PROBE_PREFIX) + std::to_wstring(message.sequence);
		if (message.clientLagMs > 0)
			*encoded += L"," + std::to_wstring(message.clientLagMs);
		return true;
	case RDSDisplayTelemetryOperation::LatencyReplyDisplayTelemetry:
		if (message.sequence == 0)
			return false;
		*encoded = std::wstring(TELEMETRY_REPLY_PREFIX)
			+ std::to_wstring(message.sequence) + L","
			+ std::to_wstring(message.hostQueueMs) + L","
			+ std::to_wstring(message.hostPendingKb);
		return true;
	case RDSDisplayTelemetryOperation::ReceiveFolderDisplayTelemetry:
		if (message.text.size() > MAXIMUM_TELEMETRY_TEXT_UNITS || !IsBatchText(message.text))
			return false;
		*encoded = std::wstring(TELEMETRY_FOLDER_PREFIX) + message.text;
		return true;
	case RDSDisplayTelemetryOperation::ControlPolicyDisplayTelemetry:
		*encoded = std::wstring(TELEMETRY_CONTROL_POLICY_PREFIX)
			+ (message.requireControlApproval ? L"1," : L"0,")
			+ (message.controlOccupied ? L"1" : L"0");
		return true;
	case RDSDisplayTelemetryOperation::SharedDisplayStatusDisplayTelemetry:
		if (message.text.size() > MAXIMUM_TELEMETRY_TEXT_UNITS || !IsBatchText(message.text))
			return false;
		*encoded = std::wstring(TELEMETRY_SHARED_DISPLAY_PREFIX) + message.text;
		return true;
	default:
		return false;
	}
}

bool DecodeDisplayTelemetryMessage(std::wstring_view encoded, RDSDisplayTelemetryMessage *message)
{
	if (message == nullptr || encoded.size() < 3 || encoded.size() > MAXIMUM_BATCH_UNITS)
		return false;
	auto nextField = [](std::wstring_view &remaining, std::wstring_view *field)
	{
		if (remaining.empty())
			return false;
		const std::size_t comma = remaining.find(L',');
		if (comma == std::wstring_view::npos)
		{
			*field = remaining;
			remaining = {};
			return true;
		}
		*field = remaining.substr(0, comma);
		remaining.remove_prefix(comma + 1);
		return !remaining.empty();
	};
	RDSDisplayTelemetryMessage parsed;
	if (encoded.substr(0, TELEMETRY_STATUS_PREFIX.size()) == TELEMETRY_STATUS_PREFIX)
	{
		std::wstring_view rest = encoded.substr(TELEMETRY_STATUS_PREFIX.size());
		std::wstring_view fields[6];
		for (auto &field : fields)
		{
			if (!nextField(rest, &field))
				return false;
		}
		if (!rest.empty())
			return false;
		std::uint64_t values[6] = {};
		for (std::size_t i = 0; i < 6; ++i)
		{
			if (!ReadUnsignedNumber(fields[i], &values[i]))
				return false;
		}
		if (values[0] > 1 || values[1] > 1 || values[3] > 1 || values[4] > 2 || values[5] > 1
			|| (values[2] != 8 && values[2] != 16 && values[2] != 24 && values[2] != 32))
		{
			return false;
		}
		parsed.operation = RDSDisplayTelemetryOperation::HostStatusDisplayTelemetry;
		parsed.modernCapture = values[0] != 0;
		parsed.pacingSupported = values[1] != 0;
		parsed.colorDepth = static_cast<long>(values[2]);
		parsed.animationsSuppressed = values[3] != 0;
		parsed.qualityMode = static_cast<long>(values[4]);
		parsed.mirrorCursorSupported = values[5] != 0;
		*message = std::move(parsed);
		return true;
	}
	if (encoded.substr(0, TELEMETRY_PROBE_PREFIX.size()) == TELEMETRY_PROBE_PREFIX)
	{
		std::wstring_view rest = encoded.substr(TELEMETRY_PROBE_PREFIX.size());
		std::wstring_view f0;
		if (!nextField(rest, &f0) || !ReadBatchNumber(f0, &parsed.sequence))
			return false;
		if (!rest.empty())
		{
			std::wstring_view f1;
			if (!nextField(rest, &f1) || !rest.empty()
				|| !ReadUnsignedNumber(f1, &parsed.clientLagMs)
				|| parsed.clientLagMs > 60000ULL)
			{
				return false;
			}
		}
		parsed.operation = RDSDisplayTelemetryOperation::LatencyProbeDisplayTelemetry;
		*message = std::move(parsed);
		return true;
	}
	if (encoded.substr(0, TELEMETRY_REPLY_PREFIX.size()) == TELEMETRY_REPLY_PREFIX)
	{
		std::wstring_view rest = encoded.substr(TELEMETRY_REPLY_PREFIX.size());
		std::wstring_view f0;
		std::wstring_view f1;
		std::wstring_view f2;
		if (!nextField(rest, &f0) || !nextField(rest, &f1) || !nextField(rest, &f2) || !rest.empty()
			|| !ReadBatchNumber(f0, &parsed.sequence)
			|| !ReadUnsignedNumber(f1, &parsed.hostQueueMs)
			|| !ReadUnsignedNumber(f2, &parsed.hostPendingKb))
		{
			return false;
		}
		parsed.operation = RDSDisplayTelemetryOperation::LatencyReplyDisplayTelemetry;
		*message = std::move(parsed);
		return true;
	}
	if (encoded.substr(0, TELEMETRY_FOLDER_PREFIX.size()) == TELEMETRY_FOLDER_PREFIX)
	{
		const std::wstring_view folder = encoded.substr(TELEMETRY_FOLDER_PREFIX.size());
		if (folder.size() > MAXIMUM_TELEMETRY_TEXT_UNITS || !IsBatchText(folder))
			return false;
		parsed.operation = RDSDisplayTelemetryOperation::ReceiveFolderDisplayTelemetry;
		parsed.text.assign(folder);
		*message = std::move(parsed);
		return true;
	}
	if (encoded.substr(0, TELEMETRY_CONTROL_POLICY_PREFIX.size()) == TELEMETRY_CONTROL_POLICY_PREFIX)
	{
		std::wstring_view rest = encoded.substr(TELEMETRY_CONTROL_POLICY_PREFIX.size());
		std::wstring_view f0;
		std::wstring_view f1;
		std::uint64_t approval = 0;
		std::uint64_t occupied = 0;
		if (!nextField(rest, &f0) || !nextField(rest, &f1) || !rest.empty()
			|| !ReadUnsignedNumber(f0, &approval) || !ReadUnsignedNumber(f1, &occupied)
			|| approval > 1 || occupied > 1)
		{
			return false;
		}
		parsed.operation = RDSDisplayTelemetryOperation::ControlPolicyDisplayTelemetry;
		parsed.requireControlApproval = approval != 0;
		parsed.controlOccupied = occupied != 0;
		*message = std::move(parsed);
		return true;
	}
	if (encoded.substr(0, TELEMETRY_SHARED_DISPLAY_PREFIX.size()) == TELEMETRY_SHARED_DISPLAY_PREFIX)
	{
		const std::wstring_view display = encoded.substr(TELEMETRY_SHARED_DISPLAY_PREFIX.size());
		if (display.size() > MAXIMUM_TELEMETRY_TEXT_UNITS || !IsBatchText(display))
			return false;
		parsed.operation = RDSDisplayTelemetryOperation::SharedDisplayStatusDisplayTelemetry;
		parsed.text.assign(display);
		*message = std::move(parsed);
		return true;
	}
	return false;
}

RDSRdpDisplayOptionsChannel::~RDSRdpDisplayOptionsChannel()
{
	close();
}

HRESULT RDSRdpDisplayOptionsChannel::open(
	IUnknown *owner,
	IRDPSRAPIVirtualChannelManager *manager,
	Receive receive,
	ReceiveBatch receiveBatch,
	ReceiveTelemetry receiveTelemetry)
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
		result = manager->CreateVirtualChannel(name.value(), CHANNEL_PRIORITY_HI, CHANNEL_FLAGS_LEGACY, m_channel.GetAddressOf());
	if (SUCCEEDED(result))
	{
		auto events = Microsoft::WRL::Make<RDSDisplayOptionsChannelEvents>(
			std::move(receive), std::move(receiveBatch), std::move(receiveTelemetry));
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

HRESULT RDSRdpDisplayOptionsChannel::sendTelemetry(long attendee, const RDSDisplayTelemetryMessage &message)
{
	if (!m_channel)
		return CO_E_NOTINITIALIZED;
	std::wstring encoded;
	if (!EncodeDisplayTelemetryMessage(message, &encoded))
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
