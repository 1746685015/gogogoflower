/*
 * File: remote_audio_tests.cpp
 * Purpose: Verify pure C++ IMA-ADPCM 4:1 codec, stereo linear resampler, and RDSAud channel framing.
 * SPDX-License-Identifier: MIT
 */

#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "remote/rdp_audio_channel.h"
#include "remote/remote_audio_engine.h"

namespace
{
bool Require(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << "\n";
		return false;
	}
	return true;
}

bool TestImaAdpcmSineAndSilence()
{
	using namespace remote;
	constexpr double kPi = 3.14159265358979323846;

	// Silence packet must decode cleanly to near-zero (exact 0).
	std::vector<std::int16_t> silence(REMOTE_AUDIO_PACKET_FRAMES * 2U, 0);
	RDSImaAdpcmState state{};
	std::vector<std::uint8_t> packet;
	if (!Require(EncodeImaAdpcmStereoPacket(silence.data(), REMOTE_AUDIO_PACKET_FRAMES, &state, &packet),
		"encode silence packet"))
		return false;
	if (!Require(packet.size() == REMOTE_AUDIO_PACKET_BYTES && packet.size() == 369U,
		"packet size is 369 bytes"))
		return false;
	std::vector<std::int16_t> decoded;
	std::uint16_t seq = 999U;
	if (!Require(DecodeImaAdpcmStereoPacket(packet.data(), packet.size(), &decoded, &seq),
		"decode silence packet"))
		return false;
	if (!Require(seq == 0U && decoded.size() == silence.size(), "silence sequence and length"))
		return false;
	for (const std::int16_t sample : decoded)
	{
		if (!Require(sample >= -2 && sample <= 2, "silence decoded near zero"))
			return false;
	}

	// Dual-tone stereo sine across 5 consecutive packets: packet 0 warms up step index from
	// silence (step=7), packets 1..4 verify steady-state IMA-ADPCM SNR > 25 dB and continuity.
	double signalEnergyL = 0.0;
	double noiseEnergyL = 0.0;
	double signalEnergyR = 0.0;
	double noiseEnergyR = 0.0;
	for (std::size_t pktIdx = 0; pktIdx < 5U; ++pktIdx)
	{
		std::vector<std::int16_t> pcm(REMOTE_AUDIO_PACKET_FRAMES * 2U);
		for (std::size_t f = 0; f < REMOTE_AUDIO_PACKET_FRAMES; ++f)
		{
			const double t = static_cast<double>(pktIdx * REMOTE_AUDIO_PACKET_FRAMES + f)
				/ static_cast<double>(REMOTE_AUDIO_SAMPLE_RATE);
			pcm[f * 2U] = static_cast<std::int16_t>(std::lround(std::sin(2.0 * kPi * 440.0 * t) * 18000.0));
			pcm[f * 2U + 1U] = static_cast<std::int16_t>(std::lround(std::sin(2.0 * kPi * 880.0 * t) * 14000.0));
		}
		if (!Require(EncodeImaAdpcmStereoPacket(pcm.data(), REMOTE_AUDIO_PACKET_FRAMES, &state, &packet),
			"encode sine packet"))
			return false;
		if (!Require(DecodeImaAdpcmStereoPacket(packet.data(), packet.size(), &decoded, &seq),
			"decode sine packet"))
			return false;
		if (!Require(seq == static_cast<std::uint16_t>(pktIdx + 1U), "sine sequence increments"))
			return false;
		if (!Require(decoded[0] == pcm[0] && decoded[1] == pcm[1], "exact frame 0 predictor"))
			return false;
		if (pktIdx == 0U)
			continue;
		for (std::size_t f = 0; f < REMOTE_AUDIO_PACKET_FRAMES; ++f)
		{
			const double sL = pcm[f * 2U];
			const double eL = sL - decoded[f * 2U];
			signalEnergyL += sL * sL;
			noiseEnergyL += eL * eL;
			const double sR = pcm[f * 2U + 1U];
			const double eR = sR - decoded[f * 2U + 1U];
			signalEnergyR += sR * sR;
			noiseEnergyR += eR * eR;
		}
	}
	const double snrL = 10.0 * std::log10(signalEnergyL / (noiseEnergyL + 1.0));
	const double snrR = 10.0 * std::log10(signalEnergyR / (noiseEnergyR + 1.0));
	std::cout << "IMA-ADPCM steady SNR: L(440Hz)=" << snrL << " dB, R(880Hz)=" << snrR << " dB\n";
	if (!Require(snrL > 25.0 && snrR > 25.0, "IMA-ADPCM steady-state stereo SNR > 25 dB"))
		return false;

	// Malformed packet checks.
	std::vector<std::uint8_t> bad = packet;
	bad[0] = 9U;
	if (!Require(!DecodeImaAdpcmStereoPacket(bad.data(), bad.size(), &decoded), "reject bad version"))
		return false;
	bad = packet;
	bad[1] = 1U;
	if (!Require(!DecodeImaAdpcmStereoPacket(bad.data(), bad.size(), &decoded), "reject bad channels"))
		return false;
	bad = packet;
	bad[8] = 89U;
	if (!Require(!DecodeImaAdpcmStereoPacket(bad.data(), bad.size(), &decoded), "reject bad step index"))
		return false;
	if (!Require(!DecodeImaAdpcmStereoPacket(packet.data(), packet.size() - 1U, &decoded), "reject truncated packet"))
		return false;
	return true;
}

