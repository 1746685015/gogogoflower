/*
 * Copyright (c) 2026 Remote Desktop Project.
 *
 * Purpose: Adapt the upstream KCP control block to a bounded, single-owner
 *          byte stream and an explicit datagram output queue.
 */

#include "remote/kcp_adapter.h"

#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <new>
#include <thread>
#include <utility>

#include "ikcp.h"

namespace
{

// These wire-format limits are fixed by the pinned upstream KCP source.
constexpr int KCP_PROTOCOL_HEADER_SIZE = 24;
constexpr int KCP_MAXIMUM_FRAGMENTS_PER_SEND = 127;

constexpr IUINT32 KCP_INITIAL_WINDOW_SEGMENTS = 10;
constexpr IUINT32 KCP_INITIAL_SLOW_START_THRESHOLD = 1024;
constexpr IUINT32 KCP_MIN_CONGESTION_WINDOW = 4;
constexpr IINT32 KCP_INITIAL_DESKTOP_RTO_MS = 250;
constexpr IINT32 KCP_MAXIMUM_ACK_ALLOWANCE_MS = 160;
constexpr IINT32 KCP_WAN_MIN_ACK_ALLOWANCE_MS = 60;
constexpr IINT32 KCP_WAN_ACK_JITTER_PADDING_MS = 30;
constexpr IINT32 KCP_MAXIMUM_RETRANSMISSION_TIMEOUT_MS = 60000;
constexpr IINT32 KCP_PACING_MIN_RTT_THRESHOLD_MS = 8;
constexpr IUINT32 KCP_MIN_RTT_WINDOW_MS = 10000U;
constexpr IUINT32 KCP_EARLY_PROBE_RTT_WINDOW_MS = 3000U;
constexpr IUINT32 KCP_PROBE_RTT_MIN_DURATION_MS = 150U;
constexpr IUINT32 KCP_PROBE_RTT_MAX_DURATION_MS = 260U;
constexpr IUINT32 KCP_PROBE_RTT_HARD_GUARD_MS = 300U;
constexpr std::uint32_t KCP_MAX_CONSECUTIVE_DRAIN_ROUNDS = 2U;
constexpr std::uint32_t KCP_EARLY_PROBE_RTT_QUEUE_STREAK = 8U;
constexpr std::uint64_t KCP_MIN_PACING_BYTES_PER_SEC = 64ULL * 1024ULL;
constexpr std::uint64_t KCP_CLEAN_MIN_PACING_BYTES_PER_SEC = 512ULL * 1024ULL;
constexpr std::uint64_t KCP_POLICER_MIN_BW_BYTES_PER_SEC = 192ULL * 1024ULL;
constexpr std::uint32_t KCP_POLICER_INITIAL_PROBE_ROUNDS = 8U;
constexpr std::uint32_t KCP_POLICER_STEADY_PROBE_ROUNDS = 36U;
constexpr std::uint32_t KCP_POLICER_REFUTE_COOLDOWN_ROUNDS = 24U;
constexpr std::size_t KCP_BW_WINDOW_ROUNDS = 8U;
constexpr std::size_t KCP_SENT_HISTORY_SIZE = 2048U;
constexpr IUINT32 KCP_ACK_COALESCE_COUNT = 4U;
constexpr IINT32 KCP_ACK_COALESCE_MAX_DELAY_MS = 2;
constexpr IUINT32 KCP_INTERACTIVE_SMALL_SEGMENT_CWND = 48U;
constexpr IUINT32 KCP_PROBE_ASK_TELL_FLAG = 2U; // Matches IKCP_ASK_TELL in third_party/kcp/ikcp.c
constexpr IUINT32 KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS = 150U;

enum class RDSCongestionPhase
{
	Startup,
	Drain,
	ProbeBandwidth,
	ProbeRtt,
};

struct RDSSentPacketMeta
{
	IUINT32 sn = 0;
	IUINT32 sentMs = 0;
	IUINT32 firstSentMs = 0;
	IUINT32 deliveredTimeAtSendMs = 0;
	std::uint64_t deliveredAtSend = 0;
	bool valid = false;
	bool appLimited = false;
};

constexpr std::array<std::uint64_t, 6> KCP_PROBE_BW_GAINS_PCT = {
	125ULL, 75ULL, 99ULL, 99ULL, 99ULL, 99ULL
};

struct RDSDesktopCongestionState
{
	RDSCongestionPhase phase = RDSCongestionPhase::Startup;
	IUINT32 targetCwnd = KCP_INITIAL_WINDOW_SEGMENTS;
	bool pacingWindowClamped = false;
	bool inRecovery = false;
	IUINT32 recoveryEndSequence = 0;
	IUINT32 drainEndSequence = 0;
	std::uint32_t consecutiveTimeouts = 0;
	std::uint32_t recentTimeoutCount = 0;
	bool hasLastTimeoutMs = false;
	IUINT32 lastTimeoutMs = 0;
	std::uint32_t startupHighQueueRounds = 0;
	std::uint64_t startupPrevRoundBw = 0;
	std::uint32_t consecutiveDrainRounds = 0;
	std::uint32_t sustainedHighQueueRounds = 0;
	std::uint32_t policerOvershootRounds = 0;
	std::uint64_t policerCeilingBw = 0;
	std::uint64_t policerPreTestBw = 0;
	std::uint32_t policerVerifyRounds = 0;
	std::uint32_t policerCruiseRounds = 0;
	std::uint32_t policerProbeIntervalRounds = KCP_POLICER_INITIAL_PROBE_ROUNDS;
	std::uint32_t policerRefuteCooldownRounds = 0;
	std::uint32_t policerModerateLossStreak = 0;
	std::uint32_t policerCruiseHeavyLossStreak = 0;
	std::uint32_t policerCleanProbeStreak = 0;
	std::uint32_t policerPreTestLossPermille = 0;
	std::uint32_t lastRoundLossPermille = 0;
	std::uint8_t policerProbePhase = 0; // 0 = cruise, 1 = probe round 1, 2 = probe round 2
	bool policerDrainAfterProbe = false;
	std::uint64_t probeRoundStartBw = 0;

	// Windowed propagation min-RTT tracker with gentle BBRv2-style ProbeRTT.
	IINT32 minRttMs = 0;
	IUINT32 minRttStampMs = 0;
	IINT32 recentMinRttMs = 0;
	IINT32 roundMinRttMs = 0;
	std::uint32_t roundRttSamples = 0;
	bool probeRttPending = false;
	IUINT32 probeRttEndMs = 0;
	IINT32 probeRttMinMs = 0;
	std::uint32_t probeRttSamples = 0;

	// Per-packet delivery rate sampler (RFC BBR tcp_rate style).
	std::array<RDSSentPacketMeta, KCP_SENT_HISTORY_SIZE> sentHistory{};
	std::uint64_t totalDeliveredBytes = 0;
	IUINT32 lastDeliveredMs = 0;
	IUINT32 firstSentMs = 0;
	bool deliveryClockInit = false;

	// Windowed maximum bottleneck delivery rate across RTT rounds.
	bool roundActive = false;
	IUINT32 roundEndSequence = 0;
	IUINT32 roundStartMs = 0;
	std::uint64_t roundStartDeliveredBytes = 0;
	bool roundAppLimited = false;
	std::uint64_t currentRoundMaxBw = 0;
	std::array<std::uint64_t, KCP_BW_WINDOW_ROUNDS> bwWindowBytesPerSec{};
	std::size_t bwWindowCursor = 0;
	bool bwCursorHasUncommittedPeak = false;
	std::uint64_t estimatedBwBytesPerSec = 0;
	std::uint64_t lastCleanBwBytesPerSec = 0;
	std::uint64_t fullPipeBw = 0;
	std::uint32_t fullPipeCount = 0;
	std::uint32_t cleanRecoveryRounds = 0;
	std::uint32_t probeUpGrowthStreak = 0;
	std::uint32_t roundSentPackets = 0;
	std::uint32_t roundRetransmits = 0;
	std::uint32_t prevRoundSentPackets = 0;
	std::uint32_t prevRoundRetransmits = 0;
	IUINT32 sackWindowStartMs = 0;
	std::uint64_t sackDeliveredBytes = 0;
	bool sackWindowInit = false;
	bool roundHadLoss = false;
	std::size_t probeCycleIndex = 0;

	// Smooth send token bucket (in payload bytes).
	bool pacingClockInit = false;
	IUINT32 lastPacingMs = 0;
	std::uint64_t pacingTokensBytes = 0;
	std::uint64_t lastPacingBytesPerSec = 0;
};

std::uint64_t ComputeBdpSegments(const ikcpcb *control, const RDSDesktopCongestionState *state)
{
	if (control == nullptr || state == nullptr || control->mss == 0
		|| state->minRttMs <= 0 || state->estimatedBwBytesPerSec == 0)
	{
		return 0;
	}
	const std::uint64_t bdpBytes =
		(state->estimatedBwBytesPerSec * static_cast<std::uint64_t>(state->minRttMs)) / 1000ULL;
	return (std::max)(std::uint64_t{KCP_MIN_CONGESTION_WINDOW}, (bdpBytes + control->mss - 1ULL) / control->mss);
}

std::uint64_t ComputePacingBytesPerSec(const ikcpcb *control, const RDSDesktopCongestionState *state)
{
	if (control == nullptr || state == nullptr || control->mss == 0)
		return 0;
	// Keep localhost and ultra-low-latency LAN links unthrottled.
	if (state->minRttMs < KCP_PACING_MIN_RTT_THRESHOLD_MS)
		return 0;

	const std::uint64_t rttMs = static_cast<std::uint64_t>((std::max)(IINT32{10}, state->minRttMs));
	const std::uint64_t cwndRate =
		(static_cast<std::uint64_t>(state->targetCwnd) * control->mss * 1000ULL) / rttMs;
	std::uint64_t rate = 0;
	if (state->estimatedBwBytesPerSec == 0)
	{
		// Before the first full RTT delivery sample completes, pace smoothly above cwnd/RTT.
		rate = (cwndRate * 150ULL) / 100ULL;
	}
	else if (state->phase == RDSCongestionPhase::ProbeRtt)
	{
		// Gentle BBRv2-style ProbeRTT pacing drain to clear standing router queues and sample true RTprop.
		rate = (state->estimatedBwBytesPerSec * 75ULL) / 100ULL;
	}
	else if (state->inRecovery || state->phase == RDSCongestionPhase::Drain)
	{
		// Drain standing router queues cleanly after startup overshoot or packet loss
		// without collapsing WAN desktop throughput on an isolated 0.5% Wi-Fi drop.
		const std::uint64_t drainBase = state->policerCeilingBw > 0ULL
			? (std::min)(state->estimatedBwBytesPerSec, state->policerCeilingBw)
			: state->estimatedBwBytesPerSec;
		rate = (drainBase * 85ULL) / 100ULL;
	}
	else if (state->phase == RDSCongestionPhase::Startup)
	{
		// BBR-style paced startup: ramp capacity quickly while keeping overshoot within shallow WAN buffers.
		rate = (std::max)(
			(state->estimatedBwBytesPerSec * 165ULL) / 100ULL,
			(cwndRate * 125ULL) / 100ULL);
	}
	else
	{
		if (state->policerCeilingBw > 0ULL)
		{
			// Verified hard token-bucket policer mode (e.g. relay byte-rate cap): cruise smoothly
			// inside the bucket instead of slamming 1.25x every 6 rounds, probing gently at
			// 1.10x-1.14x periodically to detect ceiling upgrades cleanly without 0.97x ratcheting.
			const std::uint64_t baseRate = state->policerCeilingBw;
			std::uint64_t gainPct = 97ULL;
			if (state->policerDrainAfterProbe)
				gainPct = 85ULL;
			else if (state->policerProbePhase > 0U)
				gainPct = state->policerCleanProbeStreak >= 2U ? 112ULL : 109ULL;
			else if (state->policerVerifyRounds > 0U)
				gainPct = 95ULL;
			rate = (baseRate * gainPct) / 100ULL;
		}
		else
		{
			// Steady ProbeBW cycling: 1.25x probe -> 0.75x drain -> 4 rounds cruising at 1.00x bottleneck.
			// Escalate consecutive clean growth ProbeUp rounds to 1.45x so link upgrades recover swiftly.
			const std::size_t slot = state->probeCycleIndex % KCP_PROBE_BW_GAINS_PCT.size();
			const std::uint64_t gainPct = (slot == 0U && state->probeUpGrowthStreak >= 2U)
				? 145ULL
				: KCP_PROBE_BW_GAINS_PCT[slot];
			rate = (state->estimatedBwBytesPerSec * gainPct) / 100ULL;
		}
	}
	// Once a delivery rate is known, Drain and ProbeBW must be able to pace
	// below the startup floor on slow links.
	const bool starting = state->phase == RDSCongestionPhase::Startup && !state->inRecovery;
	const std::uint64_t floorRate = starting ? KCP_CLEAN_MIN_PACING_BYTES_PER_SEC : KCP_MIN_PACING_BYTES_PER_SEC;
	return (std::max)(floorRate, rate);
}

std::uint64_t ComputePacingBurstBytes(const ikcpcb *control, std::uint64_t pacingRate)
{
	const std::uint64_t mss = control->mss;
	const std::uint64_t minBurst = 6ULL * mss;
	// Keep single-flush UDP micro-bursts <= 32 MSS (~35.7 KB) so back-to-back sends do not
	// overflow shallow 48-64 KB NAT/Wi-Fi/ISP token buckets, while nextUpdateTime() paces at
	// 1-2 ms granularity (supporting > 120 Mbps smoothly). 1-18 Mbps stays on 14 ms smoothing.
	const std::uint64_t maxBurst = 32ULL * mss;
	const std::uint64_t frameBurst = (pacingRate * 14ULL) / 1000ULL;
	return (std::min)(maxBurst, (std::max)(minBurst, frameBurst));
}

std::uint64_t SumQueueSegmentBytes(const struct IQUEUEHEAD *head, std::size_t maxCount)
{
	std::uint64_t total = 0;
	std::size_t count = 0;
	for (const struct IQUEUEHEAD *node = head->next; node != head && count < maxCount; node = node->next, ++count)
	{
		const IKCPSEG *seg = iqueue_entry(node, const IKCPSEG, node);
		total += seg->len > 0 ? static_cast<std::uint64_t>(seg->len) : std::uint64_t{KCP_PROTOCOL_HEADER_SIZE};
	}
	return total;
}

std::uint64_t NextQueuedSegmentWireBytes(const ikcpcb *control)
{
	if (control == nullptr || iqueue_is_empty(&control->snd_queue))
		return control != nullptr ? static_cast<std::uint64_t>(control->mss) : 1136ULL;
	const IKCPSEG *seg = iqueue_entry(control->snd_queue.next, const IKCPSEG, node);
	return static_cast<std::uint64_t>(seg->len) + static_cast<std::uint64_t>(KCP_PROTOCOL_HEADER_SIZE);
}

IUINT32 CountBudgetSegmentsForQueue(const ikcpcb *control, std::uint64_t availableTokens)
{
	if (control == nullptr || control->mss == 0)
		return 0;
	IUINT32 count = 0;
	std::uint64_t remaining = availableTokens;
	for (const struct IQUEUEHEAD *node = control->snd_queue.next;
		node != &control->snd_queue;
		node = node->next)
	{
		const IKCPSEG *seg = iqueue_entry(node, const IKCPSEG, node);
		const std::uint64_t cost =
			static_cast<std::uint64_t>(seg->len) + static_cast<std::uint64_t>(KCP_PROTOCOL_HEADER_SIZE);
		if (cost > remaining)
			break;
		remaining -= cost;
		++count;
	}
	return count;
}

void RefillPacingTokens(const ikcpcb *control, RDSDesktopCongestionState *state, IUINT32 nowMs, std::uint64_t rate)
{
	if (rate == 0)
		return;
	const std::uint64_t maxBurst = ComputePacingBurstBytes(control, rate);
	if (!state->pacingClockInit)
	{
		state->pacingClockInit = true;
		state->lastPacingMs = nowMs;
		state->pacingTokensBytes = maxBurst;
		return;
	}
	const IINT32 elapsed = static_cast<IINT32>(nowMs - state->lastPacingMs);
	if (elapsed <= 0)
		return;
	state->lastPacingMs = nowMs;
	const std::uint64_t clampedMs = static_cast<std::uint64_t>((std::min)(elapsed, IINT32{100}));
	const std::uint64_t added = (clampedMs * rate) / 1000ULL;
	state->pacingTokensBytes = (std::min)(maxBurst, state->pacingTokensBytes + added);
}

void RestoreTargetCwnd(ikcpcb *control)
{
	if (control == nullptr || control->congest == nullptr)
		return;
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state->pacingWindowClamped)
	{
		control->cwnd = state->targetCwnd;
		state->pacingWindowClamped = false;
	}
}

