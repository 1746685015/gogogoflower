/*
 * File: file_transfer_history_tests.cpp
 * Created by: Codex
 * Created on: 2026-11-26
 * Purpose: Verify persistent transfer history, concurrent writes, and retention.
 * SPDX-License-Identifier: MIT
 */

#include "remote/file_transfer_history.h"

#include <objbase.h>

#include <algorithm>
#include <iostream>
#include <thread>

namespace
{
struct RDSHistoryFixture
{
	std::wstring path;

	~RDSHistoryFixture()
	{
		if (!path.empty())
			RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str());
	}
};

bool RunChecks(const wchar_t *path)
{
	using namespace remote;
	std::vector<RDSFileTransferRecord> records;
	if (!LoadFileTransferHistory(&records, path) || !records.empty())
		return false;

	const RDSFileJob upload{true, true, L"D:\\临时目录\\演示资料", L"", L""};
	const RDSFileJob download{false, false, L"演示资料\\文字.txt", L"D:\\临时目录", L""};
	const RDSFileProgress success{1, 2048, 2048, RDSFileProgressState::CompletedFileProgressState, {}};
	const RDSFileProgress failure{2, 512, 2048, RDSFileProgressState::FailedFileProgressState, L"not retained"};
	bool uploaded = true;
	std::thread other([&]()
	{
		for (int index = 0; index < 12; ++index)
			uploaded = AppendFileTransferRecord(L"123456789", upload, success, path) && uploaded;
	});
	bool downloaded = true;
	for (int index = 0; index < 12; ++index)
		downloaded = AppendFileTransferRecord(L"987654321", download, failure, path) && downloaded;
	other.join();
	if (!uploaded || !downloaded || AppendFileTransferRecord(L"123456789", upload, {}, path)
		|| !LoadFileTransferHistory(&records, path) || records.size() != 24)
	{
		return false;
	}
	const auto uploads = std::count_if(records.begin(), records.end(), [](const RDSFileTransferRecord &record)
	{
		return record.upload && record.directory && record.completed && record.name == L"演示资料"
			&& record.deviceCode == L"123456789" && record.confirmedBytes == 2048 && record.totalBytes == 2048;
	});
	const auto downloads = std::count_if(records.begin(), records.end(), [](const RDSFileTransferRecord &record)
	{
		return !record.upload && !record.directory && !record.completed && record.name == L"文字.txt"
			&& record.deviceCode == L"987654321" && record.confirmedBytes == 512 && record.totalBytes == 2048;
	});
	if (uploads != 12 || downloads != 12)
		return false;

	for (std::size_t index = 0; index < MAXIMUM_FILE_HISTORY_RECORDS + 1; ++index)
	{
		if (!AppendFileTransferRecord(L"456789123", download, success, path))
			return false;
	}
	return LoadFileTransferHistory(&records, path) && records.size() == MAXIMUM_FILE_HISTORY_RECORDS
		&& std::all_of(records.begin(), records.end(), [](const RDSFileTransferRecord &record)
		{
			return record.deviceCode == L"456789123" && record.completed;
		})
		&& std::is_sorted(records.begin(), records.end(), [](const RDSFileTransferRecord &first, const RDSFileTransferRecord &second)
		{
			return CompareFileTime(&first.endedAt, &second.endedAt) > 0;
		});
}
}

int main()
{
	GUID id{};
	wchar_t suffix[39]{};
	if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, suffix, static_cast<int>(std::size(suffix))) == 0)
		return 1;
	const RDSHistoryFixture fixture{std::wstring(L"Software\\RemoteDesktopCourseProject\\Tests\\FileHistory") + suffix};
	if (!RunChecks(fixture.path.c_str()))
	{
		std::cerr << "File transfer history did not persist, preserve independent records, or apply the retention limit.\n";
		return 1;
	}
	return 0;
}
