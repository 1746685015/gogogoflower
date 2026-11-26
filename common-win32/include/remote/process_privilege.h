/*
 * File: process_privilege.h
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Expose the current process elevation state to session windows.
 * SPDX-License-Identifier: MIT
 */

#ifndef REMOTE_PROCESS_PRIVILEGE_H_
#define REMOTE_PROCESS_PRIVILEGE_H_

#include <windows.h>

namespace remote
{
DWORD QueryProcessElevation(bool *elevated);
}

#endif // REMOTE_PROCESS_PRIVILEGE_H_
