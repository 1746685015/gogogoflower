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

bool TestRepairAfterOneAckBatch()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpAdapter sender(41U);
	remote::RDSKcpAdapter receiver(41U);
	std::vector<std::uint8_t> payload(2U * remote::KCP_MAXIMUM_DATAGRAM_SIZE, 0x42);
	std::vector<std::uint8_t> packet;
	if (sender.write(payload.data(), payload.size()) != success || sender.update(0) != success
		|| sender.pendingOutputDatagramCount() != 3 || !sender.takeOutputDatagram(&packet))
	{
		return false;
	}
	// Lose the first packet and deliver the two later packets in the same ACK batch.
	while (sender.takeOutputDatagram(&packet))
	{
		if (receiver.inputDatagram(packet.data(), packet.size(), 110U) != success)
			return false;
	}
	if (sender.update(200) != success || sender.pendingOutputDatagramCount() != 0
		|| receiver.update(110) != success || receiver.pendingOutputDatagramCount() != 1
		|| !receiver.takeOutputDatagram(&packet)
		|| sender.inputDatagram(packet.data(), packet.size(), 220U) != success
		|| sender.update(220) != success || sender.pendingOutputDatagramCount() != 1
		|| !sender.takeOutputDatagram(&packet) || sender.metrics().timeoutRetransmissions != 0
		|| receiver.inputDatagram(packet.data(), packet.size(), 330U) != success)
	{
		return false;
	}
	std::mt19937 random(41U);
	std::vector<std::uint8_t> received;
	return ReadAvailableBytes(&receiver, &random, &received) && received == payload;
}

bool TestImmediateFlushEmitsWithoutWaitingForInterval()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpAdapter sender(42U);
	remote::RDSKcpAdapter receiver(42U);
	const std::array<std::uint8_t, 8> firstPayload = {1, 2, 3, 4, 5, 6, 7, 8};
	const std::array<std::uint8_t, 8> secondPayload = {9, 10, 11, 12, 13, 14, 15, 16};
	if (sender.update(100U) != success || receiver.update(100U) != success)
		return false;
	// Writing 1 ms after an update must flush immediately via flush(), without waiting 10 ms.
	if (sender.write(firstPayload.data(), firstPayload.size()) != success
		|| sender.flush(101U) != success
		|| sender.pendingOutputDatagramCount() != 1)
	{
		return false;
	}
	std::vector<std::uint8_t> packet;
	if (!sender.takeOutputDatagram(&packet)
		|| receiver.inputDatagram(packet.data(), packet.size(), 102U) != success)
	{
		return false;
	}
	// Receiver must emit the ACK immediately via flush() 2 ms after its last update.
	if (receiver.flush(102U) != success || receiver.pendingOutputDatagramCount() != 1)
		return false;
	if (!receiver.takeOutputDatagram(&packet)
		|| sender.inputDatagram(packet.data(), packet.size(), 103U) != success
		|| sender.pendingSendSegmentCount() != 0)
	{
		return false;
	}
	// A follow-up write 1 ms later must also flush immediately.
	if (sender.write(secondPayload.data(), secondPayload.size()) != success
		|| sender.flush(104U) != success
		|| sender.pendingOutputDatagramCount() != 1)
	{
		return false;
	}
	return true;
}

bool TestFastRetransmitRecoveryPreventsWindowCollapse()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpAdapter sender(43U);
	remote::RDSKcpAdapter receiver(43U);
	std::vector<std::uint8_t> payload(5U * remote::KCP_MAXIMUM_DATAGRAM_SIZE, 0x33);
	if (sender.write(payload.data(), payload.size()) != success || sender.update(100U) != success)
		return false;

	std::vector<std::vector<std::uint8_t>> datagrams;
	std::vector<std::uint8_t> packet;
	while (sender.takeOutputDatagram(&packet))
		datagrams.push_back(std::move(packet));
	if (datagrams.size() < 5)
		return false;

	// Drop datagram 0 and feed datagrams 1..N individually with immediate per-packet ACKs,
	// reproducing separated ACKs over a relayed WAN link.
	std::size_t fastRetransmits = 0;
	std::vector<std::uint8_t> repairPacket;
	for (std::size_t index = 1; index < datagrams.size(); ++index)
	{
		const std::uint32_t arrival = 130U + static_cast<std::uint32_t>(index);
		if (receiver.inputDatagram(datagrams[index].data(), datagrams[index].size(), arrival) != success
			|| receiver.flush(arrival) != success)
			return false;
		std::vector<std::uint8_t> ack;
		while (receiver.takeOutputDatagram(&ack))
		{
			const std::uint32_t ackArrival = arrival + 30U;
			if (sender.inputDatagram(ack.data(), ack.size(), ackArrival) != success
				|| sender.flush(ackArrival) != success)
				return false;
			std::vector<std::uint8_t> emitted;
			while (sender.takeOutputDatagram(&emitted))
			{
				++fastRetransmits;
				if (repairPacket.empty())
					repairPacket = std::move(emitted);
			}
		}
	}
	// Missing segment must be fast-retransmitted exactly once (not spammed per ACK),
	// and cwnd must stay proportional (3/4 of initial 10 -> 7) instead of collapsing to 2
	// or inflating above prior cwnd on a loss event.
	const std::uint32_t postRecoveryCwnd = sender.metrics().congestionWindow;
	if (fastRetransmits != 1 || repairPacket.empty() || postRecoveryCwnd < 7U || postRecoveryCwnd > 10U)
		return false;
	if (receiver.inputDatagram(repairPacket.data(), repairPacket.size(), 210U) != success)
		return false;
	std::mt19937 random(43U);
	std::vector<std::uint8_t> received;
	return ReadAvailableBytes(&receiver, &random, &received) && received == payload;
}

