// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "VoiceEnhancer.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <numbers>
#include "detector.h"   // third_party/rnnoise

static_assert(VoiceEnhancer::kWindow == RNN_DETECT_WINDOW && VoiceEnhancer::kBins == RNN_DETECT_BINS);

std::atomic<bool> VoiceEnhancer::s_failCreateForTest{false};

namespace
{
    constexpr int kBlock = VoiceEnhancer::kBlock, kWindow = VoiceEnhancer::kWindow, kBins = VoiceEnhancer::kBins;

    // Sine window: applied before and after the transform, two overlapping halves add up to exactly 1.
    std::array<float, kWindow> SineWindow() noexcept
    {
        std::array<float, kWindow> w{};
        for (int i = 0; i < kWindow; ++i)
            w[i] = static_cast<float>(std::sin(std::numbers::pi * (i + 0.5) / kWindow));
        return w;
    }
    const std::array<float, kWindow> kSine = SineWindow();

    // The model is a resource of the module this code is linked into (src/RnnoiseModel.rc).
    std::span<const uint8_t> ModelResource() noexcept
    {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<const wchar_t*>(&ModelResource), &module))
            return {};
        const HRSRC res = FindResourceW(module, L"RNNOISE_LIGHT", MAKEINTRESOURCEW(10));   // 10 = RT_RCDATA
        const HGLOBAL data = res ? LoadResource(module, res) : nullptr;
        const void* p = data ? LockResource(data) : nullptr;
        return p ? std::span(static_cast<const uint8_t*>(p), SizeofResource(module, res)) : std::span<const uint8_t>{};
    }
}

void VoiceEnhancer::Free::operator()(void* p) const noexcept { std::free(p); }

VoiceEnhancer::~VoiceEnhancer() = default;

std::unique_ptr<VoiceEnhancer> VoiceEnhancer::Create() noexcept
{
    if (s_failCreateForTest.load()) return nullptr;
    const auto blob = ModelResource();
    if (blob.empty()) return nullptr;
    std::unique_ptr<VoiceEnhancer> e(new (std::nothrow) VoiceEnhancer());
    if (!e) return nullptr;
    // A copy in our own memory: reading a resource for the first time can wait for the disk, which must not
    // happen on the audio thread.
    e->m_stateSize = static_cast<size_t>(rnn_detect_size());
    e->m_model.reset(std::malloc(blob.size()));
    e->m_state.reset(std::malloc(e->m_stateSize));
    e->m_fresh.reset(std::malloc(e->m_stateSize));
    if (!e->m_model || !e->m_state || !e->m_fresh) return nullptr;
    std::memcpy(e->m_model.get(), blob.data(), blob.size());
    if (rnn_detect_init(e->m_fresh.get(), e->m_model.get(), static_cast<int>(blob.size())) != 0) return nullptr;
    e->Reset();
    // Run it once here, so that its code and tables are in memory before the audio thread needs them.
    std::array<float, kBlock> x{};
    for (int i = 0; i < kBlock; ++i) x[i] = 0.01f * static_cast<float>((i * 7919) % 101 - 50) / 50.0f;
    for (int b = 0; b < 4; ++b)
    {
        std::array<float, kBlock> y{};
        e->Process(x.data(), x.data(), y.data());
    }
    e->Reset();
    return e;
}

void VoiceEnhancer::Reset() noexcept
{
    std::memcpy(m_state.get(), m_fresh.get(), m_stateSize);
    m_prev.fill(0.0f);
    m_tail.fill(0.0f);
    m_limitDb = kTalkDb;
    m_quiet = 0;
}

