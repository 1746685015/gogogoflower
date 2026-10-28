/*
 * File: com_apartment.cpp
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Implement scoped COM initialization.
 * SPDX-License-Identifier: MIT
 */

#include "remote/com_apartment.h"

namespace remote
{
RDSComApartment::RDSComApartment(DWORD concurrencyModel)
	: m_result(CoInitializeEx(nullptr, concurrencyModel))
	, m_shouldUninitialize(SUCCEEDED(m_result))
{
}

RDSComApartment::~RDSComApartment()
{
	if (m_shouldUninitialize)
		CoUninitialize();
}

HRESULT RDSComApartment::result() const
{
	return m_result;
}

bool RDSComApartment::isInitialized() const
{
	return SUCCEEDED(m_result);
}
}