bool TestWanPacingAndAckCoalescing()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpAdapter sender(44U);
	remote::RDSKcpAdapter receiver(44U);
	std::vector<std::uint8_t> payload(24U * remote::KCP_MAXIMUM_DATAGRAM_SIZE, 0x6A);
	if (sender.write(payload.data(), payload.size()) != success || sender.update(0U) != success)
		return false;

	// Deliver initial flight of 10 segments with a 70 ms WAN RTT.
	std::vector<std::uint8_t> packet;
	std::size_t delivered = 0;
	while (sender.takeOutputDatagram(&packet))
	{
		if (receiver.inputDatagram(packet.data(), packet.size(), 35U) != success)
			return false;
		++delivered;
		// First in-order packet should coalesce ACK until 4 packets or 2 ms delay elapses.
		if (delivered == 1 && receiver.shouldFlushNow(35U))
			return false;
		if (delivered == 4 && !receiver.shouldFlushNow(35U))
			return false;
	}
	if (delivered != 10 || !receiver.shouldFlushNow(37U) || receiver.flush(37U) != success)
		return false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 72U) != success)
			return false;
	}
	// After learning minRtt = 72 ms and initial delivery rate, a single flush must be paced
	// rather than dumping all remaining queued segments in one unpaced burst.
	if (sender.metrics().estimatedBandwidthBytesPerSecond == 0)
		return false;
	if (sender.flush(72U) != success)
		return false;
	const std::size_t pacedBurst = sender.pendingOutputDatagramCount();
	return pacedBurst >= 1 && pacedBurst <= 10;
}

bool TestTinyMouseMovesNeverStallBehindMssCwnd()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpAdapter sender(45U);
	remote::RDSKcpAdapter receiver(45U);
	std::array<std::uint8_t, 24> mouseMove{};
	mouseMove.fill(0x21U);

	// Establish 60 ms WAN RTT first.
	if (sender.write(mouseMove.data(), mouseMove.size()) != success || sender.update(0U) != success)
		return false;
	std::vector<std::uint8_t> packet;
	if (!sender.takeOutputDatagram(&packet)
		|| receiver.inputDatagram(packet.data(), packet.size(), 30U) != success
		|| receiver.flush(30U) != success
		|| !receiver.takeOutputDatagram(&packet)
		|| sender.inputDatagram(packet.data(), packet.size(), 60U) != success)
	{
		return false;
	}

	// Burst 24 tiny mouse moves within one 60 ms RTT (simulating 400 Hz polling).
	// Because total payload is < 600 bytes, NONE may stall behind a 10-segment MSS cwnd.
	std::size_t emitted = 0;
	for (std::uint32_t i = 0; i < 24U; ++i)
	{
		const std::uint32_t now = 62U + i * 2U;
		if (sender.write(mouseMove.data(), mouseMove.size()) != success
			|| !sender.shouldFlushNow(now)
			|| sender.flush(now) != success)
		{
			return false;
		}
		while (sender.takeOutputDatagram(&packet))
			++emitted;
	}
	return emitted == 24U;
}

} // namespace

