/*
 * File: com_apartment.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Own COM initialization for the current thread.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_COM_APARTMENT_H_
#define REMOTE_COM_APARTMENT_H_

#include <windows.h>

namespace remote
{
class RDSComApartment
{
public:
	explicit RDSComApartment(DWORD concurrencyModel);
	~RDSComApartment();

	HRESULT result() const;
	bool isInitialized() const;

private:
	RDSComApartment(const RDSComApartment &) = delete;
	RDSComApartment &operator=(const RDSComApartment &) = delete;

	HRESULT m_result;
	bool m_shouldUninitialize;
};
}

#endif // REMOTE_COM_APARTMENT_H_
