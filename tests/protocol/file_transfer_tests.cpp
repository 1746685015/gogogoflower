/*
 * File: file_transfer_tests.cpp
 * Created by: Codex
 * Created on: 2026-10-31
 * Purpose: Verify chunk validation, SHA-256 commit, resume, corruption, and cancellation.
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "remote/file_transfer.h"

namespace
{
std::wstring TemporaryPath(const wchar_t *suffix)
{
	wchar_t directory[MAX_PATH] = {};
	if (GetTempPathW(MAX_PATH, directory) == 0)
		return std::wstring();
	return std::wstring(directory)
		+ L"rds-file-transfer-"
		+ std::to_wstring(GetCurrentProcessId())
		+ L"-"
		+ suffix;
}

bool WriteBytes(const std::wstring &path, const std::vector<std::uint8_t> &bytes)
{
	HANDLE file = CreateFileW(
		path.c_str(),
		GENERIC_WRITE,
		0,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL,
		nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	DWORD bytesWritten = 0;
	const bool success = WriteFile(
		file,
		bytes.data(),
		static_cast<DWORD>(bytes.size()),
		&bytesWritten,
		nullptr) != FALSE
		&& bytesWritten == bytes.size();
	CloseHandle(file);
	return success;
}

bool TransferRemaining(
	remote::RDSFileSource *source,
	remote::RDSFileSink *sink)
{
	while (sink->confirmedOffset() < source->offer().fileSize)
	{
		remote::RDSFileChunk chunk;
		if (FAILED(source->readChunk(
			sink->confirmedOffset(),
			4096,
			&chunk)))
			return false;
		if (FAILED(sink->writeChunk(chunk)))
			return false;
	}
	return true;
}

bool SameFileHash(const std::wstring &first, const std::wstring &second)
{
	remote::RDSSha256Digest firstHash = {};
	remote::RDSSha256Digest secondHash = {};
	std::uint64_t firstSize = 0;
	std::uint64_t secondSize = 0;
	return SUCCEEDED(remote::ComputeFileSha256(first, &firstHash, &firstSize))
		&& SUCCEEDED(remote::ComputeFileSha256(second, &secondHash, &secondSize))
		&& firstSize == secondSize
		&& firstHash == secondHash;
}

bool TestVerifiedTransferAndDuplicateChunk()
{
	const std::wstring sourcePath = TemporaryPath(L"source.bin");
	const std::wstring targetPath = TemporaryPath(L"target.bin");
	std::vector<std::uint8_t> bytes(200000);
	for (std::size_t index = 0; index < bytes.size(); ++index)
		bytes[index] = static_cast<std::uint8_t>((index * 31U) & 0xFFU);
	if (!WriteBytes(sourcePath, bytes))
		return false;

	remote::RDSFileSource source;
	remote::RDSFileSink sink;
	if (FAILED(source.open(sourcePath))
		|| FAILED(sink.prepare(targetPath, source.offer(), false, true)))
		return false;
	remote::RDSFileChunk firstChunk;
	if (FAILED(source.readChunk(0, 4096, &firstChunk))
		|| FAILED(sink.writeChunk(firstChunk))
		|| sink.writeChunk(firstChunk) != S_FALSE
		|| !TransferRemaining(&source, &sink)
		|| FAILED(sink.finalize()))
		return false;
	const bool success = SameFileHash(sourcePath, targetPath);
	DeleteFileW(sourcePath.c_str());
	DeleteFileW(targetPath.c_str());
	return success;
}

bool TestResumeAndInvalidOffset()
{
	const std::wstring sourcePath = TemporaryPath(L"resume-source.bin");
	const std::wstring targetPath = TemporaryPath(L"resume-target.bin");
	std::vector<std::uint8_t> bytes(50000, 0x5A);
	if (!WriteBytes(sourcePath, bytes))
		return false;
	remote::RDSFileSource source;
	if (FAILED(source.open(sourcePath)))
		return false;

	std::uint64_t resumeOffset = 0;
	{
		remote::RDSFileSink sink;
		if (FAILED(sink.prepare(targetPath, source.offer(), false, true)))
			return false;
		remote::RDSFileChunk chunk;
		if (FAILED(source.readChunk(0, 8192, &chunk))
			|| FAILED(sink.writeChunk(chunk)))
			return false;
		resumeOffset = sink.confirmedOffset();
		chunk.offset = resumeOffset + 1;
		if (sink.writeChunk(chunk) != HRESULT_FROM_WIN32(ERROR_INVALID_DATA))
			return false;
		sink.cancel(true);
	}

	remote::RDSFileSink resumed;
	if (FAILED(resumed.prepare(targetPath, source.offer(), true, true))
		|| resumed.confirmedOffset() != resumeOffset
		|| !TransferRemaining(&source, &resumed)
		|| FAILED(resumed.finalize()))
		return false;
	const bool success = SameFileHash(sourcePath, targetPath);
	DeleteFileW(sourcePath.c_str());
	DeleteFileW(targetPath.c_str());
	return success;
}

bool TestCorruptionAndCancellation()
{
	const std::wstring sourcePath = TemporaryPath(L"corrupt-source.bin");
	const std::wstring targetPath = TemporaryPath(L"corrupt-target.bin");
	std::vector<std::uint8_t> bytes(12000, 0x3C);
	if (!WriteBytes(sourcePath, bytes))
		return false;
	remote::RDSFileSource source;
	remote::RDSFileSink sink;
	if (FAILED(source.open(sourcePath))
		|| FAILED(sink.prepare(targetPath, source.offer(), false, true)))
		return false;
	while (sink.confirmedOffset() < source.offer().fileSize)
	{
		remote::RDSFileChunk chunk;
		if (FAILED(source.readChunk(sink.confirmedOffset(), 4096, &chunk)))
			return false;
		if (chunk.offset == 0)
			chunk.data[0] ^= 0xFFU;
		if (FAILED(sink.writeChunk(chunk)))
			return false;
	}
	if (sink.finalize() != HRESULT_FROM_WIN32(ERROR_CRC))
		return false;
	const std::wstring partialPath = sink.partialPath();
	sink.cancel(false);
	const bool success = GetFileAttributesW(partialPath.c_str()) == INVALID_FILE_ATTRIBUTES;
	DeleteFileW(sourcePath.c_str());
	DeleteFileW(targetPath.c_str());
	return success;
}

bool TestResumeMetadataRejectsDifferentOffer()
{
	const std::wstring firstPath = TemporaryPath(L"metadata-first.bin");
	const std::wstring secondPath = TemporaryPath(L"metadata-second.bin");
	const std::wstring targetPath = TemporaryPath(L"metadata-target.bin");
	if (!WriteBytes(firstPath, std::vector<std::uint8_t>(12000, 0x11))
		|| !WriteBytes(secondPath, std::vector<std::uint8_t>(12000, 0x22)))
		return false;
	remote::RDSFileSource firstSource;
	remote::RDSFileSource secondSource;
	if (FAILED(firstSource.open(firstPath)) || FAILED(secondSource.open(secondPath)))
		return false;
	{
		remote::RDSFileSink partial;
		remote::RDSFileChunk chunk;
		if (FAILED(partial.prepare(targetPath, firstSource.offer(), true, true))
			|| FAILED(firstSource.readChunk(0, 4096, &chunk))
			|| FAILED(partial.writeChunk(chunk)))
			return false;
		partial.cancel(true);
	}
	remote::RDSFileSink replacement;
	const bool success = SUCCEEDED(replacement.prepare(
			targetPath,
			secondSource.offer(),
			true,
			true))
		&& replacement.confirmedOffset() == 0
		&& TransferRemaining(&secondSource, &replacement)
		&& SUCCEEDED(replacement.finalize())
		&& SameFileHash(secondPath, targetPath);
	DeleteFileW(firstPath.c_str());
	DeleteFileW(secondPath.c_str());
	DeleteFileW(targetPath.c_str());
	return success;
}

bool TestEmptyFile()
{
	const std::wstring sourcePath = TemporaryPath(L"empty-source.bin");
	const std::wstring targetPath = TemporaryPath(L"empty-target.bin");
	if (!WriteBytes(sourcePath, {}))
		return false;
	remote::RDSFileSource source;
	remote::RDSFileSink sink;
	const bool success = SUCCEEDED(source.open(sourcePath))
		&& source.offer().fileSize == 0
		&& SUCCEEDED(sink.prepare(targetPath, source.offer(), false, true))
		&& SUCCEEDED(sink.finalize())
		&& SameFileHash(sourcePath, targetPath);
	DeleteFileW(sourcePath.c_str());
	DeleteFileW(targetPath.c_str());
	return success;
}

bool TestUnavailableTargetPath()
{
	const std::wstring sourcePath = TemporaryPath(L"unavailable-source.bin");
	const std::wstring targetPath = TemporaryPath(L"missing-directory\\target.bin");
	if (!WriteBytes(sourcePath, std::vector<std::uint8_t>(16, 0x7E)))
		return false;
	remote::RDSFileSource source;
	remote::RDSFileSink sink;
	const bool rejected = SUCCEEDED(source.open(sourcePath))
		&& FAILED(sink.prepare(targetPath, source.offer(), true, true));
	DeleteFileW(sourcePath.c_str());
	return rejected;
}

bool TestTargetAppearingBeforeCommit()
{
	const std::wstring sourcePath = TemporaryPath(L"commit-source.bin");
	const std::wstring targetPath = TemporaryPath(L"commit-target.bin");
	const std::vector<std::uint8_t> originalBytes(12000, 0x31);
	if (!WriteBytes(sourcePath, originalBytes))
		return false;
	DeleteFileW(targetPath.c_str());
	remote::RDSFileSource source;
	remote::RDSFileSink sink;
	if (FAILED(source.open(sourcePath))
		|| FAILED(sink.prepare(targetPath, source.offer(), false, false))
		|| !TransferRemaining(&source, &sink))
		return false;
	const std::vector<std::uint8_t> competingBytes(31, 0x42);
	if (!WriteBytes(targetPath, competingBytes) || SUCCEEDED(sink.finalize()))
		return false;
	remote::RDSFileSource competing;
	if (FAILED(competing.open(targetPath)) || competing.offer().fileSize != competingBytes.size())
		return false;
	remote::RDSFileChunk chunk;
	if (FAILED(competing.readChunk(0, 4096, &chunk)) || chunk.data != competingBytes)
		return false;
	sink.cancel(true);
	if (FAILED(sink.prepare(targetPath, source.offer(), true, true))
		|| sink.confirmedOffset() != originalBytes.size()
		|| FAILED(sink.finalize()) || !SameFileHash(sourcePath, targetPath))
		return false;
	DeleteFileW(sourcePath.c_str());
	DeleteFileW(targetPath.c_str());
	return true;
}
}

int main()
{
	for (const auto &name : {std::wstring(), std::wstring(L".. "), std::wstring(L"safe.txt."),
		std::wstring(L"NUL.txt"), std::wstring(L"con"), std::wstring(L"LPT9.log"), std::wstring(L"COM\xB9.txt"),
		std::wstring(L"file\0suffix", 11), std::wstring(L"line\nname")})
	{
		if (remote::IsSafeTransferFileName(name))
		{
			std::cerr << "Unsafe Windows filename was accepted.\n";
			return 2;
		}
	}
	if (!remote::IsSafeTransferFileName(L".gitignore") || !remote::IsSafeTransferFileName(L"COM10.log")
		|| !remote::IsSafeTransferFileName(L"report.txt"))
	{
		return 2;
	}
	if (!TestVerifiedTransferAndDuplicateChunk())
	{
		std::cerr << "Verified transfer or duplicate-chunk test failed.\n";
		return 1;
	}
	if (!TestResumeAndInvalidOffset())
	{
		std::cerr << "Resume or invalid-offset test failed.\n";
		return 2;
	}
	if (!TestCorruptionAndCancellation())
	{
		std::cerr << "Corruption or cancellation test failed.\n";
		return 3;
	}
	if (!TestEmptyFile())
	{
		std::cerr << "Empty-file test failed.\n";
		return 4;
	}
	if (!TestResumeMetadataRejectsDifferentOffer())
	{
		std::cerr << "Resume metadata mismatch test failed.\n";
		return 5;
	}
	if (!TestUnavailableTargetPath())
	{
		std::cerr << "Unavailable target path test failed.\n";
		return 6;
	}
	if (!TestTargetAppearingBeforeCommit())
	{
		std::cerr << "Concurrent target creation or approved overwrite test failed.\n";
		return 7;
	}
	std::cout << "File transfer tests passed.\n";
	return 0;
}