bool TestZeroWindowFastRecovery()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpConfiguration config;
	config.receiveWindow = 128;
	config.sendWindow = 192;
	remote::RDSKcpAdapter sender(46U, config);
	remote::RDSKcpAdapter receiver(46U, config);

	// Fill receiver's entire 128-segment receive queue without draining so receiver advertises rmt_wnd == 0.
	const std::vector<std::uint8_t> block(16U * 1024U, 0x5A);
	std::uint32_t now = 0U;
	for (int round = 0; round < 64; ++round)
	{
		(void)sender.write(block.data(), block.size());
		if (sender.flush(now) != success)
			return false;
		std::vector<std::uint8_t> packet;
		while (sender.takeOutputDatagram(&packet))
		{
			if (receiver.inputDatagram(packet.data(), packet.size(), now + 2U) != success)
				return false;
		}
		if (receiver.flush(now + 2U) != success)
			return false;
		while (receiver.takeOutputDatagram(&packet))
		{
			if (sender.inputDatagram(packet.data(), packet.size(), now + 4U) != success)
				return false;
		}
		now += 10U;
		if (sender.metrics().remoteWindow == 0)
			break;
	}
	if (sender.metrics().remoteWindow != 0)
		return false;

	// Verify sender zero-window probe triggers within <= 150 ms instead of KCP's default 5000 ms stall.
	if (sender.update(now) != success)
		return false;
	const std::uint32_t nextAt = sender.nextUpdateTime(now);
	if (nextAt - now > 150U)
		return false;
	std::vector<std::uint8_t> probePacket;
	while (sender.takeOutputDatagram(&probePacket))
	{
	}
	if (sender.update(now + 150U) != success)
		return false;
	if (!sender.takeOutputDatagram(&probePacket))
		return false;

	// Drain receiver past half window and verify receiver immediately wants to flush IKCP_CMD_WINS.
	std::vector<std::uint8_t> sink(64U * 1024U);
	std::size_t drained = 0;
	for (int step = 0; step < 64; ++step)
	{
		std::size_t bytes = 0;
		const auto res = receiver.read(sink.data(), sink.size(), &bytes);
		if (res == remote::RDSKcpAdapterResult::NoDataKcpAdapterResult)
			break;
		if (res != success)
			return false;
		drained += bytes;
	}
	if (drained == 0 || !receiver.shouldFlushNow(now + 160U))
		return false;
	if (receiver.flush(now + 160U) != success)
		return false;
	std::vector<std::uint8_t> winsPacket;
	bool deliveredWins = false;
	while (receiver.takeOutputDatagram(&winsPacket))
	{
		if (sender.inputDatagram(winsPacket.data(), winsPacket.size(), now + 162U) != success)
			return false;
		deliveredWins = true;
	}
	return deliveredWins && sender.metrics().remoteWindow > 0;
}

bool TestConsumerAdvertisedWindowBackpressureAndReopen()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpConfiguration config;
	config.receiveWindow = 128;
	config.sendWindow = 192;
	remote::RDSKcpAdapter sender(47U, config);
	remote::RDSKcpAdapter receiver(47U, config);

	// Establish connection with one small packet first.
	const std::vector<std::uint8_t> chunk(4U * 1024U, 0x3C);
	if (sender.write(chunk.data(), chunk.size()) != success || sender.flush(0U) != success)
		return false;
	std::vector<std::uint8_t> packet;
	while (sender.takeOutputDatagram(&packet))
	{
		if (receiver.inputDatagram(packet.data(), packet.size(), 20U) != success)
			return false;
	}

	// Simulate viewer receive queue hitting full capacity while KCP rcv_queue is nearly empty:
	// receiver advertises 0 free segments so sender stops before piling 145 KB into rcv_queue.
	receiver.setAdvertisedReceiveWindowLimit(0U);
	if (receiver.flush(20U) != success)
		return false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 40U) != success)
			return false;
	}
	if (sender.metrics().remoteWindow != 0)
		return false;

	// Verify already-in-flight packets still get accepted while advertised window is capped at 0.
	std::vector<std::uint8_t> drainBuf(16U * 1024U);
	std::size_t readNow = 0;
	std::size_t totalRead = 0;
	while (receiver.read(drainBuf.data(), drainBuf.size(), &readNow) == success)
		totalRead += readNow;
	if (totalRead != chunk.size())
		return false;

	// The first free slot must restart a stopped sender without waiting for its window probe.
	receiver.setAdvertisedReceiveWindowLimit(1U);
	if (!receiver.shouldFlushNow(42U) || receiver.flush(42U) != success)
		return false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 45U) != success)
			return false;
	}
	if (sender.metrics().remoteWindow != 1U)
		return false;
	receiver.setAdvertisedReceiveWindowLimit(1U);
	if (receiver.shouldFlushNow(46U))
		return false;

	// Partially draining the consumer queue (16 free segments) must immediately trigger IKCP_CMD_WINS.
	receiver.setAdvertisedReceiveWindowLimit(16U);
	if (!receiver.shouldFlushNow(50U) || receiver.flush(50U) != success)
		return false;
	bool sawPartialWins = false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 70U) != success)
			return false;
		sawPartialWins = true;
	}
	if (!sawPartialWins || sender.metrics().remoteWindow != 16U)
		return false;

	// A second drain can add useful credit without reaching half the window.
	receiver.setAdvertisedReceiveWindowLimit(24U);
	if (!receiver.shouldFlushNow(65U) || receiver.flush(65U) != success)
		return false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 85U) != success)
			return false;
	}
	if (sender.metrics().remoteWindow != 24U)
		return false;

	// Clearing the limit must proactively reopen back to full 128-segment receive window.
	receiver.setAdvertisedReceiveWindowLimit(std::nullopt);
	if (!receiver.shouldFlushNow(90U) || receiver.flush(90U) != success)
		return false;
	bool sawFullWins = false;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), 110U) != success)
			return false;
		sawFullWins = true;
	}
	return sawFullWins && sender.metrics().remoteWindow == 128U;
}

