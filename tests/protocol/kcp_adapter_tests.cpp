/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Verify KCP byte-stream integrity, loss recovery, bounds, and
 *          single-owner enforcement without relying on a real network.
 */

#include "remote/kcp_adapter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <thread>
#include <vector>

namespace
{

bool ForwardDatagrams(
	remote::RDSKcpAdapter *source,
	remote::RDSKcpAdapter *destination,
	std::uint64_t *packetNumber,
	std::size_t *maximumDatagramSize)
{
	std::vector<std::vector<std::uint8_t>> delayed;
	std::vector<std::uint8_t> datagram;
	while (source->takeOutputDatagram(&datagram))
	{
		*maximumDatagramSize = (std::max)(*maximumDatagramSize, datagram.size());
		++(*packetNumber);
		if ((*packetNumber % 7U) == 0U)
		{
			datagram.clear();
			continue;
		}
		if ((*packetNumber % 11U) == 0U)
		{
			delayed.push_back(std::move(datagram));
			datagram.clear();
			continue;
		}
		if (destination->inputDatagram(datagram.data(), datagram.size())
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
			return false;
		datagram.clear();
	}

	for (auto iterator = delayed.rbegin(); iterator != delayed.rend(); ++iterator)
	{
		if (destination->inputDatagram(iterator->data(), iterator->size())
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
			return false;
	}
	return true;
}

bool ReadAvailableBytes(
	remote::RDSKcpAdapter *adapter,
	std::mt19937 *random,
	std::vector<std::uint8_t> *received)
{
	std::array<std::uint8_t, 257> buffer{};
	for (;;)
	{
		const std::size_t capacity = 1U + ((*random)() % buffer.size());
		std::size_t bytesRead = 0;
		const remote::RDSKcpAdapterResult result = adapter->read(
			buffer.data(),
			capacity,
			&bytesRead);
		if (result == remote::RDSKcpAdapterResult::NoDataKcpAdapterResult)
			return true;
		if (result != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
			|| bytesRead == 0 || bytesRead > capacity)
			return false;
		received->insert(received->end(), buffer.begin(), buffer.begin() + bytesRead);
	}
}

bool TestLossyByteStream()
{
	constexpr std::uint32_t CONVERSATION_ID = 0x1234ABCDU;
	remote::RDSKcpAdapter first(CONVERSATION_ID);
	remote::RDSKcpAdapter second(CONVERSATION_ID);
	if (!first.isReady() || !second.isReady())
		return false;

	std::mt19937 random(0xC0FFEEU);
	std::vector<std::uint8_t> expected(48U * 1024U);
	for (std::uint8_t &value : expected)
		value = static_cast<std::uint8_t>(random() & 0xFFU);

	std::size_t writeOffset = 0;
	while (writeOffset < expected.size())
	{
		const std::size_t requested = 1U + (random() % 3000U);
		const std::size_t length = (std::min)(requested, expected.size() - writeOffset);
		if (first.write(expected.data() + writeOffset, length)
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
			return false;
		writeOffset += length;
	}

	std::uint64_t firstPacketNumber = 0;
	std::uint64_t secondPacketNumber = 0;
	std::size_t maximumDatagramSize = 0;
	std::vector<std::uint8_t> received;
	for (std::uint32_t now = 0; now <= 30000U; now += 5U)
	{
		if (first.update(now)
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
			|| !ForwardDatagrams(
				&first,
				&second,
				&firstPacketNumber,
				&maximumDatagramSize))
			return false;
		if (second.update(now)
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
			|| !ForwardDatagrams(
				&second,
				&first,
				&secondPacketNumber,
				&maximumDatagramSize))
			return false;
		if (!ReadAvailableBytes(&second, &random, &received))
			return false;
		if (received.size() > expected.size())
			return false;
		if (received == expected && first.pendingSendSegmentCount() == 0)
			break;
	}

	return received == expected
		&& maximumDatagramSize <= remote::KCP_MAXIMUM_DATAGRAM_SIZE
		&& first.pendingOutputDatagramCount() == 0
		&& second.pendingOutputDatagramCount() == 0;
}

bool TestConversationIsolation()
{
	const std::array<std::uint8_t, 4> payload = {'t', 'e', 's', 't'};
	remote::RDSKcpAdapter sender(10U);
	remote::RDSKcpAdapter receiver(11U);
	const remote::RDSKcpAdapterResult writeResult =
		sender.write(payload.data(), payload.size());
	sender.update(0);
	const remote::RDSKcpAdapterResult updateResult = sender.update(20);
	if (writeResult != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
		|| updateResult
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
	{
		std::cerr << "Isolation setup results: "
			<< static_cast<int>(writeResult) << ", "
			<< static_cast<int>(updateResult) << "\n";
		return false;
	}

	std::vector<std::uint8_t> datagram;
	if (!sender.takeOutputDatagram(&datagram))
	{
		std::cerr << "Isolation setup emitted no datagram.\n";
		return false;
	}
	const remote::RDSKcpAdapterResult inputResult =
		receiver.inputDatagram(datagram.data(), datagram.size());
	if (inputResult != remote::RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult)
	{
		std::cerr << "Isolation input result: "
			<< static_cast<int>(inputResult)
			<< ", datagram bytes: " << datagram.size() << "\n";
		return false;
	}
	return true;
}

bool TestBoundedOutputQueue()
{
	remote::RDSKcpConfiguration configuration;
	configuration.maximumOutputDatagrams = 1;
	configuration.maximumOutputBytes = remote::KCP_MAXIMUM_DATAGRAM_SIZE;
	configuration.disableCongestionControl = true;
	remote::RDSKcpAdapter adapter(20U, configuration);
	std::vector<std::uint8_t> payload(10U * 1024U, 0x5AU);
	if (!adapter.isReady()
		|| adapter.write(payload.data(), payload.size())
			!= remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
		return false;
	return adapter.update(0)
		== remote::RDSKcpAdapterResult::OutputQueueFullKcpAdapterResult
		&& adapter.pendingOutputDatagramCount() == 1
		&& adapter.pendingOutputByteCount() <= remote::KCP_MAXIMUM_DATAGRAM_SIZE;
}

bool TestSingleOwnerEnforcement()
{
	remote::RDSKcpAdapter adapter(30U);
	remote::RDSKcpAdapterResult result =
		remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	const std::array<std::uint8_t, 1> payload = {1};
	std::thread worker(
		[&adapter, &payload, &result]()
		{
			result = adapter.write(payload.data(), payload.size());
		});
	worker.join();
	return result == remote::RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
}

bool TestAggregatedAcksAndTimeout()
{
	remote::RDSKcpConfiguration configuration;
	configuration.sendWindow = 16;
	remote::RDSKcpAdapter sender(40U, configuration);
	remote::RDSKcpAdapter receiver(40U, configuration);
	std::vector<std::uint8_t> payload(48U * 1024U, 0x42);
	if (sender.write(payload.data(), payload.size()) != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
		|| sender.update(0) != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
		|| sender.pendingOutputDatagramCount() != 10)
	{
		return false;
	}
	std::vector<std::uint8_t> packet;
	while (sender.takeOutputDatagram(&packet))
	{
		if (receiver.inputDatagram(packet.data(), packet.size()) != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult)
			return false;
	}
	receiver.update(10);
	if (!receiver.takeOutputDatagram(&packet) || receiver.pendingOutputDatagramCount() != 0
		|| sender.inputDatagram(packet.data(), packet.size(), 100U) != remote::RDSKcpAdapterResult::SuccessKcpAdapterResult
		|| sender.metrics().congestionWindow != static_cast<std::uint32_t>(configuration.sendWindow)
		|| sender.metrics().smoothedRttMilliseconds != 100 || sender.metrics().retransmissionTimeoutMilliseconds < 200)
	{
		return false;
	}
	sender.update(110);
	sender.update(3000);
	return sender.metrics().congestionWindow == 1 && sender.metrics().timeoutRetransmissions > 0;
}

} // namespace

int main()
{
	if (!TestLossyByteStream())
	{
		std::cerr << "KCP lossy byte-stream test failed.\n";
		return 1;
	}
	if (!TestConversationIsolation())
	{
		std::cerr << "KCP conversation isolation test failed.\n";
		return 1;
	}
	if (!TestBoundedOutputQueue())
	{
		std::cerr << "KCP bounded output queue test failed.\n";
		return 1;
	}
	if (!TestSingleOwnerEnforcement())
	{
		std::cerr << "KCP single-owner test failed.\n";
		return 1;
	}
	if (!TestAggregatedAcksAndTimeout())
	{
		std::cerr << "KCP aggregated ACK growth and timeout recovery test failed.\n";
		return 1;
	}

	std::cout << "KCP adapter tests passed.\n";
	return 0;
}