bool TestAudioChannelFraming()
{
	using namespace remote;

	const std::vector<RDSAudioChannelMessage> controls = {
		{RDSAudioChannelMessageKind::EnableAudio, {}, {}},
		{RDSAudioChannelMessageKind::DisableAudio, {}, {}},
		{RDSAudioChannelMessageKind::StateStarted, {}, {}},
		{RDSAudioChannelMessageKind::StateStopped, {}, {}},
		{RDSAudioChannelMessageKind::StateError, L"nodevice", {}}
	};
	for (const auto &msg : controls)
	{
		std::wstring encoded;
		RDSAudioChannelMessage decoded{};
		if (!Require(EncodeAudioChannelMessage(msg, &encoded), "encode control"))
			return false;
		if (!Require(DecodeAudioChannelMessage(encoded, &decoded), "decode control"))
			return false;
		if (!Require(decoded.kind == msg.kind && decoded.errorCode == msg.errorCode, "control round-trip"))
			return false;
	}

	// Exact 369-byte audio packet -> 492 Base64 chars -> 493 wchar_t (986 bytes <= 1024 byte RDP limit).
	RDSAudioChannelMessage dataMsg{};
	dataMsg.kind = RDSAudioChannelMessageKind::AudioData;
	dataMsg.payload.resize(REMOTE_AUDIO_PACKET_BYTES);
	for (std::size_t i = 0; i < dataMsg.payload.size(); ++i)
		dataMsg.payload[i] = static_cast<std::uint8_t>((i * 37U + 11U) & 0xFFU);
	std::wstring encoded;
	if (!Require(EncodeAudioChannelMessage(dataMsg, &encoded), "encode 369B data msg"))
		return false;
	if (!Require(encoded.size() == 493U && encoded.size() * sizeof(wchar_t) == 986U
		&& encoded.size() * sizeof(wchar_t) <= CONST_MAX_CHANNEL_MESSAGE_SIZE,
		"encoded BSTR fits CONST_MAX_CHANNEL_MESSAGE_SIZE"))
		return false;
	RDSAudioChannelMessage decodedData{};
	if (!Require(DecodeAudioChannelMessage(encoded, &decodedData), "decode 369B data msg"))
		return false;
	if (!Require(decodedData.kind == RDSAudioChannelMessageKind::AudioData
		&& decodedData.payload == dataMsg.payload, "data payload round-trip"))
		return false;

	// Padding variants (1 and 2 trailing bytes).
	for (std::size_t len = 1U; len <= 6U; ++len)
	{
		std::vector<std::uint8_t> raw(len);
		for (std::size_t i = 0; i < len; ++i)
			raw[i] = static_cast<std::uint8_t>(0xA0U + i);
		std::wstring b64;
		std::vector<std::uint8_t> out;
		if (!Require(EncodeAudioBase64(raw.data(), raw.size(), &b64)
			&& DecodeAudioBase64(b64, &out) && out == raw, "base64 padding variant"))
			return false;
	}

	// Reject malformed wire strings.
	RDSAudioChannelMessage invalid{};
	if (!Require(!DecodeAudioChannelMessage(L"", &invalid), "reject empty"))
		return false;
	if (!Require(!DecodeAudioChannelMessage(L"SE:bad space", &invalid), "reject unsafe error code"))
		return false;
	if (!Require(!DecodeAudioChannelMessage(L"D***!", &invalid), "reject bad base64 chars"))
		return false;
	if (!Require(!DecodeAudioChannelMessage(L"DA=AA", &invalid), "reject bad base64 padding"))
		return false;
	return true;
}