void RecomputeEstimatedBandwidth(RDSDesktopCongestionState *state)
{
	std::uint64_t maximum = 0;
	for (std::uint64_t entry : state->bwWindowBytesPerSec)
		maximum = (std::max)(maximum, entry);
	state->estimatedBwBytesPerSec = maximum;
}

void CommitRoundBandwidth(RDSDesktopCongestionState *state, std::uint64_t sampleBytesPerSec, bool limited)
{
	if (sampleBytesPerSec == 0)
		return;
	if (!limited || sampleBytesPerSec >= state->estimatedBwBytesPerSec)
	{
		// UpdateInstantBandwidth() peeks into bwWindowBytesPerSec[bwWindowCursor] mid-round without
		// advancing the cursor. Only protect a freshly-written uncommitted peak once so it survives
		// KCP_BW_WINDOW_ROUNDS rounds, while still letting aged peaks expire cleanly on wraparound.
		if (state->bwCursorHasUncommittedPeak)
		{
			state->bwCursorHasUncommittedPeak = false;
			if (sampleBytesPerSec < state->bwWindowBytesPerSec[state->bwWindowCursor])
				state->bwWindowCursor = (state->bwWindowCursor + 1U) % state->bwWindowBytesPerSec.size();
		}
		state->bwWindowBytesPerSec[state->bwWindowCursor] = sampleBytesPerSec;
		state->bwWindowCursor = (state->bwWindowCursor + 1U) % state->bwWindowBytesPerSec.size();
		RecomputeEstimatedBandwidth(state);
	}
}

void UpdateInstantBandwidth(RDSDesktopCongestionState *state, std::uint64_t sampleBytesPerSec)
{
	if (sampleBytesPerSec == 0)
		return;
	if (state->policerCeilingBw > 0ULL)
	{
		const std::uint64_t instantCap = state->policerProbePhase == 0U
			? state->policerCeilingBw
			: (state->policerCeilingBw * 118ULL) / 100ULL;
		sampleBytesPerSec = (std::min)(sampleBytesPerSec, instantCap);
	}
	if (sampleBytesPerSec > state->currentRoundMaxBw)
		state->currentRoundMaxBw = sampleBytesPerSec;
	if (sampleBytesPerSec > state->estimatedBwBytesPerSec)
	{
		state->bwWindowBytesPerSec[state->bwWindowCursor] = sampleBytesPerSec;
		state->bwCursorHasUncommittedPeak = true;
		state->estimatedBwBytesPerSec = sampleBytesPerSec;
	}
}

int InitializeDesktopWindow(ikcpcb *control)
{
	auto *state = new (std::nothrow) RDSDesktopCongestionState();
	if (state == nullptr)
		return -1;
	control->congest = state;
	state->targetCwnd = (std::min)(control->snd_wnd, KCP_INITIAL_WINDOW_SEGMENTS);
	control->cwnd = state->targetCwnd;
	control->incr = control->cwnd * control->mss;
	control->ssthresh = (std::min)(control->snd_wnd, KCP_INITIAL_SLOW_START_THRESHOLD);
	// Allow for a relayed first flight before an RTT sample is available.
	control->rx_rto = KCP_INITIAL_DESKTOP_RTO_MS;
	return 0;
}

void ReleaseDesktopWindow(ikcpcb *control)
{
	delete static_cast<RDSDesktopCongestionState *>(control->congest);
	control->congest = nullptr;
}

void EnterProbeRtt(ikcpcb *control, RDSDesktopCongestionState *state)
{
	if (control == nullptr || state == nullptr)
		return;
	const IUINT32 rttBasedMs = state->minRttMs > 0
		? static_cast<IUINT32>((state->minRttMs * 3) / 2)
		: KCP_PROBE_RTT_MIN_DURATION_MS;
	const IUINT32 durationMs = (std::max)(
		KCP_PROBE_RTT_MIN_DURATION_MS,
		(std::min)(KCP_PROBE_RTT_MAX_DURATION_MS, rttBasedMs));
	state->phase = RDSCongestionPhase::ProbeRtt;
	state->probeRttPending = false;
	state->probeRttEndMs = control->current + durationMs;
	state->probeRttMinMs = 0;
	state->probeRttSamples = 0;
	state->consecutiveDrainRounds = 0;
	state->sustainedHighQueueRounds = 0;
	state->probeUpGrowthStreak = 0;
	const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
	const IUINT32 probeCwnd = (std::min)(
		control->snd_wnd,
		(std::max)(IUINT32{6}, bdpSegs / 2U));
	state->targetCwnd = probeCwnd;
	control->cwnd = probeCwnd;
	control->incr = probeCwnd * control->mss;
}

void MaybeFinishProbeRtt(ikcpcb *control, RDSDesktopCongestionState *state)
{
	if (control == nullptr || state == nullptr || state->phase != RDSCongestionPhase::ProbeRtt)
		return;
	const IINT32 pastEnd = static_cast<IINT32>(control->current - state->probeRttEndMs);
	if (pastEnd < 0)
		return;
	if (state->probeRttSamples == 0U && pastEnd < static_cast<IINT32>(KCP_PROBE_RTT_HARD_GUARD_MS))
		return;
	if (state->probeRttMinMs > 0)
		state->minRttMs = state->probeRttMinMs;
	else if (state->recentMinRttMs > 0)
		state->minRttMs = state->recentMinRttMs;
	state->minRttStampMs = control->current;
	state->recentMinRttMs = state->minRttMs;
	state->probeRttPending = false;
	state->probeRttMinMs = 0;
	state->probeRttSamples = 0;
	state->consecutiveDrainRounds = 0;
	state->sustainedHighQueueRounds = 0;
	state->phase = RDSCongestionPhase::ProbeBandwidth;
	state->probeCycleIndex = 2U;
	if (state->estimatedBwBytesPerSec > 0 && state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS)
	{
		const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
		const IUINT32 restored = (std::min)(
			control->snd_wnd,
			(std::max)(IUINT32{10}, (bdpSegs * 3U) / 2U + 4U));
		state->targetCwnd = restored;
		control->cwnd = restored;
		control->incr = restored * control->mss;
	}
}

void ApplyPacingOnTick(ikcpcb *control)
{
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state == nullptr)
		return;
	MaybeFinishProbeRtt(control, state);
	state->pacingWindowClamped = false;
	const IUINT32 limit = (std::max)(IUINT32{1}, (std::min)(control->snd_wnd, control->rmt_wnd));
	IUINT32 effectiveTargetCwnd = state->targetCwnd;
	const std::uint64_t inFlightPayloadBytes = SumQueueSegmentBytes(&control->snd_buf, 64U);
	const std::uint64_t queuedPayloadBytes = SumQueueSegmentBytes(&control->snd_queue, 64U);
	// High-polling-rate mouse/input streams send many tiny (<100B) segments per RTT.
	// Allow tiny-payload flights to use up to 48 segments so interactive input never stalls
	// behind a small MSS-based cwnd while total bytes in flight are still < 8 KB.
	if (!state->inRecovery && state->consecutiveTimeouts == 0
		&& state->phase != RDSCongestionPhase::ProbeRtt
		&& inFlightPayloadBytes + queuedPayloadBytes <= 8ULL * control->mss)
	{
		effectiveTargetCwnd = (std::min)(limit, (std::max)(effectiveTargetCwnd, KCP_INTERACTIVE_SMALL_SEGMENT_CWND));
	}
	control->cwnd = effectiveTargetCwnd;
	const std::uint64_t rate = ComputePacingBytesPerSec(control, state);
	state->lastPacingBytesPerSec = rate;
	if (rate == 0)
		return;

	RefillPacingTokens(control, state, control->current, rate);
	const IUINT32 inFlightSpan = static_cast<IUINT32>(control->snd_nxt - control->snd_una);
	// KCP removes selectively-ACKed segments from snd_buf immediately while snd_una waits for
	// one head-of-line repair. Credit those already-delivered holes (sackedSpan) up to limit
	// whenever there is no active RTO timeout (including fast-retransmit recovery, where targetCwnd
	// is already cut to 0.75x and pacing slowed to 0.85x), so actual unacked packets on the wire
	// (nsnd_buf) stay strictly bounded without hard-freezing the pipe for a full RTT on 0.2% loss.
	const IUINT32 sackedSpan = (state->consecutiveTimeouts == 0
		&& inFlightSpan > control->nsnd_buf)
		? (inFlightSpan - control->nsnd_buf) : 0U;
	const IUINT32 spanCap = (std::min)(limit, effectiveTargetCwnd + sackedSpan);
	// Never delay tiny interactive frames (mouse moves, cursor updates, small scroll deltas)
	// when total bytes in flight + queued fit inside one small 4-MSS burst.
	if (!state->inRecovery && state->consecutiveTimeouts == 0
		&& inFlightPayloadBytes + queuedPayloadBytes <= 4ULL * control->mss)
	{
		control->cwnd = spanCap;
		state->pacingWindowClamped = (spanCap != state->targetCwnd);
		return;
	}
	IUINT32 budgetSegs = CountBudgetSegmentsForQueue(control, state->pacingTokensBytes);
	if (control->nsnd_buf == 0 && budgetSegs == 0)
		budgetSegs = 1U;
	const IUINT32 pacedCwnd = (std::min)(spanCap, inFlightSpan + budgetSegs);
	control->cwnd = (std::max)(IUINT32{1}, pacedCwnd);
	state->pacingWindowClamped = true;
}

void AccountPacketSent(ikcpcb *control, IUINT32 sn, IUINT32 ts, IUINT32 len, IUINT32 inflight, IUINT32 xmit)
{
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state == nullptr)
		return;

	RDSSentPacketMeta &slot = state->sentHistory[sn & (KCP_SENT_HISTORY_SIZE - 1U)];
	if (xmit == 1U)
	{
		const bool pipeWasIdle = !state->deliveryClockInit
			|| (sn == control->snd_una && static_cast<IINT32>(ts - state->lastDeliveredMs) > 0);
		if (pipeWasIdle)
		{
			state->deliveryClockInit = true;
			state->firstSentMs = ts;
			state->lastDeliveredMs = ts;
		}
		slot.sn = sn;
		slot.sentMs = ts;
		slot.firstSentMs = state->firstSentMs;
		slot.deliveredTimeAtSendMs = state->lastDeliveredMs;
		slot.deliveredAtSend = state->totalDeliveredBytes;
		slot.valid = true;
		slot.appLimited = (control->nsnd_que == 0 && inflight < state->targetCwnd);
		++state->roundSentPackets;
	}
	else
	{
		// Invalidate retransmitted segments so Karn's ambiguity never skews delivery rate.
		slot.valid = false;
		++state->roundRetransmits;
	}

	if (state->lastPacingBytesPerSec == 0)
		return;
	const std::uint64_t bytes = len > 0 ? static_cast<std::uint64_t>(len) : control->mss;
	if (state->pacingTokensBytes >= bytes)
		state->pacingTokensBytes -= bytes;
	else
		state->pacingTokensBytes = 0;
}

