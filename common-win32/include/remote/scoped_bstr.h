/*
 * File: scoped_bstr.h
 * Created by: Codex
 * Created on: 2026-10-28
 * Purpose: Manage BSTR ownership at COM boundaries.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_SCOPED_BSTR_H_
#define REMOTE_SCOPED_BSTR_H_

#include <windows.h>
#include <oleauto.h>

#include <string>

namespace remote
{
class RDSScopedBStr
{
public:
	RDSScopedBStr();
	explicit RDSScopedBStr(const wchar_t *value);
	~RDSScopedBStr();

	BSTR value() const;
	BSTR *receive();
	bool isValid() const;
	std::wstring string() const;

private:
	RDSScopedBStr(const RDSScopedBStr &) = delete;
	RDSScopedBStr &operator=(const RDSScopedBStr &) = delete;

	void clear();

	BSTR m_value;
};
}

#endif // REMOTE_SCOPED_BSTR_H_
