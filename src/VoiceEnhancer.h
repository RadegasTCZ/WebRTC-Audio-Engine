// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

// The two parts of "Voice Isolation" that come after WebRTC's noise suppression. 48 kHz mono, 10 ms blocks.

// RNNoise as a DETECTOR: it listens to the signal before noise suppression and only decides how far each
// frequency is turned down, without a limit: what it does not take for voice goes away completely, and the comfort
// noise below is what is left in pauses. Those gains are applied to the noise suppressor's output.
class VoiceEnhancer
{
public:
    static constexpr int kBlock = 480, kWindow = 960, kBins = kWindow / 2 + 1;
    static constexpr int kLatency = kBlock;       // `out` is `in` this many samples later
    static constexpr float kCloseFactor = 0.8f;   // a gain opens at once, and falls at most this much per block

    // Non-RT (allocates, copies the model). nullptr = no memory or no usable model; never throws.
    static std::unique_ptr<VoiceEnhancer> Create() noexcept;
    ~VoiceEnhancer();
    VoiceEnhancer(const VoiceEnhancer&) = delete;
    VoiceEnhancer& operator=(const VoiceEnhancer&) = delete;

    // RT-safe. Forget everything heard so far.
    void Reset() noexcept;
    // RT-safe. detect = before noise suppression, in = after it (+-1 full scale). in and out may alias.
    void Process(const float* detect, const float* in, float* out) noexcept;

    static std::atomic<bool> s_failCreateForTest;   // ProcessorTests: act as if the model were missing

private:
    VoiceEnhancer() = default;
    struct Free { void operator()(void* p) const noexcept; };
    std::unique_ptr<void, Free> m_model;            // the weights; the detector state points into them
    std::unique_ptr<void, Free> m_state, m_fresh;   // running state, and a copy of it as it was at the start
    size_t m_stateSize = 0;
    std::array<float, kBlock> m_prev{}, m_tail{};
};

// Very quiet noise with the colour of the room's own noise, so that programs never see digital silence.
class ComfortNoise
{
public:
    static constexpr int kBlock = 480, kWindow = 960;
    static constexpr float kLevelDbfs = -90.0f;     // RMS, constant, whatever the room's level is

    ComfortNoise() noexcept;
    void Reset() noexcept;
    // The next block. noise = magnitudes learnt by the noise suppressor, 0..8 kHz in steps of 62.5 Hz.
    void Next(std::span<const float, 129> noise, float* out) noexcept;

private:
    std::array<float, 512> m_phase{};   // 256 unit phasors
    std::array<float, 129> m_shape{};
    std::array<float, kBlock> m_tail{};
    int m_blocks = 0;
    uint32_t m_random = 1;
};