void AccountPacketAcked(ikcpcb *control, IUINT32, IUINT32, IUINT32 len, IINT32, IUINT32)
{
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state == nullptr)
		return;
	// Count every selectively- and cumulatively-ACKed payload byte exactly once so
	// ikcp_input() clearing ackedlen while snd_una waits behind a single dropped packet
	// never erases hundreds of KB of delivered bytes from BBR's rate estimator.
	state->totalDeliveredBytes += len;
	state->lastDeliveredMs = control->current;
}

void GrowWindowOnDelivery(ikcpcb *control, IUINT32, IUINT32 deliveredBytes, IUINT32 priorInFlight)
{
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	const IUINT32 sendLimit = control->snd_wnd;
	const IUINT32 flightLimit = (std::min)(sendLimit, control->rmt_wnd);
	if (state != nullptr)
	{
		const bool receiverLimited = flightLimit < state->targetCwnd;
		control->cwnd = state->targetCwnd;
		state->consecutiveTimeouts = 0;

		// Sample exact BBR bottleneck delivery rate from the cumulative-ACK frontier using
		// SACK-accurate totalDeliveredBytes (averaging cleanly across any head-of-line repair
		// without over-sampling zero-queue token-bucket policer micro-bursts).
		const IUINT32 ackedSn = control->snd_una - 1U;
		const RDSSentPacketMeta &meta = state->sentHistory[ackedSn & (KCP_SENT_HISTORY_SIZE - 1U)];
		if (meta.valid && meta.sn == ackedSn && state->totalDeliveredBytes > meta.deliveredAtSend)
		{
			state->firstSentMs = meta.sentMs;
			const std::uint64_t deliveredDelta = state->totalDeliveredBytes - meta.deliveredAtSend;
			const IINT32 sendElapsed = static_cast<IINT32>(meta.sentMs - meta.firstSentMs);
			const IINT32 ackElapsed = static_cast<IINT32>(control->current - meta.deliveredTimeAtSendMs);
			const IINT32 intervalMs = (std::max)(sendElapsed, ackElapsed);
			const IINT32 minSampleMs = (std::max)(IINT32{10}, state->minRttMs / 2);
			if (intervalMs >= minSampleMs && deliveredDelta > 0)
			{
				const std::uint64_t sampleBw =
					(deliveredDelta * 1000ULL) / static_cast<std::uint64_t>(intervalMs);
				const bool allowInstantUp = !state->inRecovery && state->policerOvershootRounds == 0U;
				if ((!meta.appLimited && !receiverLimited && (allowInstantUp || sampleBw <= state->estimatedBwBytesPerSec))
					|| (allowInstantUp && sampleBw > state->estimatedBwBytesPerSec))
				{
					UpdateInstantBandwidth(state, sampleBw);
				}
			}
		}

		if (state->inRecovery)
		{
			if (static_cast<IINT32>(control->snd_una - state->recoveryEndSequence) >= 0)
			{
				state->inRecovery = false;
			}
			else if (deliveredBytes > 0 && state->targetCwnd < control->ssthresh)
			{
				// After an RTO dropped cwnd to 1, resume climbing back toward ssthresh on
				// the very first ACK that proves packets are flowing again, rather than
				// limping at 1 segment/RTT for the entire recovery flight.
				const IUINT32 ackedSegs = static_cast<IUINT32>((std::max<std::uint64_t>)(
					1ULL, (deliveredBytes + control->mss - 1ULL) / control->mss));
				const IUINT32 nextTarget = (std::min)(
					sendLimit,
					(std::min)(control->ssthresh, state->targetCwnd + ackedSegs));
				state->targetCwnd = nextTarget;
				control->cwnd = nextTarget;
				control->incr = nextTarget * control->mss;
			}
		}
		if (state->phase == RDSCongestionPhase::ProbeRtt)
			MaybeFinishProbeRtt(control, state);
		if (state->phase == RDSCongestionPhase::Drain)
		{
			const IUINT32 inFlightSpan = static_cast<IUINT32>(control->snd_nxt - control->snd_una);
			const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
			if ((bdpSegs > 0 && inFlightSpan <= bdpSegs)
				|| static_cast<IINT32>(control->snd_una - state->drainEndSequence) >= 0)
			{
				state->phase = RDSCongestionPhase::ProbeBandwidth;
				state->probeCycleIndex = 2U; // Enter ProbeBW cruising at 1.0x immediately after drain.
			}
		}

		if (!state->roundActive)
		{
			state->roundActive = true;
			state->roundEndSequence = control->snd_nxt;
			state->roundStartMs = control->current;
			state->roundStartDeliveredBytes = state->totalDeliveredBytes;
			state->roundAppLimited = (control->nsnd_que == 0 && priorInFlight < state->targetCwnd);
		}
		else if (control->nsnd_que == 0 && priorInFlight * 2U < state->targetCwnd)
		{
			state->roundAppLimited = true;
		}

		const bool roundCompleted =
			static_cast<IINT32>(control->snd_una - state->roundEndSequence) >= 0;
		if (roundCompleted)
		{
			// Intentional 0.75x pacing drain rounds and rounds experiencing packet loss are
			// pacing/loss-limited rather than true bottleneck ceilings; exclude them from
			// pushing the 8-round max-bandwidth filter downward (prevents the 0.75x ratchet trap).
			const bool isPacingDrainRound = state->phase == RDSCongestionPhase::ProbeBandwidth
				&& ((state->probeCycleIndex % KCP_PROBE_BW_GAINS_PCT.size()) == 1U);
			// Any segment retransmission in a round stalls KCP's cumulative snd_una for an extra RTT,
			// depressing sampleBw below the true link capacity; never let that pull the max-BW filter
			// downward or falsely trigger Startup full-pipe exit.
			const bool roundLimited = state->roundAppLimited
				|| receiverLimited
				|| state->inRecovery
				|| state->roundHadLoss
				|| state->roundRetransmits > 0U
				|| isPacingDrainRound
				|| (state->policerCeilingBw > 0ULL && state->policerProbePhase == 0U)
				|| state->phase == RDSCongestionPhase::Drain
				|| state->phase == RDSCongestionPhase::ProbeRtt;
			CommitRoundBandwidth(state, state->currentRoundMaxBw, roundLimited);

			// If a round sustains BOTH real router queueing AND heavy retransmission loss (> 12%),
			// the underlying bottleneck genuinely shrank (e.g. 15 Mbps -> 1.5 Mbps downgrade).
			// Gently decay estimatedBw toward the measured rate while preserving lastCleanBw so
			// temporary bursts still rebound via Startup in ~0.5 s once clean rounds return.
			const bool roundCongestedQueue = state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
				&& ((state->roundRttSamples >= 2U
					&& state->roundMinRttMs > state->minRttMs
					&& (state->roundMinRttMs - state->minRttMs) > (std::max)(IINT32{30}, state->minRttMs / 2))
					|| (control->rx_srtt > state->minRttMs
						&& (control->rx_srtt - state->minRttMs) > (std::max)(IINT32{45}, (state->minRttMs * 3) / 4)));
			const bool roundHeavyLoss = (state->roundSentPackets >= 8U
				&& static_cast<std::uint64_t>(state->roundRetransmits) * 100ULL
					> static_cast<std::uint64_t>(state->roundSentPackets) * 12ULL)
				|| (state->roundSentPackets > 0U && state->roundRetransmits >= 4U
					&& state->roundRetransmits >= state->roundSentPackets);
			const IINT32 roundElapsedMs = static_cast<IINT32>(control->current - state->roundStartMs);
			const std::uint64_t roundDelivered = state->totalDeliveredBytes > state->roundStartDeliveredBytes
				? (state->totalDeliveredBytes - state->roundStartDeliveredBytes) : 0ULL;
			const std::uint64_t roundAvgBw =
				(roundElapsedMs >= (std::max)(IINT32{20}, state->minRttMs / 2) && roundDelivered > 0)
				? (roundDelivered * 1000ULL) / static_cast<std::uint64_t>(roundElapsedMs)
				: 0ULL;
			const std::uint32_t roundTotal = state->roundSentPackets + state->roundRetransmits;
			const std::uint32_t curRoundLossPermille = roundTotal > 0U
				? static_cast<std::uint32_t>(
					(static_cast<std::uint64_t>(state->roundRetransmits) * 1000ULL) / roundTotal)
				: 0U;
			const bool wasNormalProbeUp = state->phase == RDSCongestionPhase::ProbeBandwidth
				&& state->policerCeilingBw == 0ULL
				&& ((state->probeCycleIndex % KCP_PROBE_BW_GAINS_PCT.size()) == 0U);
			if (state->policerRefuteCooldownRounds > 0U && !state->roundAppLimited)
				--state->policerRefuteCooldownRounds;
			const bool roundFlatPolicerLoss = !roundCongestedQueue
				&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
				&& !receiverLimited
				&& roundTotal >= 16U
				&& state->roundRetransmits >= 5U
				&& static_cast<std::uint64_t>(state->roundRetransmits) * 100ULL
					> static_cast<std::uint64_t>(roundTotal) * 20ULL;
			const bool severeFlatPolicerLoss = roundFlatPolicerLoss
				&& static_cast<std::uint64_t>(state->roundRetransmits) * 100ULL
					> static_cast<std::uint64_t>(roundTotal) * 30ULL;
			if (roundFlatPolicerLoss)
				++state->policerOvershootRounds;
			else
				state->policerOvershootRounds = 0;
			const bool queueCongestionShrink = roundCongestedQueue && roundHeavyLoss
				&& (state->currentRoundMaxBw == 0
					|| state->currentRoundMaxBw * 100ULL < state->estimatedBwBytesPerSec * 75ULL);
			const bool flatPolicerShrink = (state->policerOvershootRounds >= 2U || severeFlatPolicerLoss)
				&& (roundAvgBw == 0
					|| roundAvgBw * 100ULL < state->estimatedBwBytesPerSec * 92ULL);
			const bool moderateFlatPolicerLoss = !roundCongestedQueue
				&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
				&& !receiverLimited
				&& roundTotal >= 16U
				&& state->roundRetransmits >= 4U
				&& curRoundLossPermille >= 120U
				&& roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC
				&& roundAvgBw * 100ULL < state->estimatedBwBytesPerSec * 94ULL;
			if (moderateFlatPolicerLoss && state->policerCeilingBw == 0ULL)
				++state->policerModerateLossStreak;
			else
				state->policerModerateLossStreak = 0U;
			const bool probeStepPolicer = wasNormalProbeUp
				&& !roundCongestedQueue
				&& !receiverLimited
				&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
				&& state->lastRoundLossPermille <= 40U
				&& curRoundLossPermille >= 85U
				&& roundTotal >= 16U
				&& state->roundRetransmits >= 4U
				&& roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC
				&& roundAvgBw * 100ULL < state->estimatedBwBytesPerSec * 102ULL;

			bool policerHandled = false;
			if (queueCongestionShrink && state->estimatedBwBytesPerSec > 0 && !receiverLimited)
			{
				state->policerCeilingBw = 0ULL;
				state->policerPreTestBw = 0ULL;
				state->policerVerifyRounds = 0U;
				state->policerCruiseRounds = 0U;
				state->policerCleanProbeStreak = 0U;
				state->policerCruiseHeavyLossStreak = 0U;
				state->policerProbePhase = 0U;
				state->policerDrainAfterProbe = false;
				if (state->lastCleanBwBytesPerSec < state->estimatedBwBytesPerSec)
					state->lastCleanBwBytesPerSec = state->estimatedBwBytesPerSec;
				const std::uint64_t floorDecay = (state->estimatedBwBytesPerSec * 75ULL) / 100ULL;
				const std::uint64_t targetBw = (std::max)(
					KCP_MIN_PACING_BYTES_PER_SEC,
					(std::max)(state->currentRoundMaxBw, floorDecay));
				for (std::uint64_t &entry : state->bwWindowBytesPerSec)
					entry = (std::min)(entry, targetBw);
				state->bwCursorHasUncommittedPeak = false;
				RecomputeEstimatedBandwidth(state);
				policerHandled = true;
			}
			else if (state->policerVerifyRounds > 0U && state->policerCeilingBw > 0ULL)
			{
				// One-shot verification: a true token-bucket policer drops sharply (<= 5.5% loss, or
				// <= half of pre-test loss and <= 8%) as soon as pacing steps below its ceiling;
				// uniform random wireless loss (e.g. C5 15%) stays high and refutes the test.
				if (roundTotal >= 8U)
				{
					const bool verifiedDrop = curRoundLossPermille <= 55U
						|| (curRoundLossPermille <= 80U
							&& curRoundLossPermille * 2U <= state->policerPreTestLossPermille);
					if (verifiedDrop)
					{
						state->policerVerifyRounds = 0U;
						state->policerPreTestBw = 0ULL;
						state->policerPreTestLossPermille = 0U;
						state->policerCruiseRounds = 0U;
						state->policerCleanProbeStreak = 0U;
						state->policerCruiseHeavyLossStreak = 0U;
						state->policerProbeIntervalRounds = KCP_POLICER_INITIAL_PROBE_ROUNDS;
						if (state->lastCleanBwBytesPerSec > state->policerCeilingBw)
							state->lastCleanBwBytesPerSec = state->policerCeilingBw;
					}
					else if (--state->policerVerifyRounds == 0U)
					{
						state->policerCeilingBw = 0ULL;
						state->policerProbePhase = 0U;
						state->policerDrainAfterProbe = false;
						state->policerCruiseRounds = 0U;
						state->policerCleanProbeStreak = 0U;
						state->policerPreTestLossPermille = 0U;
						state->policerRefuteCooldownRounds = KCP_POLICER_REFUTE_COOLDOWN_ROUNDS;
						if (state->policerPreTestBw > state->estimatedBwBytesPerSec)
						{
							for (std::uint64_t &entry : state->bwWindowBytesPerSec)
								entry = (std::max)(entry, state->policerPreTestBw);
							state->bwCursorHasUncommittedPeak = false;
							RecomputeEstimatedBandwidth(state);
						}
						state->policerPreTestBw = 0ULL;
					}
				}
				policerHandled = true;
			}
			else if (state->policerCeilingBw > 0ULL)
			{
				if (state->policerDrainAfterProbe)
				{
					state->policerDrainAfterProbe = false;
				}
				else if (state->policerProbePhase == 1U)
				{
					// First round of gentle probe: abort immediately if loss already spikes;
					// otherwise hold for a second round so roundAvgBw sees a full-RTT probed flight.
					if (curRoundLossPermille >= 75U || state->inRecovery)
					{
						state->policerProbePhase = 0U;
						state->policerCruiseRounds = 0U;
						state->policerCleanProbeStreak = 0U;
						state->policerProbeIntervalRounds = KCP_POLICER_STEADY_PROBE_ROUNDS;
						state->policerDrainAfterProbe = true;
						if (roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC
							&& roundAvgBw < state->policerCeilingBw)
						{
							const std::uint64_t refined =
								(state->policerCeilingBw * 3ULL + (roundAvgBw * 95ULL) / 100ULL) / 4ULL;
							state->policerCeilingBw = (std::max)(KCP_MIN_PACING_BYTES_PER_SEC, refined);
						}
						for (std::uint64_t &entry : state->bwWindowBytesPerSec)
							entry = (std::min)(entry, state->policerCeilingBw);
						state->bwCursorHasUncommittedPeak = false;
						RecomputeEstimatedBandwidth(state);
					}
					else
					{
						state->policerProbePhase = 2U;
					}
				}
				else if (state->policerProbePhase == 2U)
				{
					const std::uint64_t probedBase = state->policerCeilingBw;
					state->policerProbePhase = 0U;
					state->policerCruiseRounds = 0U;
					if (curRoundLossPermille <= 50U && !state->inRecovery
						&& roundAvgBw >= (probedBase * 104ULL) / 100ULL)
					{
						++state->policerCleanProbeStreak;
						if (state->policerCleanProbeStreak >= 10U)
						{
							// Ten consecutive clean spaced probes grew delivery rate (~2.8x+ total):
							// policer is truly gone; unlock smoothly into ProbeBW.
							state->policerCeilingBw = 0ULL;
							state->policerCleanProbeStreak = 0U;
							state->policerCruiseHeavyLossStreak = 0U;
							state->probeCycleIndex = 2U;
							state->probeUpGrowthStreak = 0U;
						}
						else
						{
							const std::uint64_t stepPct = state->policerCleanProbeStreak >= 2U
								? 110ULL
								: 106ULL;
							const std::uint64_t stepCap = (probedBase * stepPct) / 100ULL;
							state->policerCeilingBw = (std::min)(roundAvgBw, stepCap);
							state->policerProbeIntervalRounds = state->policerCleanProbeStreak >= 2U
								? 6U
								: 8U;
							for (std::uint64_t &entry : state->bwWindowBytesPerSec)
								entry = (std::min)(entry, state->policerCeilingBw);
							state->bwCursorHasUncommittedPeak = false;
							UpdateInstantBandwidth(state, state->policerCeilingBw);
						}
					}
					else
					{
						// Gentle probe hit the exact policer roof: step cleanly back inside the bucket
						// and settle into long quiet cruise without unlocking into 1.25x-1.45x slams.
						state->policerCleanProbeStreak = 0U;
						state->policerProbeIntervalRounds = KCP_POLICER_STEADY_PROBE_ROUNDS;
						if (curRoundLossPermille >= 50U)
						{
							state->policerDrainAfterProbe = true;
							const std::uint64_t pullback = (state->policerCeilingBw * 95ULL) / 100ULL;
							if (roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC)
							{
								const std::uint64_t anchored = (roundAvgBw * 95ULL) / 100ULL;
								state->policerCeilingBw = (std::max)(
									KCP_MIN_PACING_BYTES_PER_SEC, (std::min)(pullback, anchored));
							}
							else
							{
								state->policerCeilingBw = (std::max)(KCP_MIN_PACING_BYTES_PER_SEC, pullback);
							}
						}
						for (std::uint64_t &entry : state->bwWindowBytesPerSec)
							entry = (std::min)(entry, state->policerCeilingBw);
						state->bwCursorHasUncommittedPeak = false;
						RecomputeEstimatedBandwidth(state);
					}
				}
				else if (!roundCongestedQueue && !receiverLimited && roundTotal >= 16U
					&& roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC
					&& (curRoundLossPermille >= 240U
						|| (curRoundLossPermille >= 90U
							&& roundAvgBw * 100ULL < state->policerCeilingBw * 97ULL)))
				{
					const bool severeCruiseLoss = curRoundLossPermille >= 240U;
					if (severeCruiseLoss || ++state->policerCruiseHeavyLossStreak >= 2U)
					{
						const std::uint64_t prevCeiling = state->policerCeilingBw;
						state->policerCruiseHeavyLossStreak = 0U;
						state->policerCleanProbeStreak = 0U;
						const std::uint64_t anchored = (roundAvgBw * 94ULL) / 100ULL;
						state->policerCeilingBw = (std::max)(KCP_MIN_PACING_BYTES_PER_SEC, anchored);
						state->policerDrainAfterProbe = true;
						state->policerProbeIntervalRounds =
							(severeCruiseLoss && state->policerCeilingBw * 100ULL < prevCeiling * 60ULL)
							? KCP_POLICER_INITIAL_PROBE_ROUNDS
							: KCP_POLICER_STEADY_PROBE_ROUNDS;
						state->policerCruiseRounds = 0U;
						for (std::uint64_t &entry : state->bwWindowBytesPerSec)
							entry = (std::min)(entry, state->policerCeilingBw);
						state->bwCursorHasUncommittedPeak = false;
						RecomputeEstimatedBandwidth(state);
					}
				}
				else
				{
					state->policerCruiseHeavyLossStreak = 0U;
					if (!state->roundAppLimited && !state->inRecovery
						&& state->phase == RDSCongestionPhase::ProbeBandwidth)
					{
						if (++state->policerCruiseRounds >= state->policerProbeIntervalRounds)
						{
							state->policerProbePhase = 1U;
							state->policerCruiseRounds = 0U;
						}
					}
				}
				policerHandled = true;
			}

			const bool transientBlackoutDrop = state->phase != RDSCongestionPhase::Startup
				&& state->lastCleanBwBytesPerSec > 0ULL
				&& roundAvgBw < 320ULL * 1024ULL
				&& roundAvgBw * 100ULL < state->lastCleanBwBytesPerSec * 25ULL;
			if (!policerHandled
				&& !transientBlackoutDrop
				&& state->estimatedBwBytesPerSec > 0
				&& !receiverLimited
				&& state->policerRefuteCooldownRounds == 0U
				&& roundAvgBw >= KCP_POLICER_MIN_BW_BYTES_PER_SEC
				&& (flatPolicerShrink || probeStepPolicer || state->policerModerateLossStreak >= 2U))
			{
				const std::uint64_t candidate = (std::max)(
					KCP_MIN_PACING_BYTES_PER_SEC, (roundAvgBw * 95ULL) / 100ULL);
				state->policerPreTestBw = state->estimatedBwBytesPerSec;
				state->policerPreTestLossPermille = curRoundLossPermille;
				state->policerCeilingBw = candidate;
				state->policerVerifyRounds = (state->inRecovery || severeFlatPolicerLoss) ? 3U : 2U;
				state->policerCruiseRounds = 0U;
				state->policerCleanProbeStreak = 0U;
				state->policerCruiseHeavyLossStreak = 0U;
				state->policerModerateLossStreak = 0U;
				state->policerProbeIntervalRounds = KCP_POLICER_INITIAL_PROBE_ROUNDS;
				state->policerProbePhase = 0U;
				state->policerDrainAfterProbe = false;
				if (state->phase == RDSCongestionPhase::Startup)
				{
					state->phase = RDSCongestionPhase::Drain;
					state->drainEndSequence = control->snd_nxt;
					state->startupHighQueueRounds = 0;
					state->startupPrevRoundBw = 0;
				}
				for (std::uint64_t &entry : state->bwWindowBytesPerSec)
					entry = (std::min)(entry, candidate);
				state->bwCursorHasUncommittedPeak = false;
				RecomputeEstimatedBandwidth(state);
				policerHandled = true;
			}
			else if (!policerHandled && flatPolicerShrink
				&& state->estimatedBwBytesPerSec > 0
				&& !receiverLimited)
			{
				// Fallback flat-RTT overshoot decay (below policer BW floor or during refute cooldown).
				const std::uint64_t decayCap = (state->estimatedBwBytesPerSec * 85ULL) / 100ULL;
				const std::uint64_t targetBw = roundAvgBw > 0
					? (std::max)(KCP_MIN_PACING_BYTES_PER_SEC,
						(std::min)(decayCap, (roundAvgBw * 96ULL) / 100ULL))
					: (std::max)(KCP_MIN_PACING_BYTES_PER_SEC, decayCap);
				if (roundAvgBw > 0 && roundAvgBw * 100ULL >= state->estimatedBwBytesPerSec * 25ULL)
				{
					if (state->lastCleanBwBytesPerSec == 0 || state->lastCleanBwBytesPerSec > targetBw)
						state->lastCleanBwBytesPerSec = targetBw;
				}
				else if (state->lastCleanBwBytesPerSec < state->estimatedBwBytesPerSec)
				{
					state->lastCleanBwBytesPerSec = state->estimatedBwBytesPerSec;
				}
				if (state->phase == RDSCongestionPhase::Startup)
				{
					state->phase = RDSCongestionPhase::Drain;
					state->drainEndSequence = control->snd_nxt;
					state->startupHighQueueRounds = 0;
					state->startupPrevRoundBw = 0;
				}
				for (std::uint64_t &entry : state->bwWindowBytesPerSec)
					entry = (std::min)(entry, targetBw);
				state->bwCursorHasUncommittedPeak = false;
				RecomputeEstimatedBandwidth(state);
			}

			if (state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
				&& state->estimatedBwBytesPerSec > 0)
			{
				if (state->phase == RDSCongestionPhase::Startup)
				{
					// Exit Startup when bandwidth plateaus for 3 full non-app-limited rounds
					// OR when sustained router queueing builds significantly above minRtt.
					bool exitStartup = false;
					if (!roundLimited)
					{
						if (state->estimatedBwBytesPerSec * 100ULL >= state->fullPipeBw * 125ULL)
						{
							state->fullPipeBw = state->estimatedBwBytesPerSec;
							state->fullPipeCount = 0;
						}
						else if (++state->fullPipeCount >= 3U)
						{
							exitStartup = true;
						}
					}
					const bool bwStillGrowing = state->startupPrevRoundBw > 0
						&& state->estimatedBwBytesPerSec * 100ULL >= state->startupPrevRoundBw * 115ULL;
					const bool startupStillWarming = state->startupPrevRoundBw == 0 || state->targetCwnd < 16U;
					if (!exitStartup && !state->inRecovery && !state->roundHadLoss
						&& !bwStillGrowing && !startupStillWarming
						&& state->roundRttSamples >= 4U && state->roundMinRttMs > 0)
					{
						// Require two consecutive plateaued rounds of real sustained standing router
						// queueing (> max(45 ms, 2/3 * minRtt)) on the round MINIMUM RTT before exiting
						// Startup; if delivery rate is still growing, external shared-WAN RTT inflation
						// must never freeze Startup at a low idle floor.
						const IINT32 startupQueueThreshold = (std::max)(IINT32{45}, (state->minRttMs * 2) / 3);
						if (state->roundMinRttMs - state->minRttMs > startupQueueThreshold)
						{
							if (++state->startupHighQueueRounds >= 2U)
								exitStartup = true;
						}
						else
						{
							state->startupHighQueueRounds = 0;
						}
					}
					else if (!exitStartup)
					{
						state->startupHighQueueRounds = 0;
					}
					state->startupPrevRoundBw = state->estimatedBwBytesPerSec;
					if (exitStartup)
					{
						const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
						control->ssthresh = (std::min)(
							sendLimit,
							(std::max)(KCP_MIN_CONGESTION_WINDOW, bdpSegs * 2U));
						// Record the newly measured pipe ceiling so permanently downgraded links
						// (e.g. 15 Mbps -> 1 Mbps) converge cleanly without oscillating back into Startup.
						state->lastCleanBwBytesPerSec = state->estimatedBwBytesPerSec;
						state->phase = RDSCongestionPhase::Drain;
						state->drainEndSequence = control->snd_nxt;
						state->startupHighQueueRounds = 0;
						state->startupPrevRoundBw = 0;
						state->cleanRecoveryRounds = 0;
						state->probeUpGrowthStreak = 0;
					}
				}
				else if (state->phase == RDSCongestionPhase::ProbeBandwidth)
				{
					const std::size_t slot = state->probeCycleIndex % KCP_PROBE_BW_GAINS_PCT.size();
					const bool wasProbeUpRound = slot == 0U;
					const bool wasDrainRound = slot == 1U;
					const IINT32 queueDeltaMs = (state->roundRttSamples >= 4U
						&& state->roundMinRttMs > state->minRttMs)
						? (state->roundMinRttMs - state->minRttMs) : 0;
					const IINT32 highQueueThreshMs = (std::max)(IINT32{28}, state->minRttMs / 3);
					const IINT32 drainClearThreshMs = (std::max)(IINT32{18}, state->minRttMs / 5);
					const bool highQueueing = state->roundRttSamples >= 4U
						&& state->roundMinRttMs > 0
						&& queueDeltaMs > highQueueThreshMs;
					const bool stillQueuedInDrain = wasDrainRound
						&& state->roundRttSamples >= 4U
						&& state->roundMinRttMs > 0
						&& queueDeltaMs > drainClearThreshMs
						&& state->consecutiveDrainRounds < KCP_MAX_CONSECUTIVE_DRAIN_ROUNDS;
					if (highQueueing)
						++state->sustainedHighQueueRounds;
					else
						state->sustainedHighQueueRounds = 0;

					const IUINT32 minRttAgeMs = static_cast<IUINT32>(control->current - state->minRttStampMs);
					const bool triggerEarlyProbeRtt = !state->inRecovery
						&& state->sustainedHighQueueRounds >= KCP_EARLY_PROBE_RTT_QUEUE_STREAK
						&& minRttAgeMs >= KCP_EARLY_PROBE_RTT_WINDOW_MS;
					if ((state->probeRttPending || triggerEarlyProbeRtt) && !state->inRecovery)
					{
						EnterProbeRtt(control, state);
					}
					else
					{
						const bool cleanRound = !state->roundHadLoss && !state->inRecovery
							&& !highQueueing && !receiverLimited;
						if (cleanRound)
						{
							++state->cleanRecoveryRounds;
							if (state->estimatedBwBytesPerSec > state->lastCleanBwBytesPerSec)
								state->lastCleanBwBytesPerSec = state->estimatedBwBytesPerSec;
						}
						else
						{
							state->cleanRecoveryRounds = 0;
						}

						// After a transient packet-loss burst clears (3 consecutive clean, low-queue,
						// backlogged rounds), if estimatedBw is still well below the proven pre-loss ceiling,
						// re-enter paced Startup (1.65x) so bandwidth rebounds in ~0.5-1.5 s instead of 13+ s.
						if (cleanRound && !state->roundAppLimited
							&& state->policerCeilingBw == 0ULL
							&& state->cleanRecoveryRounds >= 3U
							&& state->lastCleanBwBytesPerSec > 0
							&& state->estimatedBwBytesPerSec * 100ULL < state->lastCleanBwBytesPerSec * 65ULL)
						{
							state->phase = RDSCongestionPhase::Startup;
							state->fullPipeBw = state->estimatedBwBytesPerSec;
							state->fullPipeCount = 0;
							state->startupHighQueueRounds = 0;
							state->startupPrevRoundBw = 0;
							state->consecutiveDrainRounds = 0;
							state->sustainedHighQueueRounds = 0;
							state->cleanRecoveryRounds = 0;
							state->probeUpGrowthStreak = 0;
							control->ssthresh = (std::min)(sendLimit, KCP_INITIAL_SLOW_START_THRESHOLD);
						}
						else if ((highQueueing && state->consecutiveDrainRounds < KCP_MAX_CONSECUTIVE_DRAIN_ROUNDS)
							|| stillQueuedInDrain)
						{
							state->probeUpGrowthStreak = 0;
							++state->consecutiveDrainRounds;
							state->probeCycleIndex = 1U; // 0.75x drain round (capped at 2 consecutive rounds).
						}
						else if (wasProbeUpRound && !state->inRecovery && !state->roundHadLoss
							&& state->probeRoundStartBw > 0
							&& state->estimatedBwBytesPerSec * 100ULL >= state->probeRoundStartBw * 105ULL)
						{
							// Bandwidth grew during ProbeUp without sustained queueing;
							// chain another probe round immediately (escalating 1.25x -> 1.45x on streak).
							state->consecutiveDrainRounds = 0;
							++state->probeUpGrowthStreak;
							state->probeCycleIndex = 0U;
						}
						else
						{
							state->consecutiveDrainRounds = 0;
							if (wasProbeUpRound || state->roundHadLoss || state->inRecovery)
								state->probeUpGrowthStreak = 0;
							state->probeCycleIndex =
								(state->probeCycleIndex + 1U) % KCP_PROBE_BW_GAINS_PCT.size();
						}
						if (state->phase == RDSCongestionPhase::ProbeBandwidth && state->probeCycleIndex == 0U)
							state->probeRoundStartBw = state->estimatedBwBytesPerSec;
					}
				}
			}

			state->roundEndSequence = control->snd_nxt;
			state->roundStartMs = control->current;
			state->roundStartDeliveredBytes = state->totalDeliveredBytes;
			state->roundAppLimited = (control->nsnd_que == 0);
			state->roundHadLoss = false;
			state->lastRoundLossPermille = curRoundLossPermille;
			state->prevRoundSentPackets = state->roundSentPackets;
			state->prevRoundRetransmits = state->roundRetransmits;
			state->roundSentPackets = 0;
			state->roundRetransmits = 0;
			state->currentRoundMaxBw = 0;
			state->roundMinRttMs = 0;
			state->roundRttSamples = 0;
		}

		// KCP applies the peer's receive window when admitting packets. Preserve
		// the congestion window across transient viewer stalls.
		if (state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
			&& state->estimatedBwBytesPerSec > 0
			&& state->phase != RDSCongestionPhase::Startup
			&& state->phase != RDSCongestionPhase::ProbeRtt
			&& !state->inRecovery)
		{
			const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
			const IUINT32 target = (std::min)(
				sendLimit,
				(std::max)(IUINT32{10}, (bdpSegs * 3U) / 2U + 4U));
			state->targetCwnd = target;
			control->cwnd = target;
			control->incr = target * control->mss;
			return;
		}
	}

	// KCP can pack many acknowledgements into one datagram. Give credit for the
	// payload delivered, including when a receiver aggregates an entire flight.
	if (deliveredBytes == 0 || control->cwnd >= flightLimit
		|| (control->nsnd_que == 0 && priorInFlight < control->cwnd))
	{
		return;
	}
	if (state != nullptr && (state->inRecovery || state->phase == RDSCongestionPhase::ProbeRtt))
		return;

	IUINT32 effectiveLimit = flightLimit;
	if (state != nullptr && state->estimatedBwBytesPerSec > 0
		&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS)
	{
		// Keep cwnd bounded near 2.25x BDP during Startup so packets stay paced smoothly.
		const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
		const IUINT32 bdpCap = (std::max)(IUINT32{20}, (bdpSegs * 9U) / 4U + 4U);
		effectiveLimit = (std::min)(flightLimit, bdpCap);
		if (control->cwnd >= effectiveLimit)
			return;
	}

	const std::uint64_t segmentBytes = control->mss;
	const std::uint64_t threshold = segmentBytes * (std::min)(control->ssthresh, effectiveLimit);
	std::uint64_t windowBytes = (std::max)(segmentBytes * control->cwnd, std::uint64_t{control->incr});
	std::uint64_t credit = deliveredBytes;
	if (windowBytes < threshold)
	{
		const std::uint64_t growth = (std::min)(threshold - windowBytes, credit);
		windowBytes += growth;
		credit -= growth;
	}
	if (credit > 0)
	{
		const std::uint64_t gain = (std::max)(std::uint64_t{1}, static_cast<std::uint64_t>(control->cwnd) / 16ULL);
		windowBytes += (credit * segmentBytes * gain) / windowBytes;
	}
	windowBytes = (std::min)(windowBytes, segmentBytes * effectiveLimit);
	control->incr = static_cast<IUINT32>(windowBytes);
	control->cwnd = static_cast<IUINT32>(windowBytes / segmentBytes);
	if (state != nullptr)
		state->targetCwnd = control->cwnd;
}