bool TestLowWindowProactiveReopenWithoutZeroWindow()
{
	const auto success = remote::RDSKcpAdapterResult::SuccessKcpAdapterResult;
	remote::RDSKcpConfiguration config;
	config.receiveWindow = 128;
	config.sendWindow = 192;
	remote::RDSKcpAdapter sender(48U, config);
	remote::RDSKcpAdapter receiver(48U, config);

	// Fill receiver's queue to ~100 segments (unused <= 32, but NOT zero) so ikcp_recv's
	// built-in zero-window recover flag will NOT fire; only our sticky low-window detector can.
	const std::vector<std::uint8_t> block(12U * 1024U, 0x7E);
	std::uint32_t now = 0U;
	for (int round = 0; round < 32; ++round)
	{
		(void)sender.write(block.data(), block.size());
		if (sender.flush(now) != success)
			return false;
		std::vector<std::uint8_t> packet;
		while (sender.takeOutputDatagram(&packet))
		{
			if (receiver.inputDatagram(packet.data(), packet.size(), now + 2U) != success)
				return false;
		}
		if (receiver.flush(now + 2U) != success)
			return false;
		while (receiver.takeOutputDatagram(&packet))
		{
			if (sender.inputDatagram(packet.data(), packet.size(), now + 4U) != success)
				return false;
		}
		now += 10U;
		if (sender.metrics().remoteWindow > 0 && sender.metrics().remoteWindow <= 32U)
			break;
	}
	const auto lowWindow = sender.metrics().remoteWindow;
	if (lowWindow == 0 || lowWindow > 32U)
		return false;

	// Drain one segment at a time. Advertise useful new credit before half of the window has drained.
	std::vector<std::uint8_t> sink(4096U);
	bool triggeredReopen = false;
	for (int step = 0; step < 96; ++step)
	{
		std::size_t bytes = 0;
		const auto res = receiver.read(sink.data(), sink.size(), &bytes);
		if (res == remote::RDSKcpAdapterResult::NoDataKcpAdapterResult)
			break;
		if (res != success)
			return false;
		if (receiver.shouldFlushNow(now + 20U))
		{
			triggeredReopen = true;
			break;
		}
	}
	if (!triggeredReopen || receiver.flush(now + 20U) != success)
		return false;
	std::vector<std::uint8_t> packet;
	while (receiver.takeOutputDatagram(&packet))
	{
		if (sender.inputDatagram(packet.data(), packet.size(), now + 22U) != success)
			return false;
	}
	const auto reopenedWindow = sender.metrics().remoteWindow;
	return reopenedWindow >= lowWindow + 8U && reopenedWindow < 64U;
}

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
	if (!TestRepairAfterOneAckBatch())
	{
		std::cerr << "KCP did not repair the first gap from one ACK batch before a timeout.\n";
		return 1;
	}
	if (!TestImmediateFlushEmitsWithoutWaitingForInterval())
	{
		std::cerr << "KCP immediate flush test failed.\n";
		return 1;
	}
	if (!TestFastRetransmitRecoveryPreventsWindowCollapse())
	{
		std::cerr << "KCP fast-retransmit recovery guard test failed.\n";
		return 1;
	}
	if (!TestWanPacingAndAckCoalescing())
	{
		std::cerr << "KCP WAN pacing and ACK coalescing test failed.\n";
		return 1;
	}
	if (!TestTinyMouseMovesNeverStallBehindMssCwnd())
	{
		std::cerr << "KCP tiny mouse-move interactive flow test failed.\n";
		return 1;
	}
	if (!TestZeroWindowFastRecovery())
	{
		std::cerr << "KCP zero-window fast recovery test failed.\n";
		return 1;
	}
	if (!TestConsumerAdvertisedWindowBackpressureAndReopen())
	{
		std::cerr << "KCP consumer advertised receive-window backpressure test failed.\n";
		return 1;
	}
	if (!TestLowWindowProactiveReopenWithoutZeroWindow())
	{
		std::cerr << "KCP low-window proactive reopen test failed.\n";
		return 1;
	}

	std::cout << "KCP adapter tests passed.\n";
	return 0;
}
