/*
 * File: scoped_bstr.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement scoped BSTR ownership.
 * SPDX-License-Identifier: MIT
 */

#include "remote/scoped_bstr.h"

namespace remote
{
RDSScopedBStr::RDSScopedBStr()
	: m_value(nullptr)
{
}

RDSScopedBStr::RDSScopedBStr(const wchar_t *value)
	: m_value(SysAllocString(value))
{
}

RDSScopedBStr::~RDSScopedBStr()
{
	clear();
}

BSTR RDSScopedBStr::value() const
{
	return m_value;
}

BSTR *RDSScopedBStr::receive()
{
	clear();
	return &m_value;
}

bool RDSScopedBStr::isValid() const
{
	return m_value != nullptr;
}

std::wstring RDSScopedBStr::string() const
{
	if (m_value == nullptr)
		return std::wstring();

	return std::wstring(m_value, SysStringLen(m_value));
}

void RDSScopedBStr::clear()
{
	if (m_value == nullptr)
		return;

	SysFreeString(m_value);
	m_value = nullptr;
}
}