void ReduceWindowOnFastRetransmit(ikcpcb *control, IUINT32 fastRetrans, IUINT32, IUINT32 priorCwnd)
{
	// Guard congestion reductions to at most once per RTT flight so separated ACKs
	// for a single packet drop or reordering cannot repeatedly cut cwnd within one RTT.
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state != nullptr)
	{
		if (state->inRecovery
			&& static_cast<IINT32>(control->snd_una - state->recoveryEndSequence) < 0)
		{
			return;
		}
		// BBRv2-style congestion vs. random wireless/NAT loss discriminator:
		// Once the WAN pipe has a measured delivery rate, do not slash cwnd by 25% per RTT on
		// isolated uniform random drops (up to the 15% weak-network spec with binomial margin)
		// while RTT queueing remains flat. KCP fastResend=1 repairs missing segments in 1 RTT;
		// real router congestion (inflated RTT), consecutive policer tail-drop bursts
		// (fastRetrans >= 5 in a single flush), or severe > 19% wire loss trigger full 0.75x backoff.
		if (state->estimatedBwBytesPerSec > 0 && state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS)
		{
			const IINT32 queueMs = (control->rx_srtt > state->minRttMs)
				? (control->rx_srtt - state->minRttMs) : 0;
			const bool congestedQueue = queueMs > (std::max)(IINT32{35}, state->minRttMs / 2);
			const std::uint32_t winSent = state->roundSentPackets + state->prevRoundSentPackets;
			// ikcp_flush invokes on_fast_retransmit after calling AccountPacketSent for the repairs,
			// so roundRetransmits already reflects the repaired segment(s).
			const std::uint32_t winLost = state->roundRetransmits + state->prevRoundRetransmits;
			// Measure true wire loss ratio winLost / (winSent + winLost) because roundSentPackets
			// only counts first transmissions (xmit == 1), whereas 15% wire loss produces ~17.6%
			// retransmits per original segment (p / (1 - p)).
			const std::uint32_t winTotal = winSent + winLost;
			const bool burstTailDrop = fastRetrans >= 5U;
			const bool heavyLoss = winTotal >= 40U
				? (static_cast<std::uint64_t>(winLost) * 1000ULL > static_cast<std::uint64_t>(winTotal) * 190ULL)
				: (winTotal >= 16U
					? (static_cast<std::uint64_t>(winLost) * 1000ULL > static_cast<std::uint64_t>(winTotal) * 225ULL)
					: (winLost >= 5U));
			if (!congestedQueue && !burstTailDrop && !heavyLoss)
			{
				const IUINT32 preserved = (std::min)(control->snd_wnd, (std::max)(IUINT32{1}, state->targetCwnd));
				control->cwnd = preserved;
				control->incr = preserved * control->mss;
				state->pacingWindowClamped = false;
				return;
			}
		}
		state->inRecovery = true;
		state->roundHadLoss = true;
		state->cleanRecoveryRounds = 0;
		state->probeUpGrowthStreak = 0;
		state->recoveryEndSequence = control->snd_nxt;
		if (state->phase == RDSCongestionPhase::Startup)
		{
			if (state->lastCleanBwBytesPerSec > state->estimatedBwBytesPerSec && state->estimatedBwBytesPerSec > 0)
			{
				state->lastCleanBwBytesPerSec = (std::max)(
					state->estimatedBwBytesPerSec,
					(state->lastCleanBwBytesPerSec * 70ULL) / 100ULL);
			}
			state->phase = RDSCongestionPhase::Drain;
			state->drainEndSequence = control->snd_nxt;
			state->startupHighQueueRounds = 0;
			state->startupPrevRoundBw = 0;
		}
		else if (state->phase == RDSCongestionPhase::ProbeBandwidth)
		{
			state->probeCycleIndex = 1U; // 0.75x drain after loss.
		}
	}
	const IUINT32 limit = control->snd_wnd;
	const IUINT32 base = state != nullptr ? state->targetCwnd : (std::max)(priorCwnd, control->cwnd);
	IUINT32 target = (std::max)(KCP_MIN_CONGESTION_WINDOW, (base * 3U) / 4U);
	if (state != nullptr && state->estimatedBwBytesPerSec > 0
		&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS)
	{
		const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
		const IUINT32 bdpTarget = (std::max)(KCP_MIN_CONGESTION_WINDOW, (bdpSegs * 3U) / 2U);
		target = (std::min)(target, bdpTarget);
	}
	// Never grow cwnd on a loss event; keep within window limits.
	target = (std::min)(limit, (std::min)(base, (std::max)(IUINT32{1}, target)));
	control->ssthresh = (std::max)(IUINT32{2}, target);
	control->cwnd = target;
	control->incr = target * control->mss;
	if (state != nullptr)
	{
		state->targetCwnd = target;
		state->pacingWindowClamped = false;
	}
}