bool TestResamplerContinuity()
{
	using namespace remote;

	// 48 kHz -> 24 kHz in 10 chunks of 480 frames must produce exactly 2400 stereo frames.
	double phase = 0.0;
	std::int16_t prevL = 0;
	std::int16_t prevR = 0;
	bool hasPrev = false;
	std::vector<std::int16_t> out;
	for (int chunk = 0; chunk < 10; ++chunk)
	{
		std::vector<std::int16_t> src(480U * 2U);
		for (std::size_t i = 0; i < 480U; ++i)
		{
			const int sampleIndex = chunk * 480 + static_cast<int>(i);
			src[i * 2U] = static_cast<std::int16_t>(sampleIndex % 10000);
			src[i * 2U + 1U] = static_cast<std::int16_t>(-(sampleIndex % 10000));
		}
		ResampleStereoLinear(src.data(), 480U, 48000U, 24000U, &phase, &prevL, &prevR, &hasPrev, &out);
	}
	if (!Require(out.size() == 2400U * 2U, "48k->24k exact frame count"))
		return false;

	// 44.1 kHz -> 24 kHz over 1 second (100 chunks of 441 frames) should be within +/- 2 frames of 24000.
	phase = 0.0;
	prevL = 0;
	prevR = 0;
	hasPrev = false;
	out.clear();
	std::vector<std::int16_t> src441(441U * 2U, 1234);
	for (int chunk = 0; chunk < 100; ++chunk)
		ResampleStereoLinear(src441.data(), 441U, 44100U, 24000U, &phase, &prevL, &prevR, &hasPrev, &out);
	const std::size_t frames441 = out.size() / 2U;
	if (!Require(frames441 >= 23998U && frames441 <= 24002U, "44.1k->24k 1s frame count"))
		return false;
	if (!Require(out[0] == 1234 && out[out.size() - 1U] == 1234, "DC value preserved"))
		return false;

	// 24 kHz -> 48 kHz upsample over 10 chunks of 240 frames should yield ~4800 frames.
	phase = 0.0;
	prevL = 0;
	prevR = 0;
	hasPrev = false;
	out.clear();
	std::vector<std::int16_t> src24(240U * 2U, -4321);
	for (int chunk = 0; chunk < 10; ++chunk)
		ResampleStereoLinear(src24.data(), 240U, 24000U, 48000U, &phase, &prevL, &prevR, &hasPrev, &out);
	const std::size_t framesUp = out.size() / 2U;
	if (!Require(framesUp >= 4798U && framesUp <= 4802U, "24k->48k frame count"))
		return false;
	return true;
}
}

int main()
{
	if (!TestImaAdpcmSineAndSilence())
		return 1;
	if (!TestAudioChannelFraming())
		return 1;
	if (!TestResamplerContinuity())
		return 1;
	std::cout << "remote_audio_tests passed\n";
	return 0;
}