void VoiceEnhancer::Process(const float* detect, const float* in, float* out) noexcept
{
    std::array<float, kBlock> x;
    std::array<float, kBins> gain{};
    // Should never happen, but one NaN or absurd sample would stay in the detector's filters and hold its gains
    // down for the rest of the stream: start it afresh and turn nothing down in this block.
    bool sane = true;
    float voice = 0.0f;
    for (int i = 0; i < kBlock; ++i)
    {
        sane &= std::fabs(detect[i]) < 1e6f;    // false for NaN too
        x[i] = detect[i] * 32768.0f;            // RNNoise works in 16-bit range
    }
    if (sane)
    {
        voice = rnn_detect_gains(m_state.get(), x.data(), gain.data(), kCloseFactor);
        float sum = 0.0f;
        for (float g : gain) sum += g;
        sane = std::isfinite(sum) && std::isfinite(voice);
    }
    if (!sane)
    {
        std::memcpy(m_state.get(), m_fresh.get(), m_stateSize);
        gain.fill(1.0f);
    }
    if (!sane || voice >= kVoice)
    {
        m_quiet = 0;
        m_limitDb = kTalkDb;
    }
    else if (m_quiet < kPauseWait)
        ++m_quiet;
    else
        m_limitDb = std::min(kPauseDb, m_limitDb + 1.0f);
    const float floor = std::pow(10.0f, -m_limitDb / 20.0f);

    std::array<float, kWindow> w;
    for (int i = 0; i < kBlock; ++i)
    {
        w[i] = m_prev[i] * kSine[i];
        w[kBlock + i] = in[i] * kSine[kBlock + i];
        m_prev[i] = in[i];
    }
    std::array<float, 2 * kBins> spec;   // real, imaginary, real, ...
    rnn_detect_fft(spec.data(), w.data());
    for (int k = 0; k < kBins; ++k)
    {
        const float g = std::clamp(gain[k], floor, 1.0f);
        spec[2 * k] *= g;
        spec[2 * k + 1] *= g;
    }
    rnn_detect_ifft(w.data(), spec.data());
    for (int i = 0; i < kBlock; ++i)
    {
        out[i] = m_tail[i] + w[i] * kSine[i];
        m_tail[i] = w[kBlock + i] * kSine[kBlock + i];
    }
}

// ------------------------------------------------------------------ comfort noise

ComfortNoise::ComfortNoise() noexcept
{
    for (int i = 0; i < 256; ++i)
    {
        m_phase[2 * i] = static_cast<float>(std::cos(2.0 * std::numbers::pi * i / 256));
        m_phase[2 * i + 1] = static_cast<float>(std::sin(2.0 * std::numbers::pi * i / 256));
    }
}

void ComfortNoise::Reset() noexcept
{
    m_shape.fill(0.0f);
    m_tail.fill(0.0f);
    m_blocks = 0;
}

void ComfortNoise::Next(std::span<const float, 129> noise, float* out) noexcept
{
    // Follow the learnt noise slowly (about 1 s), faster in the first second.
    const float a = m_blocks < 100 ? 0.1f : 0.01f;
    if (m_blocks < 100) ++m_blocks;
    for (int k = 0; k < 129; ++k)
        if (std::isfinite(noise[k])) m_shape[k] += a * (noise[k] - m_shape[k]);
    float top = 0.0f;   // 6-8 kHz: continued above 8 kHz, falling with frequency
    for (int k = 96; k < 128; ++k) top += m_shape[k] / 32.0f;

    std::array<float, 2 * kBins> spec{};
    float energy = 0.0f;
    for (int k = 1; k < kWindow / 2; ++k)
    {
        const float hz = 50.0f * static_cast<float>(k);
        float m;
        if (hz < 7900.0f)
        {
            const float q = hz / 62.5f;
            const int n = static_cast<int>(q);
            m = m_shape[n] + (q - static_cast<float>(n)) * (m_shape[n + 1] - m_shape[n]);
        }
        else
            m = top * 7900.0f / hz;
        m += 1e-6f;   // flat while nothing has been learnt yet
        m_random ^= m_random << 13; m_random ^= m_random >> 17; m_random ^= m_random << 5;   // xorshift32
        const uint32_t p = m_random >> 24;
        spec[2 * k] = m * m_phase[2 * p];
        spec[2 * k + 1] = m * m_phase[2 * p + 1];
        energy += 2.0f * m * m;
    }
    const float g = std::pow(10.0f, kLevelDbfs / 20.0f) / std::sqrt(energy);
    std::array<float, kWindow> w;
    rnn_detect_ifft(w.data(), spec.data());
    for (int i = 0; i < kBlock; ++i)
    {
        out[i] = m_tail[i] + g * w[i] * kSine[i];
        m_tail[i] = g * w[kBlock + i] * kSine[kBlock + i];
    }
}