void ReduceWindowOnTimeout(ikcpcb *control, IUINT32 priorCwnd)
{
	std::uint32_t streak = 1;
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	const IUINT32 base = state != nullptr ? state->targetCwnd : priorCwnd;
	if (state != nullptr)
	{
		const IINT32 timeoutCooldownMs = (std::max)(IINT32{100}, control->rx_rto);
		const IINT32 sinceLastTimeoutMs = state->hasLastTimeoutMs
			? static_cast<IINT32>(control->current - state->lastTimeoutMs) : timeoutCooldownMs;
		if (state->hasLastTimeoutMs && sinceLastTimeoutMs < timeoutCooldownMs)
		{
			// Consecutive 1-2 ms ticks expiring segments from the SAME paced flight during one
			// WAN latency spike must count as a single timeout event, never decaying estimatedBw
			// and ssthresh 20+ times inside one RTT.
			control->cwnd = 1;
			control->incr = control->mss;
			state->targetCwnd = 1;
			state->pacingWindowClamped = false;
			return;
		}
		if (state->hasLastTimeoutMs && sinceLastTimeoutMs <= timeoutCooldownMs * 6)
			++state->recentTimeoutCount;
		else
			state->recentTimeoutCount = 1U;
		state->hasLastTimeoutMs = true;
		state->lastTimeoutMs = control->current;
		const bool wasStartup = state->phase == RDSCongestionPhase::Startup;
		state->inRecovery = true;
		state->roundHadLoss = true;
		state->cleanRecoveryRounds = 0;
		state->probeUpGrowthStreak = 0;
		state->consecutiveDrainRounds = 0;
		state->sustainedHighQueueRounds = 0;
		state->startupHighQueueRounds = 0;
		state->startupPrevRoundBw = 0;
		state->probeRttPending = false;
		state->recoveryEndSequence = control->snd_nxt;
		state->phase = RDSCongestionPhase::Drain;
		state->drainEndSequence = control->snd_nxt;
		streak = (std::max)(++state->consecutiveTimeouts, state->recentTimeoutCount);
		// Do not permanently collapse cached link bandwidth when the peer advertised
		// a zero receive window (receiver backpressure, not network congestion).
		if (streak >= 2U && control->rmt_wnd > 0 && state->estimatedBwBytesPerSec > 0)
		{
			if (state->lastCleanBwBytesPerSec == 0)
				state->lastCleanBwBytesPerSec = state->estimatedBwBytesPerSec;
			else if (wasStartup && state->lastCleanBwBytesPerSec > state->estimatedBwBytesPerSec)
			{
				state->lastCleanBwBytesPerSec = (std::max)(
					state->estimatedBwBytesPerSec,
					(state->lastCleanBwBytesPerSec * 70ULL) / 100ULL);
			}
			// On repeated RTOs, decay stale cached bandwidth gently so pacing backs off cleanly
			// without crashing weak-network throughput to the floor.
			const std::uint64_t decayed = (std::max)(
				KCP_MIN_PACING_BYTES_PER_SEC,
				(state->estimatedBwBytesPerSec * 80ULL) / 100ULL);
			for (std::uint64_t &entry : state->bwWindowBytesPerSec)
				entry = (std::min)(entry, decayed);
			state->bwCursorHasUncommittedPeak = false;
			RecomputeEstimatedBandwidth(state);
		}
	}
	const IUINT32 limit = (std::max)(IUINT32{2}, control->snd_wnd);
	IUINT32 target = streak <= 1U ? (base * 3U) / 4U : (base / 2U);
	if (state != nullptr && state->estimatedBwBytesPerSec > 0
		&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS)
	{
		const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
		if (streak <= 1U)
			target = (std::min)(target, (std::max)(KCP_MIN_CONGESTION_WINDOW, (bdpSegs * 3U) / 2U));
	}
	target = (std::min)(limit, (std::max)(KCP_MIN_CONGESTION_WINDOW, target));
	control->ssthresh = (std::max)(IUINT32{2}, target);
	control->cwnd = 1;
	control->incr = control->mss;
	if (state != nullptr)
	{
		state->targetCwnd = 1;
		state->pacingWindowClamped = false;
	}
}

