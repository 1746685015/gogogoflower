/*
 * File: invitation_xml.cpp
 * Created by: Codex
 * Created on: 2026-11-14
 * Purpose: Parse bounded RDP invitation XML with DTDs and external resolution disabled.
 * SPDX-License-Identifier: MIT
 */

#include "remote/invitation_xml.h"

#include <msxml6.h>
#include <wrl/client.h>

#include <cwchar>
#include <initializer_list>

namespace
{
using Microsoft::WRL::ComPtr;

HRESULT SetBooleanProperty(IXMLDOMDocument2 *document, const wchar_t *name)
{
	BSTR property = SysAllocString(name);
	if (property == nullptr)
		return E_OUTOFMEMORY;
	VARIANT value;
	VariantInit(&value);
	value.vt = VT_BOOL;
	value.boolVal = VARIANT_TRUE;
	const HRESULT result = document->setProperty(property, value);
	SysFreeString(property);
	return result;
}

HRESULT SelectNodes(IXMLDOMDocument2 *document, const wchar_t *path, IXMLDOMNodeList **nodes)
{
	BSTR query = SysAllocString(path);
	if (query == nullptr)
		return E_OUTOFMEMORY;
	const HRESULT result = document->selectNodes(query, nodes);
	SysFreeString(query);
	return result;
}

HRESULT LoadInvitation(const std::wstring &text, IXMLDOMDocument2 **document)
{
	if (document == nullptr || text.empty() || text.size() > 65536 || text.find(L'\0') != std::wstring::npos)
		return E_INVALIDARG;
	ComPtr<IXMLDOMDocument2> parsed;
	HRESULT result = CoCreateInstance(__uuidof(DOMDocument60), nullptr, CLSCTX_INPROC_SERVER,
		IID_PPV_ARGS(parsed.GetAddressOf()));
	if (FAILED(result))
		return result;
	result = parsed->put_async(VARIANT_FALSE);
	if (SUCCEEDED(result))
		result = parsed->put_resolveExternals(VARIANT_FALSE);
	if (SUCCEEDED(result))
		result = parsed->put_validateOnParse(VARIANT_FALSE);
	if (SUCCEEDED(result))
		result = SetBooleanProperty(parsed.Get(), L"ProhibitDTD");
	if (FAILED(result))
		return result;
	BSTR depthName = SysAllocString(L"MaxElementDepth");
	if (depthName == nullptr)
		return E_OUTOFMEMORY;
	VARIANT depth;
	VariantInit(&depth);
	depth.vt = VT_I4;
	depth.lVal = 16;
	result = parsed->setProperty(depthName, depth);
	SysFreeString(depthName);
	if (FAILED(result))
		return result;
	BSTR xml = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
	if (xml == nullptr)
		return E_OUTOFMEMORY;
	VARIANT_BOOL loaded = VARIANT_FALSE;
	result = parsed->loadXML(xml, &loaded);
	SecureZeroMemory(xml, SysStringLen(xml) * sizeof(wchar_t));
	SysFreeString(xml);
	if (FAILED(result) || loaded != VARIANT_TRUE)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	for (const wchar_t *path : {L"/E", L"/E/A", L"/E/C | /E/A/C",
		L"/E/C/T[@ID='1'] | /E/A/C/T[@ID='1']"})
	{
		ComPtr<IXMLDOMNodeList> matches;
		long count = 0;
		if (FAILED(SelectNodes(parsed.Get(), path, matches.GetAddressOf()))
			|| FAILED(matches->get_length(&count)) || count != 1)
		{
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
	}
	ComPtr<IXMLDOMNodeList> nodes;
	long count = 0;
	if (FAILED(SelectNodes(parsed.Get(), L"//*", nodes.GetAddressOf()))
		|| FAILED(nodes->get_length(&count)) || count > 256)
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	ComPtr<IXMLDOMNodeList> endpoints;
	ComPtr<IXMLDOMNodeList> connectionEndpoints;
	long endpointCount = 0;
	long connectionEndpointCount = 0;
	if (FAILED(SelectNodes(parsed.Get(), L"//L", endpoints.GetAddressOf()))
		|| FAILED(SelectNodes(parsed.Get(), L"/E/C/T/L | /E/A/C/T/L", connectionEndpoints.GetAddressOf()))
		|| FAILED(endpoints->get_length(&endpointCount))
		|| FAILED(connectionEndpoints->get_length(&connectionEndpointCount))
		|| endpointCount != connectionEndpointCount)
	{
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	return parsed.CopyTo(document);
}

HRESULT ReadTcpEndpoint(IXMLDOMDocument2 *document, std::wstring *address, std::uint16_t *port)
{
	ComPtr<IXMLDOMNodeList> ports;
	if (FAILED(SelectNodes(document, L"/E/C/T[@ID='1']/L | /E/A/C/T[@ID='1']/L", ports.GetAddressOf())))
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	long count = 0;
	if (FAILED(ports->get_length(&count)) || count < 1 || count > 32)
		return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	std::uint16_t expected = 0;
	for (long index = 0; index < count; ++index)
	{
		ComPtr<IXMLDOMNode> node;
		ComPtr<IXMLDOMNamedNodeMap> attributes;
		ComPtr<IXMLDOMNode> portAttribute;
		ComPtr<IXMLDOMNode> addressAttribute;
		BSTR portName = SysAllocString(L"P");
		BSTR addressName = SysAllocString(L"N");
		HRESULT result = ports->get_item(index, node.GetAddressOf());
		if (SUCCEEDED(result))
			result = node->get_attributes(attributes.GetAddressOf());
		if (SUCCEEDED(result) && portName != nullptr && addressName != nullptr)
		{
			attributes->getNamedItem(portName, portAttribute.GetAddressOf());
			attributes->getNamedItem(addressName, addressAttribute.GetAddressOf());
		}
		SysFreeString(portName);
		SysFreeString(addressName);
		if (FAILED(result) || !portAttribute || !addressAttribute)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		BSTR text = nullptr;
		BSTR host = nullptr;
		portAttribute->get_text(&text);
		addressAttribute->get_text(&host);
		if (text == nullptr || host == nullptr)
		{
			SysFreeString(text);
			SysFreeString(host);
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
		}
		wchar_t *end = nullptr;
		const unsigned long value = std::wcstoul(text, &end, 10);
		const bool valid = text != end && *end == L'\0' && value > 0 && value <= 65535 && SysStringLen(host) != 0;
		// Windows assigns a separate listener port to each local interface.
		if (valid && (expected == 0 || (address->find(L':') != std::wstring::npos && std::wcschr(host, L':') == nullptr)))
		{
			expected = static_cast<std::uint16_t>(value);
			address->assign(host, SysStringLen(host));
		}
		SysFreeString(text);
		SysFreeString(host);
		if (!valid)
			return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
	}
	*port = expected;
	return S_OK;
}

HRESULT SetAttribute(IXMLDOMElement *element, const wchar_t *name, const std::wstring &text)
{
	BSTR attribute = SysAllocString(name);
	VARIANT value;
	VariantInit(&value);
	value.vt = VT_BSTR;
	value.bstrVal = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
	HRESULT result = E_OUTOFMEMORY;
	if (attribute != nullptr && value.bstrVal != nullptr)
		result = element->setAttribute(attribute, value);
	SysFreeString(attribute);
	VariantClear(&value);
	return result;
}
}

namespace remote
{
HRESULT GetInvitationTcpPort(const std::wstring &invitation, std::uint16_t *port)
{
	if (port == nullptr)
		return E_POINTER;
	*port = 0;
	ComPtr<IXMLDOMDocument2> document;
	const HRESULT result = LoadInvitation(invitation, document.GetAddressOf());
	std::wstring address;
	return FAILED(result) ? result : ReadTcpEndpoint(document.Get(), &address, port);
}

HRESULT GetInvitationTcpEndpoint(
	const std::wstring &invitation,
	std::wstring *address,
	std::uint16_t *port)
{
	if (address == nullptr || port == nullptr)
		return E_POINTER;
	address->clear();
	*port = 0;
	ComPtr<IXMLDOMDocument2> document;
	const HRESULT result = LoadInvitation(invitation, document.GetAddressOf());
	return FAILED(result) ? result : ReadTcpEndpoint(document.Get(), address, port);
}

HRESULT RewriteInvitationForLoopback(
	const std::wstring &invitation,
	std::uint16_t port,
	std::wstring *rewritten)
{
	if (rewritten == nullptr || port == 0)
		return E_INVALIDARG;
	rewritten->clear();
	ComPtr<IXMLDOMDocument2> document;
	HRESULT result = LoadInvitation(invitation, document.GetAddressOf());
	std::uint16_t originalPort = 0;
	std::wstring originalAddress;
	if (SUCCEEDED(result))
		result = ReadTcpEndpoint(document.Get(), &originalAddress, &originalPort);
	if (FAILED(result))
		return result;
	ComPtr<IXMLDOMNodeList> transports;
	result = SelectNodes(document.Get(), L"/E/C/T | /E/A/C/T", transports.GetAddressOf());
	if (FAILED(result))
		return result;
	ComPtr<IXMLDOMNodeList> tcpNodes;
	result = SelectNodes(document.Get(), L"/E/C/T[@ID='1'] | /E/A/C/T[@ID='1']", tcpNodes.GetAddressOf());
	ComPtr<IXMLDOMNode> tcp;
	if (SUCCEEDED(result))
		result = tcpNodes->get_item(0, tcp.GetAddressOf());
	if (FAILED(result))
		return result;
	long count = 0;
	result = transports->get_length(&count);
	if (FAILED(result))
		return result;
	ComPtr<IXMLDOMNode> connection;
	for (long index = count - 1; index >= 0; --index)
	{
		ComPtr<IXMLDOMNode> transport;
		ComPtr<IXMLDOMNode> removed;
		result = transports->get_item(index, transport.GetAddressOf());
		if (SUCCEEDED(result))
			result = transport->get_parentNode(connection.ReleaseAndGetAddressOf());
		if (SUCCEEDED(result))
			result = connection->removeChild(transport.Get(), removed.GetAddressOf());
		if (FAILED(result))
			return result;
	}
	ComPtr<IXMLDOMNodeList> oldEndpoints;
	result = tcp->get_childNodes(oldEndpoints.GetAddressOf());
	if (FAILED(result))
		return result;
	result = oldEndpoints->get_length(&count);
	if (FAILED(result))
		return result;
	for (long index = count - 1; index >= 0; --index)
	{
		ComPtr<IXMLDOMNode> oldEndpoint;
		ComPtr<IXMLDOMNode> removed;
		result = oldEndpoints->get_item(index, oldEndpoint.GetAddressOf());
		if (SUCCEEDED(result))
			result = tcp->removeChild(oldEndpoint.Get(), removed.GetAddressOf());
		if (FAILED(result))
			return result;
	}
	BSTR endpointName = SysAllocString(L"L");
	ComPtr<IXMLDOMElement> transport;
	ComPtr<IXMLDOMElement> endpoint;
	result = endpointName != nullptr ? S_OK : E_OUTOFMEMORY;
	if (SUCCEEDED(result))
		result = tcp.As(&transport);
	if (SUCCEEDED(result))
		result = document->createElement(endpointName, endpoint.GetAddressOf());
	SysFreeString(endpointName);
	if (SUCCEEDED(result))
		result = SetAttribute(endpoint.Get(), L"N", L"127.0.0.1");
	if (SUCCEEDED(result))
		result = SetAttribute(endpoint.Get(), L"P", std::to_wstring(port));
	ComPtr<IXMLDOMNode> appended;
	if (SUCCEEDED(result))
		result = transport->appendChild(endpoint.Get(), appended.GetAddressOf());
	if (SUCCEEDED(result))
		result = connection->appendChild(transport.Get(), appended.ReleaseAndGetAddressOf());
	BSTR output = nullptr;
	if (SUCCEEDED(result))
		result = document->get_xml(&output);
	if (SUCCEEDED(result))
		rewritten->assign(output, SysStringLen(output));
	if (output != nullptr)
		SecureZeroMemory(output, SysStringLen(output) * sizeof(wchar_t));
	SysFreeString(output);
	return result;
}
}