void AllowForAckScheduling(ikcpcb *control, IINT32 rtt)
{
	auto *state = static_cast<RDSDesktopCongestionState *>(control->congest);
	if (state != nullptr && rtt > 0)
	{
		if (state->phase == RDSCongestionPhase::ProbeRtt)
		{
			if (state->probeRttMinMs <= 0 || rtt < state->probeRttMinMs)
				state->probeRttMinMs = rtt;
			++state->probeRttSamples;
		}
		if (state->minRttMs <= 0 || rtt <= state->minRttMs)
		{
			state->minRttMs = rtt;
			state->minRttStampMs = control->current;
			state->recentMinRttMs = rtt;
			state->probeRttPending = false;
		}
		else
		{
			if (state->recentMinRttMs <= 0 || rtt < state->recentMinRttMs)
				state->recentMinRttMs = rtt;
			if (state->phase != RDSCongestionPhase::ProbeRtt
				&& static_cast<IINT32>(control->current - state->minRttStampMs)
					>= static_cast<IINT32>(KCP_MIN_RTT_WINDOW_MS))
			{
				const IINT32 driftMarginMs = (std::max)(IINT32{8}, state->minRttMs / 8);
				const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(control, state));
				const bool activeBacklog = state->phase == RDSCongestionPhase::ProbeBandwidth
					&& state->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS
					&& state->estimatedBwBytesPerSec > 0
					&& bdpSegs >= 12U
					&& control->nsnd_buf > bdpSegs / 2U;
				if (state->recentMinRttMs <= state->minRttMs + driftMarginMs)
				{
					// Already revisited near propagation min-RTT naturally; skip ProbeRTT with zero dip.
					state->minRttMs = state->recentMinRttMs;
					state->minRttStampMs = control->current;
					state->recentMinRttMs = rtt;
					state->probeRttPending = false;
				}
				else if (activeBacklog)
				{
					// Never blindly overwrite minRtt with a queued RTT during continuous video;
					// schedule a brief 0.5x BDP ProbeRTT drain to measure true propagation RTT.
					state->probeRttPending = true;
				}
				else
				{
					state->minRttMs = state->recentMinRttMs;
					state->minRttStampMs = control->current;
					state->recentMinRttMs = rtt;
					state->probeRttPending = false;
				}
			}
		}
		if (state->roundMinRttMs <= 0 || rtt < state->roundMinRttMs)
			state->roundMinRttMs = rtt;
		++state->roundRttSamples;
	}

	// A burst of ACKs with equal timestamps drives KCP's RTT variance almost to
	// zero. On WAN links (srtt >= 8 ms), leave enough jitter headroom so sudden +60-100 ms
	// spikes never trigger mass spurious RTOs (fastResend=1 still repairs real drops in 1 RTT).
	const auto flushMargin = (std::max)(IINT32{20}, static_cast<IINT32>(control->interval) * 2);
	const auto rawMargin = control->rx_srtt >= KCP_PACING_MIN_RTT_THRESHOLD_MS
		? (std::max)(KCP_WAN_MIN_ACK_ALLOWANCE_MS, control->rx_srtt + KCP_WAN_ACK_JITTER_PADDING_MS)
		: (std::max)(flushMargin, control->rx_srtt);
	const auto margin = (std::min)(KCP_MAXIMUM_ACK_ALLOWANCE_MS, rawMargin);
	const auto floor = (std::min)(std::int64_t{KCP_MAXIMUM_RETRANSMISSION_TIMEOUT_MS},
		std::int64_t{control->rx_srtt} + margin);
	control->rx_rto = (std::max)(control->rx_rto, static_cast<IINT32>(floor));
}

const IKCPOPS DESKTOP_CONGESTION_CONTROL = []()
{
	IKCPOPS operations{};
	operations.name = "desktop-paced-delay-aware";
	operations.init = &InitializeDesktopWindow;
	operations.release = &ReleaseDesktopWindow;
	operations.on_ack = &GrowWindowOnDelivery;
	operations.on_fast_retransmit = &ReduceWindowOnFastRetransmit;
	operations.on_timeout = &ReduceWindowOnTimeout;
	operations.on_tick = &ApplyPacingOnTick;
	operations.on_rtt = &AllowForAckScheduling;
	operations.on_pkt_sent = &AccountPacketSent;
	operations.on_pkt_acked = &AccountPacketAcked;
	return operations;
}();

struct RDSKcpControlBlockDeleter
{
	void operator()(ikcpcb *controlBlock) const
	{
		if (controlBlock != nullptr)
			ikcp_release(controlBlock);
	}
};

using RDSKcpControlBlock = std::unique_ptr<ikcpcb, RDSKcpControlBlockDeleter>;

bool IsConfigurationValid(const remote::RDSKcpConfiguration &configuration)
{
	if (configuration.maximumWriteSize == 0
		|| configuration.maximumOutputDatagrams == 0
		|| configuration.maximumOutputBytes
			< static_cast<std::size_t>(configuration.mtu))
		return false;
	if (configuration.maximumPendingSegments <= 0
		|| configuration.mtu <= KCP_PROTOCOL_HEADER_SIZE
		|| configuration.mtu
			> static_cast<int>(remote::KCP_MAXIMUM_DATAGRAM_SIZE))
		return false;
	if (configuration.sendWindow <= 0
		|| configuration.receiveWindow <= 0
		|| configuration.updateIntervalMilliseconds <= 0
		|| configuration.fastResend < 0)
		return false;
	return configuration.maximumWriteSize
		<= static_cast<std::size_t>(
			(configuration.mtu - KCP_PROTOCOL_HEADER_SIZE)
			* KCP_MAXIMUM_FRAGMENTS_PER_SEND);
}

} // namespace

namespace remote
{

RDSKcpConfiguration::RDSKcpConfiguration()
	: maximumWriteSize(64U * 1024U)
	, maximumOutputDatagrams(2048)
	, maximumOutputBytes(8U * 1024U * 1024U)
	, maximumPendingSegments(2048)
	, mtu(static_cast<int>(KCP_MAXIMUM_DATAGRAM_SIZE))
	, sendWindow(1024)
	, receiveWindow(1024)
	, updateIntervalMilliseconds(5)
	, fastResend(1)
	, noDelay(true)
	, disableCongestionControl(false)
	, keyUpdateIntervalMilliseconds(30U * 60U * 1000U)
	, keyUpdateByteLimit(1024ULL * 1024ULL * 1024ULL)
{
}

RDSKcpMetrics::RDSKcpMetrics()
	: acknowledgedSegments(0)
	, timeoutRetransmissions(0)
	, congestionWindow(0)
	, remoteWindow(0)
	, smoothedRttMilliseconds(0)
	, retransmissionTimeoutMilliseconds(0)
	, pendingSendSegments(0)
	, queuedSendSegments(0)
	, transmitKeyEpoch(0)
	, receiveKeyEpoch(0)
{
}

class RDSKcpAdapter::RDSKcpAdapterData
{
public:
	RDSKcpAdapterData(
		std::uint32_t conversationId,
		const RDSKcpConfiguration &configuration);

	bool isReady() const;
	bool isOwnerThread() const;
	RDSKcpAdapterResult write(const std::uint8_t *data, std::size_t length);
	RDSKcpAdapterResult read(
		std::uint8_t *buffer,
		std::size_t capacity,
		std::size_t *bytesRead);
	RDSKcpAdapterResult inputDatagram(
		const std::uint8_t *data,
		std::size_t length,
		std::optional<std::uint32_t> arrivalMilliseconds);
	RDSKcpAdapterResult update(std::uint32_t currentMilliseconds);
	RDSKcpAdapterResult flush(std::uint32_t currentMilliseconds);
	std::uint32_t nextUpdateTime(std::uint32_t currentMilliseconds) const;
	bool shouldFlushNow(std::uint32_t currentMilliseconds) const;
	void setAdvertisedReceiveWindowLimit(std::optional<std::uint32_t> maximumFreeSegments);
	bool takeOutputDatagram(std::vector<std::uint8_t> *datagram);
	std::size_t pendingOutputDatagramCount() const;
	std::size_t pendingOutputByteCount() const;
	int pendingSendSegmentCount() const;
	RDSKcpMetrics metrics() const;

	static int Output(
		const char *buffer,
		int length,
		ikcpcb *controlBlock,
		void *context);

	IUINT32 effectiveAdvertisedUnused() const;
	void noteReceiveWindowChange();

	const std::uint32_t m_conversationId;
	const RDSKcpConfiguration m_configuration;
	const std::thread::id m_ownerThread;
	RDSKcpControlBlock m_controlBlock;
	std::deque<std::vector<std::uint8_t>> m_outputDatagrams;
	std::size_t m_outputBytes;
	bool m_outputOverflow;
	std::uint64_t m_acknowledgedSegments;
	std::uint64_t m_selectiveAcknowledgedSegments = 0;
	std::vector<std::uint8_t> m_readBuffer;
	std::size_t m_readOffset;
	bool m_hasFirstPendingAck;
	std::uint32_t m_firstPendingAckMs;
	std::optional<std::uint32_t> m_advertisedReceiveWindowLimit;
	bool m_lowAdvertisedWindow;
	IUINT32 m_lastAdvertisedUnused;
};

RDSKcpAdapter::RDSKcpAdapterData::RDSKcpAdapterData(
	std::uint32_t conversationId,
	const RDSKcpConfiguration &configuration)
	: m_conversationId(conversationId)
	, m_configuration(configuration)
	, m_ownerThread(std::this_thread::get_id())
	, m_controlBlock(nullptr)
	, m_outputBytes(0)
	, m_outputOverflow(false)
	, m_acknowledgedSegments(0)
	, m_readOffset(0)
	, m_hasFirstPendingAck(false)
	, m_firstPendingAckMs(0)
	, m_advertisedReceiveWindowLimit(std::nullopt)
	, m_lowAdvertisedWindow(false)
	, m_lastAdvertisedUnused(static_cast<IUINT32>(configuration.receiveWindow))
{
	if (conversationId == 0 || !IsConfigurationValid(configuration))
		return;

	m_controlBlock.reset(ikcp_create(conversationId, this));
	if (m_controlBlock == nullptr)
		return;

	if (ikcp_setmtu(m_controlBlock.get(), configuration.mtu) != 0
		|| ikcp_wndsize(
			m_controlBlock.get(),
			configuration.sendWindow,
			configuration.receiveWindow) != 0
		|| ikcp_nodelay(
			m_controlBlock.get(),
			configuration.noDelay ? 1 : 0,
			configuration.updateIntervalMilliseconds,
			configuration.fastResend,
			configuration.disableCongestionControl ? 1 : 0) != 0)
	{
		m_controlBlock.reset();
		return;
	}

	m_controlBlock->stream = 1;
	// With IKCP_FASTACK_CONSERVE and fastResend=1, fastlimit=3 allows fast repair chains
	// under 5-10% weak-network loss without falling back into 250-400 ms RTO stalls.
	m_controlBlock->fastlimit = 3;
	if (!configuration.disableCongestionControl
		&& ikcp_setcc(m_controlBlock.get(), &DESKTOP_CONGESTION_CONTROL) != 0)
	{
		m_controlBlock.reset();
		return;
	}
	ikcp_setoutput(m_controlBlock.get(), Output);
}

bool RDSKcpAdapter::RDSKcpAdapterData::isReady() const
{
	return m_controlBlock != nullptr;
}

bool RDSKcpAdapter::RDSKcpAdapterData::isOwnerThread() const
{
	return std::this_thread::get_id() == m_ownerThread;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::write(
	const std::uint8_t *data,
	std::size_t length)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if ((data == nullptr && length != 0)
		|| length > m_configuration.maximumWriteSize
		|| length > static_cast<std::size_t>(std::numeric_limits<int>::max()))
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;
	if (length == 0)
		return RDSKcpAdapterResult::SuccessKcpAdapterResult;

	const int maximumSegmentData = static_cast<int>(m_controlBlock->mss);
	const std::size_t addedSegments =
		(length + static_cast<std::size_t>(maximumSegmentData) - 1U)
		/ static_cast<std::size_t>(maximumSegmentData);
	if (static_cast<std::size_t>(ikcp_waitsnd(m_controlBlock.get()))
			+ addedSegments
		> static_cast<std::size_t>(m_configuration.maximumPendingSegments))
		return RDSKcpAdapterResult::SendQueueFullKcpAdapterResult;

	const int result = ikcp_send(
		m_controlBlock.get(),
		reinterpret_cast<const char *>(data),
		static_cast<int>(length));
	return result == static_cast<int>(length)
		? RDSKcpAdapterResult::SuccessKcpAdapterResult
		: RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	if (bytesRead != nullptr)
		*bytesRead = 0;
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if (buffer == nullptr || bytesRead == nullptr || capacity == 0)
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;

	if (m_readOffset == m_readBuffer.size())
	{
		const int nextSize = ikcp_peeksize(m_controlBlock.get());
		if (nextSize < 0)
			return RDSKcpAdapterResult::NoDataKcpAdapterResult;
		if (nextSize == 0 || nextSize > m_configuration.mtu)
			return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;

		m_readBuffer.resize(static_cast<std::size_t>(nextSize));
		const int received = ikcp_recv(
			m_controlBlock.get(),
			reinterpret_cast<char *>(m_readBuffer.data()),
			nextSize);
		if (received != nextSize)
			return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
		noteReceiveWindowChange();
		m_readOffset = 0;
	}

	const std::size_t available = m_readBuffer.size() - m_readOffset;
	const std::size_t copied = (std::min)(available, capacity);
	std::copy_n(m_readBuffer.data() + m_readOffset, copied, buffer);
	m_readOffset += copied;
	*bytesRead = copied;
	if (m_readOffset == m_readBuffer.size())
	{
		m_readBuffer.clear();
		m_readOffset = 0;
	}
	return RDSKcpAdapterResult::SuccessKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::inputDatagram(
	const std::uint8_t *data,
	std::size_t length,
	std::optional<std::uint32_t> arrivalMilliseconds)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;
	if (data == nullptr || length == 0
		|| length > static_cast<std::size_t>(m_configuration.mtu)
		|| length > static_cast<std::size_t>(std::numeric_limits<long>::max()))
		return RDSKcpAdapterResult::InvalidArgumentKcpAdapterResult;

	// Receive can wake the worker between ticks. Timestamp this ACK before
	// running its RTT estimator, without flushing a retransmission ahead of it.
	if (arrivalMilliseconds)
		m_controlBlock->current = *arrivalMilliseconds;
	const std::uint32_t oldUnacknowledgedSequence = m_controlBlock->snd_una;
	const IUINT32 oldAckCount = m_controlBlock->ackcount;
	const IUINT32 oldNsndBuf = m_controlBlock->nsnd_buf;
	auto *const ccState = static_cast<RDSDesktopCongestionState *>(m_controlBlock->congest);
	const bool sampleSackBytes = oldNsndBuf > 0 && ccState != nullptr
		&& ccState->estimatedBwBytesPerSec > 0
		&& ccState->minRttMs >= KCP_PACING_MIN_RTT_THRESHOLD_MS;
	const std::uint64_t oldSndBufBytes = sampleSackBytes
		? SumQueueSegmentBytes(&m_controlBlock->snd_buf, 1024U) : 0ULL;
	const int result = ikcp_input(
		m_controlBlock.get(),
		reinterpret_cast<const char *>(data),
		static_cast<long>(length));
	if (result == 0 && sampleSackBytes && oldNsndBuf > m_controlBlock->nsnd_buf)
	{
		// Track per-RTT exact selective-ACK delivery rate so random 1-5% wireless losses stalling
		// cumulative snd_una cannot depress BBR's bandwidth estimate by 2x-4x, without letting
		// tiny interactive mouse packets inflate bandwidth estimates.
		const std::uint64_t newSndBufBytes = SumQueueSegmentBytes(&m_controlBlock->snd_buf, 1024U);
		const std::uint64_t deliveredNow = oldSndBufBytes > newSndBufBytes
			? (oldSndBufBytes - newSndBufBytes) : 0ULL;
		const IUINT32 nowMs = m_controlBlock->current;
		const IUINT32 ackedCount = oldNsndBuf - m_controlBlock->nsnd_buf;
		if (!ccState->sackWindowInit || static_cast<IINT32>(nowMs - ccState->sackWindowStartMs) < 0
			|| static_cast<IINT32>(nowMs - ccState->sackWindowStartMs) > ccState->minRttMs * 4)
		{
			ccState->sackWindowInit = true;
			ccState->sackWindowStartMs = nowMs;
			ccState->sackDeliveredBytes = 0;
		}
		ccState->sackDeliveredBytes += deliveredNow;
		const IINT32 elapsed = static_cast<IINT32>(nowMs - ccState->sackWindowStartMs);
		const IINT32 windowMs = (std::max)(IINT32{50}, ccState->minRttMs);
		if (elapsed >= windowMs)
		{
			if (!ccState->inRecovery && ccState->sackDeliveredBytes >= 6ULL * m_controlBlock->mss)
			{
				const std::uint64_t sackBw =
					(ccState->sackDeliveredBytes * 1000ULL) / static_cast<std::uint64_t>(elapsed);
				UpdateInstantBandwidth(ccState, sackBw);
			}
			ccState->sackWindowStartMs = nowMs;
			ccState->sackDeliveredBytes = 0;
		}
		if (m_controlBlock->snd_una == oldUnacknowledgedSequence && !ccState->inRecovery
			&& ccState->phase == RDSCongestionPhase::Startup && deliveredNow > 0)
		{
			const IUINT32 flightLimit = (std::min)(m_controlBlock->snd_wnd, m_controlBlock->rmt_wnd);
			const IUINT32 bdpSegs = static_cast<IUINT32>(ComputeBdpSegments(m_controlBlock.get(), ccState));
			const IUINT32 bdpCap = (std::max)(IUINT32{20}, (bdpSegs * 9U) / 4U + 4U);
			const IUINT32 cap = (std::min)(flightLimit, bdpCap);
			if (ccState->targetCwnd < cap)
			{
				ccState->targetCwnd = (std::min)(cap, ccState->targetCwnd + ackedCount);
				m_controlBlock->cwnd = ccState->targetCwnd;
				m_controlBlock->incr = ccState->targetCwnd * m_controlBlock->mss;
			}
		}
	}
	if (oldAckCount == 0 && m_controlBlock->ackcount > 0)
	{
		m_hasFirstPendingAck = true;
		m_firstPendingAckMs = arrivalMilliseconds ? *arrivalMilliseconds : m_controlBlock->current;
	}
	if (result == 0 && oldNsndBuf > m_controlBlock->nsnd_buf)
		m_selectiveAcknowledgedSegments += static_cast<std::uint32_t>(oldNsndBuf - m_controlBlock->nsnd_buf);
	m_acknowledgedSegments += static_cast<std::uint32_t>(m_controlBlock->snd_una - oldUnacknowledgedSequence);
	if (result == 0 && effectiveAdvertisedUnused() <= m_controlBlock->rcv_wnd / 4U)
		m_lowAdvertisedWindow = true;
	return result == 0
		? RDSKcpAdapterResult::SuccessKcpAdapterResult
		: RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
}

IUINT32 RDSKcpAdapter::RDSKcpAdapterData::effectiveAdvertisedUnused() const
{
	if (!isReady())
		return 0U;
	const IUINT32 rcvWnd = m_controlBlock->rcv_wnd;
	const IUINT32 rawUnused = m_controlBlock->nrcv_que < rcvWnd
		? (rcvWnd - m_controlBlock->nrcv_que) : 0U;
	if (!m_advertisedReceiveWindowLimit)
		return rawUnused;
	return (std::min)(rawUnused, static_cast<IUINT32>(*m_advertisedReceiveWindowLimit));
}

void RDSKcpAdapter::RDSKcpAdapterData::noteReceiveWindowChange()
{
	if (!isReady())
		return;
	const IUINT32 rcvWnd = m_controlBlock->rcv_wnd;
	const IUINT32 advertised = effectiveAdvertisedUnused();
	// A zero-window sender needs notice of the first credit. Batch subsequent increases.
	const IUINT32 reopenIncrement = m_lastAdvertisedUnused == 0U
		? 1U : (std::min)(IUINT32{8}, (std::max)(IUINT32{1}, rcvWnd / 4U));
	if (m_lastAdvertisedUnused <= rcvWnd / 4U
		&& advertised > m_lastAdvertisedUnused && advertised - m_lastAdvertisedUnused >= reopenIncrement)
	{
		// Notify a stopped or window-limited sender as the viewer drains.
		m_controlBlock->probe |= KCP_PROBE_ASK_TELL_FLAG;
		m_lowAdvertisedWindow = (advertised < rcvWnd / 2U);
		return;
	}
	if (advertised <= rcvWnd / 4U)
	{
		m_lowAdvertisedWindow = true;
		return;
	}
	if (m_lowAdvertisedWindow && advertised >= rcvWnd / 2U)
	{
		m_controlBlock->probe |= KCP_PROBE_ASK_TELL_FLAG;
		m_lowAdvertisedWindow = false;
	}
}

void RDSKcpAdapter::RDSKcpAdapterData::setAdvertisedReceiveWindowLimit(
	std::optional<std::uint32_t> maximumFreeSegments)
{
	if (!isOwnerThread() || !isReady())
		return;
	m_advertisedReceiveWindowLimit = maximumFreeSegments;
	noteReceiveWindowChange();
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::update(
	std::uint32_t currentMilliseconds)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;

	m_outputOverflow = false;
	if (m_controlBlock->rmt_wnd == 0 && m_controlBlock->probe_wait > KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS)
	{
		m_controlBlock->probe_wait = KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		if (static_cast<IINT32>(m_controlBlock->ts_probe - currentMilliseconds)
			> static_cast<IINT32>(KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS))
		{
			m_controlBlock->ts_probe = currentMilliseconds + KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		}
	}
	const IUINT32 savedRcvWnd = m_controlBlock->rcv_wnd;
	const IUINT32 advertisedUnused = effectiveAdvertisedUnused();
	const std::size_t outputBefore = m_outputDatagrams.size();
	if (m_advertisedReceiveWindowLimit)
		m_controlBlock->rcv_wnd = m_controlBlock->nrcv_que + advertisedUnused;
	ikcp_update(m_controlBlock.get(), currentMilliseconds);
	m_controlBlock->rcv_wnd = savedRcvWnd;
	if (m_outputDatagrams.size() > outputBefore)
	{
		m_lastAdvertisedUnused = advertisedUnused;
		if (advertisedUnused <= savedRcvWnd / 4U)
			m_lowAdvertisedWindow = true;
		else if (advertisedUnused >= savedRcvWnd / 2U)
			m_lowAdvertisedWindow = false;
	}
	if (m_controlBlock->rmt_wnd == 0 && m_controlBlock->probe_wait > KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS)
	{
		m_controlBlock->probe_wait = KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		m_controlBlock->ts_probe = currentMilliseconds + KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
	}
	RestoreTargetCwnd(m_controlBlock.get());
	if (m_controlBlock->ackcount == 0)
		m_hasFirstPendingAck = false;
	if (m_controlBlock->state == static_cast<IUINT32>(-1))
		return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
	return m_outputOverflow
		? RDSKcpAdapterResult::OutputQueueFullKcpAdapterResult
		: RDSKcpAdapterResult::SuccessKcpAdapterResult;
}

RDSKcpAdapterResult RDSKcpAdapter::RDSKcpAdapterData::flush(
	std::uint32_t currentMilliseconds)
{
	if (!isOwnerThread())
		return RDSKcpAdapterResult::WrongThreadKcpAdapterResult;
	if (!isReady())
		return RDSKcpAdapterResult::NotReadyKcpAdapterResult;

	m_outputOverflow = false;
	if (m_controlBlock->rmt_wnd == 0 && m_controlBlock->probe_wait > KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS)
	{
		m_controlBlock->probe_wait = KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		if (static_cast<IINT32>(m_controlBlock->ts_probe - currentMilliseconds)
			> static_cast<IINT32>(KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS))
		{
			m_controlBlock->ts_probe = currentMilliseconds + KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		}
	}
	const IUINT32 savedRcvWnd = m_controlBlock->rcv_wnd;
	const IUINT32 advertisedUnused = effectiveAdvertisedUnused();
	const std::size_t outputBefore = m_outputDatagrams.size();
	if (m_advertisedReceiveWindowLimit)
		m_controlBlock->rcv_wnd = m_controlBlock->nrcv_que + advertisedUnused;
	if (m_controlBlock->updated == 0)
	{
		ikcp_update(m_controlBlock.get(), currentMilliseconds);
	}
	else
	{
		m_controlBlock->current = currentMilliseconds;
		m_controlBlock->ts_flush = currentMilliseconds + m_controlBlock->interval;
		ikcp_flush(m_controlBlock.get());
	}
	m_controlBlock->rcv_wnd = savedRcvWnd;
	if (m_outputDatagrams.size() > outputBefore)
	{
		m_lastAdvertisedUnused = advertisedUnused;
		if (advertisedUnused <= savedRcvWnd / 4U)
			m_lowAdvertisedWindow = true;
		else if (advertisedUnused >= savedRcvWnd / 2U)
			m_lowAdvertisedWindow = false;
	}
	if (m_controlBlock->rmt_wnd == 0 && m_controlBlock->probe_wait > KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS)
	{
		m_controlBlock->probe_wait = KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		m_controlBlock->ts_probe = currentMilliseconds + KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
	}
	RestoreTargetCwnd(m_controlBlock.get());
	if (m_controlBlock->ackcount == 0)
		m_hasFirstPendingAck = false;
	if (m_controlBlock->state == static_cast<IUINT32>(-1))
		return RDSKcpAdapterResult::ProtocolErrorKcpAdapterResult;
	return m_outputOverflow
		? RDSKcpAdapterResult::OutputQueueFullKcpAdapterResult
		: RDSKcpAdapterResult::SuccessKcpAdapterResult;
}

std::uint32_t RDSKcpAdapter::RDSKcpAdapterData::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	if (!isOwnerThread() || !isReady())
		return currentMilliseconds;
	std::uint32_t nextTime = ikcp_check(m_controlBlock.get(), currentMilliseconds);
	if (m_controlBlock->rmt_wnd == 0)
	{
		const std::uint32_t probeDue = currentMilliseconds + KCP_MAXIMUM_ZERO_WINDOW_PROBE_MS;
		if (static_cast<IINT32>(probeDue - nextTime) < 0)
			nextTime = probeDue;
	}
	if (shouldFlushNow(currentMilliseconds))
		return currentMilliseconds;

	if (m_controlBlock->ackcount > 0 && m_hasFirstPendingAck)
	{
		const std::uint32_t ackDue = m_firstPendingAckMs + static_cast<std::uint32_t>(KCP_ACK_COALESCE_MAX_DELAY_MS);
		if (static_cast<IINT32>(ackDue - nextTime) < 0)
			nextTime = ackDue;
	}

	const auto *state = static_cast<const RDSDesktopCongestionState *>(m_controlBlock->congest);
	if (state != nullptr && m_controlBlock->nsnd_que > 0)
	{
		const IUINT32 limit = (std::min)(m_controlBlock->snd_wnd, m_controlBlock->rmt_wnd);
		IUINT32 effectiveWindow = (std::min)(state->targetCwnd, limit);
		const std::uint64_t inFlightPayloadBytes = SumQueueSegmentBytes(&m_controlBlock->snd_buf, 64U);
		const std::uint64_t queuedPayloadBytes = SumQueueSegmentBytes(&m_controlBlock->snd_queue, 64U);
		if (!state->inRecovery && state->consecutiveTimeouts == 0
			&& inFlightPayloadBytes + queuedPayloadBytes <= 8ULL * m_controlBlock->mss)
		{
			effectiveWindow = (std::min)(limit, (std::max)(effectiveWindow, KCP_INTERACTIVE_SMALL_SEGMENT_CWND));
		}
		const IUINT32 inFlightSpan = static_cast<IUINT32>(m_controlBlock->snd_nxt - m_controlBlock->snd_una);
		const IUINT32 sackedSpan = (state != nullptr && state->consecutiveTimeouts == 0
			&& inFlightSpan > m_controlBlock->nsnd_buf)
			? (inFlightSpan - m_controlBlock->nsnd_buf) : 0U;
		if (inFlightSpan < (std::min)(limit, effectiveWindow + sackedSpan))
		{
			if (!state->inRecovery && state->consecutiveTimeouts == 0
				&& inFlightPayloadBytes + queuedPayloadBytes <= 4ULL * m_controlBlock->mss)
			{
				return currentMilliseconds;
			}
			const std::uint64_t rate = ComputePacingBytesPerSec(m_controlBlock.get(), state);
			if (rate > 0)
			{
				const std::uint64_t nextBytes = NextQueuedSegmentWireBytes(m_controlBlock.get());
				std::uint64_t projectedTokens = state->pacingTokensBytes;
				if (state->pacingClockInit)
				{
					const IINT32 elapsed = static_cast<IINT32>(currentMilliseconds - state->lastPacingMs);
					if (elapsed > 0)
					{
						const std::uint64_t maxBurst = ComputePacingBurstBytes(m_controlBlock.get(), rate);
						const std::uint64_t added =
							(static_cast<std::uint64_t>((std::min)(elapsed, IINT32{100})) * rate) / 1000ULL;
						projectedTokens = (std::min)(maxBurst, projectedTokens + added);
					}
				}
				const std::uint64_t needed = projectedTokens >= nextBytes ? 0ULL : (nextBytes - projectedTokens);
				const std::uint32_t waitMs = needed == 0ULL
					? 0U
					: static_cast<std::uint32_t>((std::max)(
						std::uint64_t{1},
						(needed * 1000ULL + rate - 1ULL) / rate));
				const std::uint32_t pacingDue = currentMilliseconds + waitMs;
				if (static_cast<IINT32>(pacingDue - nextTime) < 0)
					nextTime = pacingDue;
			}
			else
			{
				return currentMilliseconds;
			}
		}
	}
	return nextTime;
}

bool RDSKcpAdapter::RDSKcpAdapterData::shouldFlushNow(
	std::uint32_t currentMilliseconds) const
{
	if (!isOwnerThread() || !isReady())
		return false;
	if (m_controlBlock->probe != 0)
		return true;
	// Flush ACKs immediately on out-of-order gaps (for instant fast retransmit),
	// after coalescing 4 in-order ACKs, or after the 2 ms coalescing budget expires.
	if (m_controlBlock->ackcount > 0)
	{
		if (m_controlBlock->nrcv_buf > 0 || m_controlBlock->ackcount >= KCP_ACK_COALESCE_COUNT)
			return true;
		if (!m_hasFirstPendingAck
			|| static_cast<IINT32>(currentMilliseconds - m_firstPendingAckMs) >= KCP_ACK_COALESCE_MAX_DELAY_MS)
		{
			return true;
		}
	}
	// Check whether any in-flight segment needs immediate transmission or fast/timeout repair.
	const IUINT32 resent = m_controlBlock->fastresend > 0
		? static_cast<IUINT32>(m_controlBlock->fastresend)
		: 0xFFFFFFFFU;
	for (const struct IQUEUEHEAD *node = m_controlBlock->snd_buf.next;
		node != &m_controlBlock->snd_buf;
		node = node->next)
	{
		const IKCPSEG *segment = iqueue_entry(node, const IKCPSEG, node);
		if (segment->xmit == 0
			|| static_cast<IINT32>(currentMilliseconds - segment->resendts) >= 0
			|| (segment->fastack >= resent
				&& (m_controlBlock->fastlimit <= 0
					|| static_cast<int>(segment->xmit) <= m_controlBlock->fastlimit)))
		{
			return true;
		}
	}
	// Check whether queued send data has both cwnd headroom and pacing tokens ready.
	if (m_controlBlock->nsnd_que > 0)
	{
		const auto *state = static_cast<const RDSDesktopCongestionState *>(m_controlBlock->congest);
		const IUINT32 limit = (std::min)(m_controlBlock->snd_wnd, m_controlBlock->rmt_wnd);
		IUINT32 effectiveWindow = (std::min)(
			state != nullptr ? state->targetCwnd : m_controlBlock->cwnd,
			limit);
		const std::uint64_t inFlightPayloadBytes = SumQueueSegmentBytes(&m_controlBlock->snd_buf, 64U);
		const std::uint64_t queuedPayloadBytes = SumQueueSegmentBytes(&m_controlBlock->snd_queue, 64U);
		if (state != nullptr && !state->inRecovery && state->consecutiveTimeouts == 0
			&& inFlightPayloadBytes + queuedPayloadBytes <= 8ULL * m_controlBlock->mss)
		{
			effectiveWindow = (std::min)(limit, (std::max)(effectiveWindow, KCP_INTERACTIVE_SMALL_SEGMENT_CWND));
		}
		const IUINT32 inFlightSpan = static_cast<IUINT32>(m_controlBlock->snd_nxt - m_controlBlock->snd_una);
		const IUINT32 sackedSpan = (state != nullptr && state->consecutiveTimeouts == 0
			&& inFlightSpan > m_controlBlock->nsnd_buf)
			? (inFlightSpan - m_controlBlock->nsnd_buf) : 0U;
		if (inFlightSpan < (std::min)(limit, effectiveWindow + sackedSpan))
		{
			if (state == nullptr)
				return true;
			if (!state->inRecovery && state->consecutiveTimeouts == 0
				&& inFlightPayloadBytes + queuedPayloadBytes <= 4ULL * m_controlBlock->mss)
			{
				return true;
			}
			const std::uint64_t rate = ComputePacingBytesPerSec(m_controlBlock.get(), state);
			if (rate == 0 || inFlightSpan == 0)
				return true;
			std::uint64_t projectedTokens = state->pacingTokensBytes;
			if (state->pacingClockInit)
			{
				const IINT32 elapsed = static_cast<IINT32>(currentMilliseconds - state->lastPacingMs);
				if (elapsed > 0)
				{
					const std::uint64_t maxBurst = ComputePacingBurstBytes(m_controlBlock.get(), rate);
					const std::uint64_t added =
						(static_cast<std::uint64_t>((std::min)(elapsed, IINT32{100})) * rate) / 1000ULL;
					projectedTokens = (std::min)(maxBurst, projectedTokens + added);
				}
			}
			else
			{
				projectedTokens = ComputePacingBurstBytes(m_controlBlock.get(), rate);
			}
			if (projectedTokens >= NextQueuedSegmentWireBytes(m_controlBlock.get()))
				return true;
		}
	}
	return false;
}

bool RDSKcpAdapter::RDSKcpAdapterData::takeOutputDatagram(
	std::vector<std::uint8_t> *datagram)
{
	if (!isOwnerThread() || datagram == nullptr || m_outputDatagrams.empty())
		return false;

	*datagram = std::move(m_outputDatagrams.front());
	m_outputBytes -= datagram->size();
	m_outputDatagrams.pop_front();
	return true;
}

std::size_t RDSKcpAdapter::RDSKcpAdapterData::pendingOutputDatagramCount() const
{
	return isOwnerThread() ? m_outputDatagrams.size() : 0;
}

std::size_t RDSKcpAdapter::RDSKcpAdapterData::pendingOutputByteCount() const
{
	return isOwnerThread() ? m_outputBytes : 0;
}

int RDSKcpAdapter::RDSKcpAdapterData::pendingSendSegmentCount() const
{
	return isOwnerThread() && isReady() ? ikcp_waitsnd(m_controlBlock.get()) : 0;
}

RDSKcpMetrics RDSKcpAdapter::RDSKcpAdapterData::metrics() const
{
	RDSKcpMetrics snapshot;
	if (!isOwnerThread() || !isReady())
		return snapshot;
	snapshot.acknowledgedSegments = m_acknowledgedSegments;
	snapshot.selectiveAcknowledgedSegments = m_selectiveAcknowledgedSegments;
	snapshot.timeoutRetransmissions = m_controlBlock->xmit;
	const auto *state = static_cast<const RDSDesktopCongestionState *>(m_controlBlock->congest);
	snapshot.congestionWindow = state != nullptr ? state->targetCwnd : m_controlBlock->cwnd;
	snapshot.remoteWindow = m_controlBlock->rmt_wnd;
	snapshot.smoothedRttMilliseconds = m_controlBlock->rx_srtt;
	snapshot.retransmissionTimeoutMilliseconds = m_controlBlock->rx_rto;
	snapshot.pendingSendSegments = ikcp_waitsnd(m_controlBlock.get());
	snapshot.queuedSendSegments = static_cast<int>(m_controlBlock->nsnd_que);
	snapshot.receiveQueueSegments = static_cast<int>(m_controlBlock->nrcv_que);
	snapshot.estimatedBandwidthBytesPerSecond = state != nullptr ? state->estimatedBwBytesPerSec : 0;
	return snapshot;
}

int RDSKcpAdapter::RDSKcpAdapterData::Output(
	const char *buffer,
	int length,
	ikcpcb *controlBlock,
	void *context)
{
	(void)controlBlock;
	RDSKcpAdapterData *data = static_cast<RDSKcpAdapterData *>(context);
	if (data == nullptr || buffer == nullptr || length <= 0
		|| length > data->m_configuration.mtu)
		return -1;

	const std::size_t outputLength = static_cast<std::size_t>(length);
	if (data->m_outputDatagrams.size()
			>= data->m_configuration.maximumOutputDatagrams
		|| data->m_outputBytes + outputLength
			> data->m_configuration.maximumOutputBytes)
	{
		data->m_outputOverflow = true;
		return -1;
	}

	const std::uint8_t *first = reinterpret_cast<const std::uint8_t *>(buffer);
	data->m_outputDatagrams.emplace_back(first, first + outputLength);
	data->m_outputBytes += outputLength;
	return 0;
}

RDSKcpAdapter::RDSKcpAdapter(
	std::uint32_t conversationId,
	const RDSKcpConfiguration &configuration)
	: m_data(std::make_unique<RDSKcpAdapterData>(conversationId, configuration))
{
}

RDSKcpAdapter::~RDSKcpAdapter() = default;

bool RDSKcpAdapter::isReady() const
{
	return m_data->isReady();
}

std::uint32_t RDSKcpAdapter::conversationId() const
{
	return m_data->m_conversationId;
}

RDSKcpAdapterResult RDSKcpAdapter::write(
	const std::uint8_t *data,
	std::size_t length)
{
	return m_data->write(data, length);
}

RDSKcpAdapterResult RDSKcpAdapter::read(
	std::uint8_t *buffer,
	std::size_t capacity,
	std::size_t *bytesRead)
{
	return m_data->read(buffer, capacity, bytesRead);
}

RDSKcpAdapterResult RDSKcpAdapter::inputDatagram(
	const std::uint8_t *data,
	std::size_t length,
	std::optional<std::uint32_t> arrivalMilliseconds)
{
	return m_data->inputDatagram(data, length, arrivalMilliseconds);
}

RDSKcpAdapterResult RDSKcpAdapter::update(std::uint32_t currentMilliseconds)
{
	return m_data->update(currentMilliseconds);
}

RDSKcpAdapterResult RDSKcpAdapter::flush(std::uint32_t currentMilliseconds)
{
	return m_data->flush(currentMilliseconds);
}

std::uint32_t RDSKcpAdapter::nextUpdateTime(
	std::uint32_t currentMilliseconds) const
{
	return m_data->nextUpdateTime(currentMilliseconds);
}

bool RDSKcpAdapter::shouldFlushNow(std::uint32_t currentMilliseconds) const
{
	return m_data->shouldFlushNow(currentMilliseconds);
}

void RDSKcpAdapter::setAdvertisedReceiveWindowLimit(
	std::optional<std::uint32_t> maximumFreeSegments)
{
	m_data->setAdvertisedReceiveWindowLimit(maximumFreeSegments);
}

bool RDSKcpAdapter::takeOutputDatagram(std::vector<std::uint8_t> *datagram)
{
	return m_data->takeOutputDatagram(datagram);
}

std::size_t RDSKcpAdapter::pendingOutputDatagramCount() const
{
	return m_data->pendingOutputDatagramCount();
}

std::size_t RDSKcpAdapter::pendingOutputByteCount() const
{
	return m_data->pendingOutputByteCount();
}

int RDSKcpAdapter::pendingSendSegmentCount() const
{
	return m_data->pendingSendSegmentCount();
}

RDSKcpMetrics RDSKcpAdapter::metrics() const
{
	return m_data->metrics();
}

} // namespace remote
