// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
// Offline tests for VoiceProcessor (HPF + WebRTC NS chain), no audio engine involved.
#include "../src/VoiceProcessor.h"
#include "../src/EchoTimeline.h"
#include "../src/Telemetry.h"
#include "../src/SmoothNs.h"
#include "../src/VoiceEnhancer.h"
#include "../third_party/rnnoise/detector.h"
extern "C" float rnnoise_process_frame(struct DenoiseState* st, float* out, const float* in);   // upstream
extern "C" void rnn_biquad(float* y, float mem[2], const float* x, const float* b, const float* a, int n);
#include "modules/audio_processing/ns/noise_suppressor.h"
#include "rtc_base/cpu_info.h"
#include <memory>
#include <string>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <vector>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>

static int g_failures = 0;
#define EXPECT(cond, ...) do { if (!(cond)) { std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)

constexpr int kCh = 2;
constexpr int kLat = VoiceProcessor::kTotalLatency;

static std::vector<float> Noise(int frames, float db, unsigned seed)
{
    std::mt19937 rng(seed);
    std::normal_distribution<float> n(0.0f, std::pow(10.0f, db / 20.0f));
    std::vector<float> s(static_cast<size_t>(kCh) * frames);
    for (auto& v : s) v = n(rng);
    return s;
}

static std::vector<float> Sine(int frames, float hz, float amp)
{
    std::vector<float> s(static_cast<size_t>(kCh) * frames);
    for (int f = 0; f < frames; ++f)
        for (int c = 0; c < kCh; ++c)
            s[static_cast<size_t>(f) * kCh + c] = amp * std::sin(2.0f * 3.14159265f * hz * f / 48000.0f);
    return s;
}

static void AddBursts(std::vector<float>& s)  // 300 Hz tone gated every 250 ms (speech-like)
{
    const int frames = static_cast<int>(s.size() / kCh);
    for (int f = 0; f < frames; ++f)
        if ((f / 12000) % 2 == 0)
            for (int c = 0; c < kCh; ++c)
                s[static_cast<size_t>(f) * kCh + c] += 0.1f * std::sin(2.0f * 3.14159265f * 300.0f * f / 48000.0f);
}

// Runs the processor; `perBlock` may change the settings before each engine period.
static std::vector<float> Run(const std::vector<float>& in, const std::vector<int>& periods, Settings s,
                              bool inPlace = false, std::function<void(int, Settings&)> perPeriod = nullptr)
{
    VoiceProcessor p;
    p.Prepare(kCh, 48000, s);
    std::vector<float> out = inPlace ? in : std::vector<float>(in.size());
    const int frames = static_cast<int>(in.size() / kCh);
    int pos = 0, k = 0;
    while (pos < frames)
    {
        if (perPeriod) perPeriod(k, s);
        const int n = std::min(periods[static_cast<size_t>(k++) % periods.size()], frames - pos);
        const size_t off = static_cast<size_t>(pos) * kCh;
        p.Process(inPlace ? out.data() + off : in.data() + off, out.data() + off, n, s);
        pos += n;
    }
    return out;
}

static double RmsDb(const std::vector<float>& s, size_t from, size_t to)
{
    double sum = 0;
    for (size_t i = from; i < to; ++i) sum += static_cast<double>(s[i]) * s[i];
    return 10.0 * std::log10(sum / static_cast<double>(to - from) + 1e-30);
}

static bool AllFinite(const std::vector<float>& s)
{
    for (float v : s) if (!std::isfinite(v)) return false;
    return true;
}

// Own functions (own stack frames): main() already holds many large objects.
static void TestBacklogValidity()
{
    std::printf("reference sync: backlog only while the reference flows (2026-12-01)\n");
    // When the speakers stopped, the estimate kept counting for up to 100 ms after the last write and a resync
    // stored a made-up backlog (target + 20-35 ms) that stayed until the next settle; the tray's echo row
    // turned red when sound resumed. A valid backlog must never sit more than 10 ms ABOVE the target (below it
    // is honest after short stops: the queue really is shorter), and the tray's rule (backlog > target + 20 ms)
    // must never fire, at any meter phase (checked on every block).
    int badValid = 0, alerts = 0, validAfterResume = 0;
    uint64_t stopResyncs = 0;
    float worst = 0.0f;
    // a) Long stops (0.15, 1, 3 s) and two 0.3 s notification sounds (shorter than the 0.5 s settle: they never
    //    give a valid block, as intended), writes at four positions inside a block.
    auto playing = [](int b) {
        return !((b >= 1003 && b < 1018) || (b >= 2007 && b < 2107) || (b >= 3001 && b < 3301) ||
                 (b >= 4000 && b < 4200) || (b >= 4230 && b < 4500) || (b >= 4530 && b < 4800));
    };
    for (int offset : {0, 120, 240, 360})
    {
        ReferenceRing ring;
        ring.Init(48000);
        auto sync = std::make_unique<ReferenceSync>();
        std::vector<float> chunk(480, 0.1f), out(480);
        for (int b = 0; b < 60 * 100; ++b)
        {
            const int64_t now = static_cast<int64_t>(b + 1) * 480;
            if (playing(b)) ring.Write(chunk.data(), 480, now - offset);
            const uint64_t resyncs = sync->Resyncs();
            sync->Pull(ring, out.data(), 480, now, 48000);
            if (!playing(b)) stopResyncs += sync->Resyncs() - resyncs;   // the made-up backlog's own resyncs
            const float off = sync->BacklogSamples() - static_cast<float>(sync->TargetSamples());
            if (sync->BacklogValid())
            {
                worst = std::max(worst, off);
                if (off > 480.0f) ++badValid;
                if (off > 960.0f) ++alerts;
                if (b >= 4860) ++validAfterResume;   // the last resume settles 0.5 s after 48 s
            }
        }
    }
    // b) Short stops of 1-12 blocks, with and without a reference shift (lower target, wider band below it):
    //    a packet arriving after the 4th dry block, inside the band, used to publish the made-up value
    //    (review 2026-12-01: gaps of target/10 ms + 2 blocks).
    for (int shift : {0, 7 * 48, 14 * 48})
        for (int stop = 1; stop <= 12; ++stop)
            for (int offset = 0; offset < 480; offset += 20)
            {
                ReferenceRing ring;
                ring.Init(48000);
                auto sync = std::make_unique<ReferenceSync>();
                sync->SetInitialShift(shift);
                std::vector<float> chunk(480, 0.1f), out(480);
                for (int b = 0; b < 1700; ++b)
                {
                    const int64_t now = static_cast<int64_t>(b + 1) * 480;
                    if (b < 1000 || b >= 1000 + stop) ring.Write(chunk.data(), 480, now - offset);
                    sync->Pull(ring, out.data(), 480, now, 48000);
                    const float off = sync->BacklogSamples() - static_cast<float>(sync->TargetSamples());
                    if (sync->BacklogValid())
                    {
                        worst = std::max(worst, off);
                        if (off > 480.0f) ++badValid;
                        if (off > 960.0f) ++alerts;
                    }
                }
            }
    std::printf("    valid backlog at most %+.1f ms above the target; %llu resync(s) at stops (the made-up values, not published)\n",
                worst / 48.0, static_cast<unsigned long long>(stopResyncs));
    EXPECT(stopResyncs > 0, "the stops no longer reach the made-up backlog: the test lost its scenario");
    EXPECT(badValid == 0, "%d valid block(s) more than 10 ms above the target", badValid);
    EXPECT(alerts == 0, "%d block(s) that would raise the echo-row alert", alerts);
    EXPECT(validAfterResume > 4 * 1000, "only %d valid block(s) after the last resume", validAfterResume);
}

static void TestMeterSentinel()
{
    std::printf("meters: backlog \"not available\" while the speakers are idle (2026-12-01)\n");
    Settings s{};
    ReferenceRing ring;
    ring.Init(48000);
    auto vp = std::make_unique<VoiceProcessor>();
    vp->SetReference(&ring);
    vp->Prepare(kCh, 48000, s);
    std::vector<float> mic(static_cast<size_t>(480) * kCh, 0.0f), y(mic.size()), ref(480, 0.05f);
    int validPlaying = 0, idleTicks = 0, idleSentinel = 0;
    for (int b = 0; b < 600; ++b)   // 3 s playing, then 3 s idle speakers
    {
        const int64_t now = static_cast<int64_t>(b + 1) * 480;
        const bool playing = b < 300;
        if (playing) ring.Write(ref.data(), 480, now);
        vp->SetClock(now, 48000);
        vp->Process(mic.data(), y.data(), 480, s);
        VoiceProcessor::Meters m;
        if (vp->TakeMeters(m))
        {
            if (playing && b > 150 && m.refBacklog >= 0.0f) ++validPlaying;
            if (b >= 320) { ++idleTicks; idleSentinel += m.refBacklog == VoiceProcessor::Meters::kNoBacklog; }
        }
    }
    EXPECT(validPlaying > 0, "no valid backlog while the reference flows");
    EXPECT(idleTicks > 0 && idleSentinel == idleTicks, "%d of %d idle meter(s) not \"not available\"", idleTicks - idleSentinel, idleTicks);
}

// ---- Voice Isolation (round 4) ----

static void TestSmoothNs()
{
    std::printf("noise suppression: unsmoothed bit-identical to WebRTC's own; smoothed gains vary less over frequency\n");
    const auto in = [] { auto s = Noise(48000 * 4, -40.0f, 21); AddBursts(s); return s; }();
    for (int level = 0; level < 4; ++level)
    {
        webrtc::NsConfig c;
        c.target_level = static_cast<webrtc::NsConfig::SuppressionLevel>(level);
        webrtc::NoiseSuppressor theirs(c, 48000, 1);
        webrtc::SmoothNs ours(c, 48000, 1), smooth(c, 48000, 1);
        webrtc::AudioBuffer a(48000, 1, 48000, 1, 48000, 1), b(48000, 1, 48000, 1, 48000, 1), d(48000, 1, 48000, 1, 48000, 1);
        bool same = true;
        double plainVar = 0, smoothVar = 0;
        for (int pos = 0; pos + 480 <= 48000 * 4; pos += 480)
        {
            for (auto* buf : {&a, &b, &d})
            {
                for (int i = 0; i < 480; ++i) buf->channels()[0][i] = 32768.0f * in[static_cast<size_t>(pos + i) * kCh];
                buf->SplitIntoFrequencyBands();
            }
            theirs.Analyze(a); ours.Analyze(b); smooth.Analyze(d);
            theirs.Process(&a); ours.Process(&b, false); smooth.Process(&d, true);
            for (int band = 0; band < 3; ++band)
                same &= std::memcmp(a.split_bands(0)[band], b.split_bands(0)[band], 160 * sizeof(float)) == 0;
            // Musical noise = short-lived level jumps of the leftover noise: 2.5 ms levels in the pauses.
            if (pos > 48000 * 2 && (pos / 12000) % 2 == 1 && (pos % 12000) > 3000)
                for (int q = 0; q < 160; q += 40)
                {
                    double x = 0, y = 0;
                    for (int i = q; i < q + 40; ++i)
                    {
                        x += std::pow(b.split_bands(0)[0][i], 2);
                        y += std::pow(d.split_bands(0)[0][i], 2);
                    }
                    plainVar += x * x;
                    smoothVar += y * y;
                }
        }
        EXPECT(same, "level %d: output differs from webrtc::NoiseSuppressor", level);
        EXPECT(std::isfinite(smoothVar) && smoothVar > 0 && smoothVar < plainVar,
               "level %d: smoothing did not calm the leftover noise (%.3g vs %.3g)", level, smoothVar, plainVar);
    }
}

static int LongestZeroRun(const std::vector<float>& s, size_t fromFrame)
{
    int run = 0, worst = 0;
    for (size_t f = fromFrame; f < s.size() / kCh; ++f)
    {
        run = s[f * kCh] == 0.0f ? run + 1 : 0;
        worst = std::max(worst, run);
    }
    return worst;
}

static Settings EnhanceOnly()
{
    Settings s{};
    s.voiceEnhance = 1;
    s.nsEnabled = s.hpfEnabled = s.lpfEnabled = s.agcEnabled = s.limiterEnabled = 0;
    return s;
}

static void TestNoiseSwitch()
{
    std::printf("one switch for noise suppression and Voice Isolation: off = both, on = the one that was in use\n");
    for (uint32_t ns = 0; ns < 2; ++ns)
        for (uint32_t ve = 0; ve < 2; ++ve)
        {
            if (!ns && !ve) continue;
            Settings s{};
            s.nsEnabled = ns; s.voiceEnhance = ve;
            for (int round = 0; round < 2; ++round)
            {
                s.SwitchNoise(false);
                EXPECT(!s.nsEnabled && !s.voiceEnhance && !s.NoiseOn(), "ns %u ve %u: not off", ns, ve);
                s.SwitchNoise(false);   // off twice must not forget
                s.SwitchNoise(true);
                EXPECT(s.nsEnabled == ns && s.voiceEnhance == ve && s.NoiseOn(), "ns %u ve %u: came back as ns %u ve %u", ns, ve, s.nsEnabled, s.voiceEnhance);
                s.SwitchNoise(true);
                EXPECT(s.voiceEnhance == ve, "on twice changed Voice Isolation");
            }
        }
    Settings never{};
    never.nsEnabled = 0;
    never.SwitchNoise(true);
    EXPECT(never.nsEnabled && !never.voiceEnhance, "Voice Isolation came on although it was never used");
}

// Settings in the registry. HKLM is redirected to a scratch key for this process only: the real settings are not touched.
static void TestSettingsRegistry()
{
    std::printf("settings: old per-microphone sets, new values survive saving\n");
    const wchar_t* const kScratch = L"Software\\WebrtcAudioEngine-ProcessorTests";
    const wchar_t* const kMic = L"{00000000-1111-2222-3333-444444444444}";
    RegDeleteTreeW(HKEY_CURRENT_USER, kScratch);
    HKEY root = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kScratch, 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &root, nullptr) != ERROR_SUCCESS ||
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, root) != ERROR_SUCCESS)
    {
        EXPECT(false, "no scratch key");
        if (root) RegCloseKey(root);
        return;
    }
    const auto put = [](const std::wstring& path, const wchar_t* name, DWORD v) {
        HKEY k = nullptr;
        RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, nullptr, &k, nullptr);
        RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
        RegCloseKey(k);
    };
    const std::wstring base = settings::kRegistryPath, mic = base + L"\\Devices\\" + kMic;
    // The defaults use the new features; this microphone's own set was saved by v0.14.334, which did not know them.
    put(base, L"VoiceEnhance", 1); put(base, L"NsSmooth", 1); put(base, L"VoiceEnhanceResume", 1);
    put(mic, L"Custom", 1); put(mic, L"NsEnabled", 0); put(mic, L"NsLevel", 2);
    Settings s = Settings::ReadFromRegistry(kMic);
    EXPECT(!s.nsEnabled && s.nsLevel == 2, "the microphone's own values were not read");
    EXPECT(!s.voiceEnhance && !s.nsSmooth && !s.voiceEnhanceResume, "an old set took Voice Isolation %u / Smooth %u / resume %u from the defaults",
           s.voiceEnhance, s.nsSmooth, s.voiceEnhanceResume);
    // Without its own settings a microphone does follow the defaults.
    put(mic, L"Custom", 0);
    s = Settings::ReadFromRegistry(kMic);
    EXPECT(s.voiceEnhance && s.nsSmooth, "a microphone without its own settings does not follow the defaults");
    // Off in the tray, saved, read again (e.g. after a restart), on: everything as it was.
    for (uint32_t ns = 0; ns < 2; ++ns)
    {
        Settings a{};
        a.nsEnabled = ns; a.voiceEnhance = 1; a.nsSmooth = 1;
        a.SwitchNoise(false);
        EXPECT(Settings::WriteToRegistry(a) == ERROR_SUCCESS, "not saved");
        Settings b = Settings::ReadFromRegistry();
        EXPECT(b == a, "read back different");
        b.SwitchNoise(true);
        EXPECT(b.nsEnabled == ns && b.voiceEnhance && b.nsSmooth, "ns %u: came back as ns %u, Voice Isolation %u", ns, b.nsEnabled, b.voiceEnhance);
    }
    RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
    RegCloseKey(root);
    RegDeleteTreeW(HKEY_CURRENT_USER, kScratch);
}

// The audio thread's stack belongs to Windows' audio process (512 KB by default there): stay far below it.
static void TestStackUse()
{
    std::printf("Voice Isolation runs on a thread with only 128 KB of stack\n");
    struct Work { VoiceProcessor vp; std::vector<float> x, y; Settings s; } w;
    w.s = EnhanceOnly();
    w.s.agcEnabled = w.s.limiterEnabled = w.s.hpfEnabled = w.s.lpfEnabled = 1;
    w.vp.Prepare(kCh, 48000, w.s);
    w.x = Noise(48000, -30.0f, 41);
    w.y.resize(w.x.size());
    const HANDLE t = CreateThread(nullptr, 128 * 1024, [](void* p) -> DWORD {
        auto& k = *static_cast<Work*>(p);
        for (size_t f = 0; f + 480 <= 48000; f += 480) k.vp.Process(&k.x[f * kCh], &k.y[f * kCh], 480, k.s);
        return 7;
    }, &w, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    DWORD code = 0;
    if (t) { WaitForSingleObject(t, INFINITE); GetExitCodeThread(t, &code); CloseHandle(t); }
    EXPECT(code == 7 && AllFinite(w.y), "did not finish (a stack overflow ends the whole test program)");
}

// Our two-input version must BE RNNoise: with the same sound on both inputs (the processed one 10 ms later, as RNNoise
// delays it inside), every sample equals upstream's rnnoise_process_frame.
static void TestSplitRnnoise()
{
    std::printf("RNNoise with two inputs = upstream's rnnoise_process_frame, bit for bit\n");
    const HRSRC res = FindResourceW(nullptr, L"RNNOISE_LIGHT", MAKEINTRESOURCEW(10));
    const void* model = res ? LockResource(LoadResource(nullptr, res)) : nullptr;
    EXPECT(model != nullptr, "no model");
    if (!model) return;
    const int size = static_cast<int>(SizeofResource(nullptr, res));
    std::vector<char> whole(static_cast<size_t>(rnn_detect_size())), listen(whole.size()), signal(whole.size());
    for (auto* s : {&whole, &listen, &signal}) EXPECT(rnn_detect_init(s->data(), model, size) == 0, "init failed");
    std::mt19937 rng(77);
    std::normal_distribution<float> g(0.0f, 1.0f);
    std::vector<float> prev(480, 0.0f), x(480), a(480), b(480);
    int different = 0;
    double energy = 0;
    size_t t = 0;
    for (int block = 0; block < 1000; ++block)
    {
        // silence, a voice-like sound with pauses, noise that comes and goes, clicks
        for (auto& v : x)
        {
            double s = 0;
            if (block > 20 && block % 200 < 130)
                for (int h = 1; h <= 20; ++h) s += 2000.0 / h * std::sin(2 * 3.14159265 * (120.0 + block / 20) * h * t / 48000.0);
            if (block > 20 && block % 300 < 250) s += 100.0f * g(rng);
            if (block > 20 && block % 37 == 0) s += 5000.0f * g(rng) * std::exp(-static_cast<double>(t % 480) / 100.0);
            v = static_cast<float>(s);
            ++t;
        }
        const float pa = rnnoise_process_frame(reinterpret_cast<struct DenoiseState*>(whole.data()), a.data(), x.data());
        const float pb = rnn_split_process(listen.data(), signal.data(), x.data(), prev.data(), b.data());
        if (pa != pb || std::memcmp(a.data(), b.data(), 480 * sizeof(float)) != 0) ++different;
        for (float v : a) energy += v * v;
        prev = x;
    }
    EXPECT(different == 0 && energy > 0, "%d of 1000 blocks differ (energy %g)", different, energy);
}

static void TestVoiceEnhance()
{
    std::printf("Voice Isolation: RNNoise layer, model failure, live switching, comfort noise, mute, bypass\n");
    const int frames = 48000 * 6;
    const size_t half = static_cast<size_t>(frames / 2) * kCh;
    const auto noise = Noise(frames, -45.0f, 31);
    const std::vector<float> zeros(noise.size(), 0.0f);
    Settings off = EnhanceOnly(), on = off;
    off.voiceEnhance = 0;
    Settings ns21 = off;
    ns21.nsEnabled = 1; ns21.nsLevel = 3; ns21.nsSmooth = 1;

    // The layer alone: a pure delay of 480 for sound it calls speech or silence, the limits, no NaN.
    {
        auto e = VoiceEnhancer::Create();
        EXPECT(e != nullptr, "the model did not load");
        if (!e) return;
        std::vector<float> x(480 * 400), y(x.size());
        std::mt19937 rng(5);
        std::normal_distribution<float> g(0.0f, 0.01f);
        for (auto& v : x) v = g(rng);
        const std::vector<float> silence(480, 0.0f);
        for (size_t p = 0; p < x.size(); p += 480) e->Process(silence.data(), &x[p], &y[p]);   // silence = gains 1
        std::vector<float> hp(x.size());   // RNNoise's own high-pass (its rnn_biquad)
        const float ha[2] = {-1.99599f, 0.99600f}, hb[2] = {-2, 1};
        float mem[2] = {};
        for (size_t i = 0; i < x.size(); ++i) hp[i] = x[i] * 32768.0f;
        rnn_biquad(hp.data(), mem, hp.data(), hb, ha, static_cast<int>(hp.size()));
        for (auto& v : hp) v /= 32768.0f;
        float worst = 0;
        for (size_t i = 960; i < x.size(); ++i) worst = std::max(worst, std::fabs(y[i] - hp[i - 480]));
        EXPECT(worst < 1e-6f, "with gains of 1 the output differs from the delayed input by %g", worst);
        // How far it turns down: no limit, so far more than the 40 dB it once stopped at in a pause.
        // RNNoise hears "noise" or "voice" on its listening input, the sound it works on is always the same noise.
        std::vector<float> voice(x.size());
        for (size_t i = 0; i < voice.size(); ++i)
            for (int h = 1; h <= 20; ++h)
                voice[i] += static_cast<float>(0.05 / h * (0.6 + 0.4 * std::sin(2 * 3.14159265 * 3.0 * i / 48000.0)) *
                                               std::sin(2 * 3.14159265 * 150.0 * h * i / 48000.0));
        const auto feed = [&](const std::vector<float>& detect, int blocks) {
            for (int b = 0; b < blocks; ++b) e->Process(&detect[b * 480], &x[b * 480], &y[b * 480]);
        };
        const auto cut = [&](int b0, int b1) {
            double in = 0, out = 0;
            for (int i = b0 * 480; i < b1 * 480; ++i) { in += x[i - 480] * x[i - 480]; out += y[i] * y[i]; }
            return 10 * std::log10(in / out);
        };
        e->Reset();
        feed(x, 400);
        const double early = cut(15, 20), pause = cut(200, 400);
        feed(voice, 100);
        const double talk = cut(50, 100);
        feed(x, 400);
        const double after = cut(15, 20), later = cut(200, 400);
        std::printf("    steady noise turned down %.1f dB at first, %.1f in a pause; %.1f during voice, %.1f just after it, %.1f in the next pause\n",
                    early, pause, talk, after, later);
        EXPECT(after > 19.0, "only %.1f dB after voice", after);
        // Straight after a start RNNoise is less sure about this endless artificial noise: it wants about 30 dB.
        // After voice it is sure.
        EXPECT(pause > 22.0, "first pause %.1f dB", pause);
        EXPECT(later > 45.0, "pause after voice %.1f dB", later);
        // New voice after a pause: the gains open as soon as the voice is noticed.
        double worstCut = 0;
        for (int block = 0; block < 100; ++block)
        {
            e->Process(&voice[block * 480], &x[block * 480], &y[block * 480]);
            if (block >= 12) worstCut = std::max(worstCut, cut(block, block + 1));
        }
        std::printf("    voice back after a pause: at most %.1f dB down from 120 ms on\n", worstCut);
        EXPECT(worstCut < talk + 6.0, "still %.1f dB down 120 ms after the voice came back", worstCut);
        // Key presses while someone talks: the bands are open for the voice, so they must close at once when a sudden
        // sound comes in (upstream's energy compensation), not slide down over the whole click (11 dB without that).
        {
            std::vector<float> keys(480 * 400), mix(keys.size()), z(keys.size());
            std::mt19937 rk(9);
            std::normal_distribution<float> gk(0.0f, 0.25f);
            for (size_t p = 48000; p + 4800 < keys.size(); p += 7300)
                for (int i = 0; i < 2400; ++i) keys[p + i] = gk(rk) * std::exp(-i / 400.0f);
            for (size_t i = 0; i < keys.size(); ++i) mix[i] = voice[i] + keys[i];
            e->Reset();
            for (size_t p = 0; p < keys.size(); p += 480) e->Process(&mix[p], &keys[p], &z[p]);
            double in = 0, out = 0;
            for (size_t i = 480; i < keys.size(); ++i) { in += keys[i - 480] * keys[i - 480]; out += z[i] * z[i]; }
            const double keyCut = 10 * std::log10(in / out);
            std::printf("    key presses during voice turned down %.1f dB\n", keyCut);
            EXPECT(keyCut > 12.0, "key presses during voice only %.1f dB down", keyCut);
        }
        // One broken sample must not hold the gains down for good: silence opens them again only in a sane state.
        for (const float value : {NAN, INFINITY, 1e30f})
        {
            std::vector<float> bad(480, 0.0f), z(480), tone(480 * 100);
            bad[100] = value;
            // A voice-like sound (harmonics of 150 Hz, 3 Hz loudness changes): turned down by the same little
            // before and after.
            for (size_t i = 0; i < tone.size(); ++i)
                for (int h = 1; h <= 20; ++h)
                    tone[i] += static_cast<float>(0.05 / h * (0.6 + 0.4 * std::sin(2 * 3.14159265 * 3.0 * i / 48000.0)) *
                                                  std::sin(2 * 3.14159265 * 150.0 * h * i / 48000.0));
            const auto level = [&] {
                double sum = 0;
                for (size_t p = 0; p < tone.size(); p += 480)
                {
                    e->Process(&tone[p], &tone[p], z.data());
                    if (p >= tone.size() / 2) for (float v : z) sum += v * v;
                }
                return 10 * std::log10(sum / (tone.size() / 2) + 1e-30);
            };
            e->Reset();
            const double before = level();
            e->Process(bad.data(), &tone[0], z.data());
            const double after = level();
            EXPECT(std::isfinite(after) && std::fabs(after - before) < 1.0, "after one sample of %g: %.1f dB, before %.1f", value, after, before);
        }
    }

    // On from the start: far below what 21 dB of noise suppression alone leaves.
    const auto a = Run(noise, {480}, on), b = Run(noise, {480}, ns21);
    const double ve = RmsDb(a, half, a.size()), ns = RmsDb(b, half, b.size());
    std::printf("    steady noise -45 dBFS -> smoothed NS %.1f, Voice Isolation %.1f dBFS\n", ns, ve);
    EXPECT(ve < ns - 12.0, "Voice Isolation leaves %.1f dBFS, NS alone %.1f", ve, ns);

    // Without the model: exactly the smoothed 21 dB NS (plus comfort noise), although the NS switch is off.
    {
        VoiceEnhancer::s_failCreateForTest = true;
        const auto c = Run(noise, {480}, on);
        VoiceEnhancer::s_failCreateForTest = false;
        std::vector<float> diff(c.size());
        for (size_t i = 0; i < c.size(); ++i) diff[i] = c[i] - b[i];
        const double d = RmsDb(diff, half, diff.size());
        std::printf("    without the model: differs from the smoothed NS by %.1f dBFS (the comfort noise)\n", d);
        EXPECT(std::fabs(d + 90.0) < 1.0, "difference %.1f dBFS, expected the -90 dBFS comfort noise", d);
    }

    // Switched on in the middle of a stream, model loaded by the watcher: heard after half a second, latency and
    // timing unchanged; off again: exactly the plain delay. Also toggled quickly, with and without the model.
    {
        const auto tone = Sine(frames, 1000.0f, 0.1f);
        for (int mode = 0; mode < 3; ++mode)   // 0 = once, 1 = quick toggling, 2 = quick, model never arrives
        {
            VoiceProcessor vp;
            vp.Prepare(kCh, 48000, off);
            std::vector<float> y(tone.size());
            Settings s = off;
            const int blocks = frames / 480;
            for (int k = 0; k < blocks; ++k)
            {
                s.voiceEnhance = mode == 0 ? (k >= 100 && k < 400) : k < 400 && (k / 7) % 2;
                if (mode != 2 && k == 110) vp.RequestStageParams(on);
                const size_t o = static_cast<size_t>(k) * 480 * kCh;
                vp.Process(&tone[o], &y[o], 480, s);
                EXPECT(vp.LatencyFrames() == kLat, "latency changed to %d", vp.LatencyFrames());
            }
            float step = 0;
            for (size_t i = static_cast<size_t>(kLat + 4800) * kCh; i < y.size(); i += kCh)
                step = std::max(step, std::fabs(y[i] - y[i - kCh]));
            const float clean = 0.1f * 2.0f * 3.14159265f * 1000.0f / 48000.0f;
            EXPECT(AllFinite(y) && step < 1.5f * clean, "mode %d: click while switching (step %.4f, clean %.4f)", mode, step, clean);
            const auto plain = Run(tone, {480}, off);
            const size_t late = static_cast<size_t>(420 * 480 + kLat) * kCh;
            EXPECT(std::memcmp(&y[late], &plain[late], (y.size() - late) * sizeof(float)) == 0,
                   "mode %d: switched off again, the sound is not the same as if it had never been on", mode);
        }
        // The layer really arrives: noise gets quieter 0.5 s after the model was handed over, not before.
        VoiceProcessor vp;
        vp.Prepare(kCh, 48000, off);
        std::vector<float> y(noise.size());
        // Two loops on purpose: MSVC 14.52.37025 /O2 drops the first 200 rounds of a single loop that has both
        // "if (k == 200)" and "k >= 200 ? on : off" (seen in the machine code, 2026-12-31).
        const auto run = [&](int k0, int k1, const Settings& s) {
            for (int k = k0; k < k1; ++k)
                vp.Process(&noise[static_cast<size_t>(k) * 480 * kCh], &y[static_cast<size_t>(k) * 480 * kCh], 480, s);
        };
        run(0, 200, off);
        vp.RequestStageParams(on);
        run(200, frames / 480, on);
        const auto level = [&](int k0, int k1) { return RmsDb(y, static_cast<size_t>(k0) * 480 * kCh, static_cast<size_t>(k1) * 480 * kCh); };
        std::printf("    switched on mid-stream: before %.1f, first half second %.1f, after %.1f dBFS\n", level(150, 200), level(215, 245), level(300, 600));
        EXPECT(std::fabs(level(150, 200) + 48.2) < 1.0, "not the plain microphone before (%.1f dBFS)", level(150, 200));
        EXPECT(level(215, 245) < level(150, 200) - 12.0, "the smoothed NS is not heard at once");
        EXPECT(level(300, 600) < level(215, 245) - 12.0, "the RNNoise layer never arrived");
    }

    // Comfort noise: a live but extremely quiet microphone never gives digital silence, and gets -90 dBFS.
    {
        const auto quiet = Noise(frames, -150.0f, 33);
        const auto y = Run(quiet, {480}, on);
        const double level = RmsDb(y, half, y.size());
        const int zerosRun = LongestZeroRun(y, static_cast<size_t>(kLat) + 960);
        std::printf("    very quiet mic: output %.1f dBFS, longest run of zeros %d samples\n", level, zerosRun);
        EXPECT(std::fabs(level + 90.0) < 0.5, "comfort noise at %.1f dBFS", level);
        EXPECT(zerosRun < 48, "%d zeros in a row", zerosRun);
        const auto without = Run(quiet, {480}, ns21);
        EXPECT(RmsDb(without, half, without.size()) < -120.0, "comfort noise although Voice Isolation is off");
        // The same as 16-bit samples, as programs may get it: half a step is about -96 dBFS, so it survives.
        int run = 0, worst = 0;
        for (size_t i = half; i < y.size(); i += kCh) { run = std::lround(y[i] * 32767.0f) == 0 ? run + 1 : 0; worst = std::max(worst, run); }
        std::printf("    as 16-bit samples: longest run of zeros %.1f ms\n", worst / 48.0);
        EXPECT(worst < 48 * 5, "%.1f ms of zeros in 16 bit", worst / 48.0);
    }
    // Mute (Windows or in the microphone) stays silent; the noise ends with the sound, and comes back with it.
    {
        const auto hw = Run(zeros, {480}, on);
        EXPECT(LongestZeroRun(hw, 0) == frames, "a silent microphone does not give pure silence");
        VoiceProcessor vp;
        vp.Prepare(kCh, 48000, on);
        std::vector<float> y(noise.size());
        for (int k = 0; k < frames / 480; ++k)
        {
            const size_t o = static_cast<size_t>(k) * 480 * kCh;
            vp.Process(&noise[o], &y[o], 480, on, k >= 200 && k < 400 ? VoiceProcessor::kMutedDb : 0.0f);
        }
        const double muted = RmsDb(y, static_cast<size_t>(230) * 480 * kCh, static_cast<size_t>(400) * 480 * kCh);
        const double back = RmsDb(y, static_cast<size_t>(420) * 480 * kCh, static_cast<size_t>(600) * 480 * kCh);
        std::printf("    muted in Windows: %.1f dBFS, after unmuting %.1f dBFS\n", muted, back);
        EXPECT(muted < -140.0, "muted output %.1f dBFS", muted);
        EXPECT(back > -91.0, "nothing came back after unmuting (%.1f dBFS)", back);
    }
    // Bypass stays an exact delay.
    {
        Settings byp = on;
        byp.bypass = 1;
        const auto y = Run(noise, {441}, byp);
        const size_t lag = static_cast<size_t>(kLat) * kCh;
        EXPECT(std::memcmp(&y[lag], &noise[0], (y.size() - lag) * sizeof(float)) == 0, "bypass is not a pure delay");
    }
    // Every switch at random while a tone plays: finite, no clicks.
    {
        const auto tone = Sine(frames, 1000.0f, 0.1f);
        const auto y = Run(tone, {441}, on, false, [](int k, Settings& s) {
            s.voiceEnhance = (k / 9) % 2; s.nsSmooth = (k / 4) % 2; s.nsEnabled = (k / 11) % 2;
            s.nsLevel = static_cast<uint32_t>((k / 5) % 4); s.bypass = (k / 23) % 2; s.agcEnabled = 0;
        });
        float step = 0;
        for (size_t i = static_cast<size_t>(kLat + 4800) * kCh; i < y.size(); i += kCh) step = std::max(step, std::fabs(y[i] - y[i - kCh]));
        EXPECT(AllFinite(y) && step < 3.0f * 0.1f * 2.0f * 3.14159265f * 1000.0f / 48000.0f, "click while switching everything (step %.4f)", step);
    }
}

static void TestSlotClaim()
{
    std::printf("telemetry: a slot claim takes a free slot before a stale one (2026-12-01)\n");
    // A paused microphone's slot goes stale after 5 s; a new microphone used to take it although free slots
    // were left, and the paused one had no meters after it resumed.
    auto sec = std::make_unique<telemetry::Section>();
    auto& sl = sec->slots;
    const uint64_t now = 100000;
    sl[0].key = 11;
    sl[0].tickMs = now - 6000;   // paused for 6 s
    const uint64_t claimed = now - telemetry::kClaimAgeMs;
    EXPECT(telemetry::ClaimSlotIn(*sec, 22, now) == &sl[1], "a stale slot was taken while free ones were left");
    EXPECT(sl[0].key == 11, "the paused microphone lost its slot");
    EXPECT(sl[1].tickMs == claimed && telemetry::kClaimAgeMs > 1500 && telemetry::kClaimAgeMs < telemetry::kSlotStaleMs,
           "a claimed slot must look neither current to the tray (1.5 s) nor stale");
    // The paused microphone's slot still holds its last stream's meters (here an echo alert's target).
    sl[0].values.refTargetMs = 75;
    sl[0].values.aecRunning = 1;
    const uint32_t seq0 = sl[0].seq;
    EXPECT(telemetry::ClaimSlotIn(*sec, 11, now) == &sl[0], "the resumed microphone did not get its own slot back");
    EXPECT(sl[0].values.refTargetMs == 0 && sl[0].values.aecRunning == 0 && sl[0].tickMs == claimed,
           "a resumed stream showed the previous stream's meters as current (target %.0f, tick %lld ms ago)",
           sl[0].values.refTargetMs, static_cast<long long>(now - sl[0].tickMs));
    EXPECT(sl[0].seq == seq0 + 2, "the meters were cleared outside an odd seq (%u -> %u)", seq0, sl[0].seq);
    // Another stream of the same microphone publishes (100 ms ago): a second stream keeps its meters and tick.
    sl[0].values.refTargetMs = 40;
    sl[0].tickMs = now - 100;
    EXPECT(telemetry::ClaimSlotIn(*sec, 11, now) == &sl[0] && sl[0].values.refTargetMs == 40 && sl[0].tickMs == now - 100,
           "a second stream cleared or moved the meters of a running one");
    sl[0].tickMs = now + 30;   // published after `now` was read
    EXPECT(telemetry::ClaimSlotIn(*sec, 11, now) == &sl[0] && sl[0].tickMs == now + 30, "a newer tick was moved back");
    sl[0].seq |= 1u;           // a writer holds it right now: leave it
    sl[0].tickMs = now - 6000;
    EXPECT(telemetry::ClaimSlotIn(*sec, 11, now) == &sl[0] && sl[0].values.refTargetMs == 40, "cleared under a writer");
    sl[0].seq += 1;
    for (int i = 0; i < telemetry::kMaxSlots; ++i)
    {
        sl[i].key = 100 + i;
        sl[i].tickMs = now - 1000;
    }
    sl[3].tickMs = now - 9000;
    sl[5].tickMs = now - 7000;
    EXPECT(telemetry::ClaimSlotIn(*sec, 999, now) == &sl[3], "not the longest unused stale slot");
    EXPECT(sl[3].key == 999 && sl[3].tickMs == claimed, "the stale slot was not taken over");
    sl[5].tickMs = now + 50;     // its owner published after `now` was read: fresh, not stale
    EXPECT(telemetry::ClaimSlotIn(*sec, 1000, now) == nullptr, "a slot was taken although none was stale");
    for (int i = 0; i < telemetry::kMaxSlots; ++i)
        if (i != 3) sl[i].tickMs = now + 2900;
    EXPECT(telemetry::ClaimSlotIn(*sec, 1001, now + 2900) == nullptr, "a just-claimed slot was taken before its first meters");
    EXPECT(telemetry::ClaimSlotIn(*sec, 1001, now + 3100) == &sl[3], "a claim that never published stays protected for good");
}

// A lockstep simulation as in [20]: the reference content runs `ppm` fast and arrives one chunk per capture
// block (the surplus as an extra chunk); the mic hears the sound `hearMs` after it played. Echo timing ticks
// every second.
struct TimingRun
{
    double ratePpm = 0, removedDb = 0;
    int shift = 0, shiftRequested = 0, micDelay = 0, target = 0;
    int changes = 0, shiftMoves = 0, agreements = 0, cappedAgreements = 0, firstRateAt = 0;
    bool cappedAtEnd = false;
    float lowestEchoMs = 1e9f;   // lowest clear measurement after the first 30 s
};

static TimingRun RunTiming(double ppm, int hearMs, int seconds, int initialShift = 0, int initialDelay = 0)
{
    Settings st{};
    st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
    const double rate = 1.0 + ppm * 1e-6;
    const int nCap = 48000 * seconds;
    const int nPlay = static_cast<int>(nCap * rate) + 48000;
    std::mt19937 rng(17);
    std::normal_distribution<float> g(0.0f, 0.1f);
    std::vector<float> played(static_cast<size_t>(nPlay));
    for (int i = 0; i < nPlay; ++i) played[i] = ((i / 24000) % 5 < 3) ? g(rng) : 0.0f;
    ReferenceRing ring;
    ring.Init(48000);
    auto vp = std::make_unique<VoiceProcessor>();
    vp->SetReference(&ring);
    vp->SetEchoTimingSetup(true, initialDelay, 0.0, initialShift);
    vp->Prepare(kCh, 48000, st);
    std::vector<float> mic(480 * kCh), y(480 * kCh);
    TimingRun r;
    int nextChunk = 0;
    float lp = 0;
    double echoSq = 0, outSq = 0;
    for (int b = 0; b < nCap / 480; ++b)
    {
        const int64_t now = static_cast<int64_t>(b + 1) * 480;
        const int due = static_cast<int>(static_cast<double>(now) * rate / 480.0);
        for (int k = 0; k < 2 && nextChunk < due; ++k)
        {
            ring.Write(played.data() + static_cast<size_t>(nextChunk) * 480, 480, now);
            ++nextChunk;
        }
        for (int i = 0; i < 480; ++i)
        {
            const double tPlay = (static_cast<double>(b) * 480 + i - hearMs * 48) * rate;
            const float v = tPlay >= 0 ? played[static_cast<size_t>(tPlay)] : 0.0f;
            lp += 0.3f * (v - lp);
            for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(i) * kCh + c] = 0.5f * lp;
        }
        vp->SetClock(now, 48000);
        vp->Process(mic.data(), y.data(), 480, st);
        if (b % 100 == 99)
        {
            const auto ev = vp->EchoTimingTick();
            if (ev.rateChanged)
            {
                if (!r.firstRateAt) r.firstRateAt = (b + 1) / 100;
                std::printf("      %3d s: echo slides %+.1f ppm -> rate %+.1f ppm\n", (b + 1) / 100, ev.slidePpm, ev.ratePpm);
            }
            if (ev.decision.agreedNow)
            {
                ++r.agreements;
                r.cappedAgreements += ev.decision.capped;
                r.cappedAtEnd = ev.decision.capped;
            }
            if (ev.result.valid && b >= 3000) r.lowestEchoMs = std::min(r.lowestEchoMs, ev.result.offsetMs);
            if (ev.decision.change)
            {
                ++r.changes;
                r.shiftMoves += ev.decision.refShiftSamples != 0;
                std::printf("      %3d s: echo %+.1f ms -> reference moved %+.1f ms (total %.1f), mic delay %.1f ms%s\n", (b + 1) / 100,
                            ev.decision.rawOffsetMs, ev.decision.refShiftSamples / 48.0, ev.refShiftSamples / 48.0,
                            ev.decision.delaySamples / 48.0, ev.decision.capped ? " CAPPED" : "");
            }
        }
        if (b >= (seconds - 60) * 100)   // the last minute
            for (int i = 0; i < 480; ++i)
            {
                echoSq += static_cast<double>(mic[static_cast<size_t>(i) * kCh]) * mic[static_cast<size_t>(i) * kCh];
                outSq += static_cast<double>(y[static_cast<size_t>(i) * kCh]) * y[static_cast<size_t>(i) * kCh];
            }
    }
    r.ratePpm = vp->Sync().RatePpm();
    r.removedDb = 10.0 * std::log10((echoSq + 1e-20) / (outSq + 1e-20));
    r.shift = vp->Sync().ShiftSamples();
    r.shiftRequested = vp->Sync().RequestedShiftSamples();
    r.micDelay = vp->MicDelaySamples();
    r.target = vp->Sync().TargetSamples();
    std::printf("    %+.0f ppm, heard after %d ms: rate %+.1f ppm (first change at %d s; 0 = none), reference moved %.1f ms in %d step(s), mic delay %.1f ms, "
                "%d of %d agreements capped, lowest echo %+.1f ms, last minute %.1f dB\n", ppm, hearMs, r.ratePpm, r.firstRateAt,
                r.shift / 48.0, r.shiftMoves, r.micDelay / 48.0, r.cappedAgreements, r.agreements, r.lowestEchoMs, r.removedDb);
    return r;
}

static void TestSlideBeyondMicDelay()
{
    std::printf("echo timing: the echo slides while the reference shift is in play (full review 2026-12-01)\n");
    // The microphone needs 26 / 32 ms, more than the 25 ms mic delay, so the rest goes to the reference; the
    // reference content runs +60 ppm fast and nothing is remembered yet. Every reference move used to clear
    // the slide points: the reference moved 1 ms every 17 s, the slide was first measured after the 14 ms of
    // slack were gone (at 233 s / 133 s), and the stream ended capped with nothing remembered.
    struct Case { int hearMs; double beyondMs; };
    for (const Case c : {Case{18, 1.1}, Case{12, 7.1}})
    {
        const TimingRun r = RunTiming(60.0, c.hearMs, 200);
        EXPECT(r.firstRateAt > 0 && r.firstRateAt <= 45, "the slide was first learnt at %d s, expected within 45 s", r.firstRateAt);
        EXPECT(std::fabs(r.ratePpm - 60.0) < 5.0, "rate settled at %.1f ppm, expected 60", r.ratePpm);
        EXPECT(r.cappedAgreements == 0, "%d of %d agreements capped", r.cappedAgreements, r.agreements);
        // What the slide costs until it is learnt (about 2 ms at 60 ppm) is all the reference may give on top.
        EXPECT(r.shift / 48.0 <= c.beyondMs + 4.0, "the reference moved %.1f ms, only %.1f ms are beyond the mic delay", r.shift / 48.0, c.beyondMs);
        EXPECT(r.lowestEchoMs >= 12.0f, "the echo came down to %+.1f ms after the reference", r.lowestEchoMs);
        EXPECT(r.removedDb > 30.0, "only %.1f dB echo removed", r.removedDb);
    }
}

static void TestCappedFloor()
{
    std::printf("echo timing: capped only below the 8 ms floor, with hysteresis (full review 2026-12-01)\n");
    // The controller alone. `raw0` = where the echo sits with nothing corrected; the reference can give 14 ms.
    const int kSlack = 14 * 48;
    int shiftNow = 0;
    auto agree = [&](EchoTimingController& c, float raw0) {
        EchoTimingController::Decision d;
        // 3 results of this value after up to 4 settle ticks (fewer could still agree with the previous value:
        // the steps below are smaller than the 1 ms agreement spread).
        for (int i = 0, fed = 0; i < 12 && !(d.agreedNow && fed >= 3); ++i)
        {
            if (!c.Settling()) ++fed;
            EchoTimingResult res;
            res.valid = true;
            res.offsetMs = raw0 + static_cast<float>(shiftNow + c.Delay()) / 48.0f;
            d = c.OnResult(res, kSlack - shiftNow, shiftNow);
            shiftNow += d.refShiftSamples;
        }
        return d;
    };
    {
        // 26 ms early: 40 ms needed, 39 in reach. The echo ends at +13 ms: short of the margin, not capped.
        EchoTimingController c;
        c.Reset(0);
        shiftNow = 0;
        auto d = agree(c, -26.0f);
        EXPECT(d.change && d.refShiftSamples == kSlack && d.delaySamples == EchoTimingController::kMaxDelaySamples,
               "26 ms early: reference %+.1f ms, mic delay %.1f ms, expected +14 and 25", d.refShiftSamples / 48.0, d.delaySamples / 48.0);
        EXPECT(!d.capped && std::fabs(d.echoEndMs - 13.0f) < 0.1f, "26 ms early: capped %d, echo ends %+.1f ms (expected +13, not capped)", d.capped, d.echoEndMs);
        d = agree(c, -26.0f);
        EXPECT(d.agreedNow && !d.change && !d.capped && std::fabs(d.echoEndMs - 13.0f) < 0.1f,
               "26 ms early, next agreement: change %d capped %d, echo ends %+.1f ms", d.change, d.capped, d.echoEndMs);
        // The limit and its hysteresis: capped below +8 ms, and then until the echo ends at +9 ms or later.
        d = agree(c, -30.5f);
        EXPECT(!d.capped, "echo ends %+.1f ms: capped above the floor", d.echoEndMs);
        d = agree(c, -31.2f);
        EXPECT(d.capped && d.echoEndMs < EchoTimingController::kFloorMs, "echo ends %+.1f ms: not capped below the floor", d.echoEndMs);
        d = agree(c, -30.5f);
        EXPECT(d.capped, "echo ends %+.1f ms: the flag flipped back inside the hysteresis", d.echoEndMs);
        d = agree(c, -29.9f);
        EXPECT(!d.capped, "echo ends %+.1f ms: still capped a full ms above the floor", d.echoEndMs);
        d = agree(c, -30.5f);
        EXPECT(!d.capped, "echo ends %+.1f ms: capped again above the floor", d.echoEndMs);
    }
    {
        // Far out of reach: capped at the first agreement, everything used.
        EchoTimingController c;
        c.Reset(0);
        shiftNow = 0;
        const auto d = agree(c, -40.0f);
        EXPECT(d.capped && d.change && d.refShiftSamples == kSlack && d.delaySamples == EchoTimingController::kMaxDelaySamples,
               "40 ms early: capped %d, reference %+.1f ms, mic delay %.1f ms", d.capped, d.refShiftSamples / 48.0, d.delaySamples / 48.0);
    }
    {
        // Beyond the margin's reach with the mic delay not yet at its limit (a remembered 23 ms): the last
        // 2 ms are used although they are less than a normal change, and they decide about the flag.
        EchoTimingController c;
        c.Reset(23 * 48);
        shiftNow = kSlack;
        const auto d = agree(c, -30.5f);
        EXPECT(d.change && d.delaySamples == EchoTimingController::kMaxDelaySamples && !d.capped && std::fabs(d.echoEndMs - 8.5f) < 0.1f,
               "remembered 23 ms: change %d, mic delay %.1f ms, capped %d, echo ends %+.1f ms (expected 25 ms, +8.5, not capped)",
               d.change, d.delaySamples / 48.0, d.capped, d.echoEndMs);
    }
    {
        // In reach: the margin is met exactly and the usual 3 ms rule for small changes still holds.
        EchoTimingController c;
        c.Reset(0);
        shiftNow = 0;
        auto d = agree(c, -4.0f);
        EXPECT(d.change && d.delaySamples == 18 * 48 && d.refShiftSamples == 0 && !d.capped && std::fabs(d.echoEndMs - 14.0f) < 0.1f,
               "4 ms early: mic delay %.1f ms, echo ends %+.1f ms", d.delaySamples / 48.0, d.echoEndMs);
        d = agree(c, -6.0f);
        EXPECT(d.agreedNow && !d.change && !d.capped && std::fabs(d.echoEndMs - 12.0f) < 0.1f, "2 ms earlier: change %d, echo ends %+.1f ms", d.change, d.echoEndMs);
    }

    // The whole engine: the echo 26 ms before the reference, no slide. It was capped (alert, nothing remembered)
    // with the echo at +13 ms and 59 dB removed.
    const TimingRun r = RunTiming(0.0, 4, 120);
    EXPECT(r.shift == kSlack && r.micDelay == EchoTimingController::kMaxDelaySamples, "reference moved %.1f ms, mic delay %.1f ms, expected 14 and 25",
           r.shift / 48.0, r.micDelay / 48.0);
    EXPECT(r.agreements > 60 && r.cappedAgreements == 0, "%d of %d agreements capped", r.cappedAgreements, r.agreements);
    EXPECT(r.lowestEchoMs >= 12.5f && r.lowestEchoMs <= 13.5f, "the echo sits %+.1f ms after the reference, expected about +13", r.lowestEchoMs);
    EXPECT(r.changes == 1, "%d changes, expected 1", r.changes);
    EXPECT(r.removedDb > 30.0, "only %.1f dB echo removed", r.removedDb);
}

static void TestGiveBackAmount()
{
    std::printf("reference sync: a give-back moves the reference by its amount, wherever the backlog sits (full review 2026-12-01)\n");
    // The refill after a give-back went up to the TARGET. Inside the band the backlog may sit below the target,
    // and all of that distance was added to the move: 3.0 ms asked, 6.4 ms moved, the echo 3.4 ms short of the
    // margin, and the same shift taken again 7 s later.
    // The reference is a ramp (each sample is its own index), so the output shows which sample is read, and
    // capture index - output = how old the reference is at that moment, in samples.
    for (const int below : {163, 0, -163})   // the backlog this far below the target at the give-back
    {
        ReferenceRing ring;
        ring.Init(48000);
        auto sync = std::make_unique<ReferenceSync>();
        sync->SetInitialShift(14 * 48);
        std::vector<float> chunk(480), out(480);
        int64_t written = 0;
        int b = 0;
        auto run = [&](int blocks) {   // the mean age of the reference over these blocks
            double sum = 0;
            int n = 0;
            for (int k = 0; k < blocks; ++k, ++b)
            {
                const int64_t now = static_cast<int64_t>(b + 1) * 480;
                for (int i = 0; i < 480; ++i) chunk[i] = static_cast<float>(written + i);
                written += 480;
                ring.Write(chunk.data(), 480, now);
                if (sync->Pull(ring, out.data(), 480, now, 48000))
                {
                    sum += static_cast<double>(static_cast<int64_t>(b) * 480 + 240) - out[240];
                    ++n;
                }
            }
            return n ? sum / n : -1e9;
        };
        run(300);   // settled and running, the backlog on its target
        const double ageSettled = run(50);
        // Read 1000 ppm fast or slow for 3.4 s: the backlog ends 3.4 ms below or above the target, inside the band.
        if (below != 0)
        {
            sync->SetRatePpm(below > 0 ? 1000.0 : -1000.0);
            run(340);
            sync->SetRatePpm(0.0);
        }
        run(600);   // the meter value settles (2 s smoothing)
        const double ageBefore = run(50);
        const int targetBefore = sync->TargetSamples();
        const float meterBefore = sync->BacklogSamples() - static_cast<float>(targetBefore);
        EXPECT(std::fabs((ageSettled - ageBefore) - below) < 8.0, "the backlog sits %.0f samples below the target, the test wants %d",
               ageSettled - ageBefore, below);
        const uint64_t resyncs = sync->Resyncs();
        sync->RequestShift(-144);   // give 3 ms back
        run(20);
        EXPECT(sync->ShiftSamples() == 14 * 48 - 144 && sync->TargetSamples() == targetBefore + 144,
               "shift %.1f ms, target %+.1f ms after the give-back, expected 11.0 and +3.0", sync->ShiftSamples() / 48.0,
               (sync->TargetSamples() - targetBefore) / 48.0);
        const double ageAfter = run(50);
        run(600);
        const float meterAfter = sync->BacklogSamples() - static_cast<float>(sync->TargetSamples());
        std::printf("    backlog %+.1f ms against the target: 3.0 ms given back, the reference moved %.2f ms; meter %+.1f -> %+.1f ms against the target\n",
                    -below / 48.0, (ageAfter - ageBefore) / 48.0, meterBefore / 48.0, meterAfter / 48.0);
        EXPECT(std::fabs((ageAfter - ageBefore) - 144.0) <= 3.0, "the reference moved %.1f samples, 144 were given back", ageAfter - ageBefore);
        // Target and meter keep their place against the real backlog (the band and the meters stay honest).
        EXPECT(std::fabs(meterAfter - meterBefore) < 24.0f, "the meter moved from %+.1f to %+.1f ms against the target", meterBefore / 48.0, meterAfter / 48.0);
        EXPECT(sync->Resyncs() == resyncs, "the give-back caused %llu resync(s)", static_cast<unsigned long long>(sync->Resyncs() - resyncs));
    }
}

int main()
{
    const int frames = 48000 * 4;
    const Settings def{};
    auto sig = Noise(frames, -40.0f, 1);
    AddBursts(sig);

    std::printf("[1] output independent of engine period size\n");
    auto ref = Run(sig, {480}, def);
    for (auto periods : std::vector<std::vector<int>>{{128}, {441}, {1000}, {7, 480, 333, 1024, 1}})
    {
        auto o = Run(sig, periods, def);
        EXPECT(std::memcmp(o.data(), ref.data(), o.size() * sizeof(float)) == 0, "period pattern starting %d differs", periods[0]);
    }

    std::printf("[2] in-place == separate buffers\n");
    auto inplace = Run(sig, {441}, def, true);
    EXPECT(std::memcmp(inplace.data(), ref.data(), ref.size() * sizeof(float)) == 0, "in-place result differs");

    std::printf("[3] bypass = input delayed by exactly %d samples (constant latency)\n", kLat);
    Settings byp = def; byp.bypass = 1;
    auto bo = Run(sig, {441}, byp);
    bool exact = true;
    for (size_t i = 0; i < bo.size(); ++i)
    {
        const float expected = i < static_cast<size_t>(kLat) * kCh ? 0.0f : sig[i - static_cast<size_t>(kLat) * kCh];
        exact &= (bo[i] == expected);
    }
    EXPECT(exact, "bypass is not a pure delay");

    std::printf("[4] steady noise is reduced\n");
    auto noise = Noise(frames, -40.0f, 2);
    auto no = Run(noise, {480}, def);
    const size_t half = noise.size() / 2;
    const double inDb = RmsDb(noise, half, noise.size()), outDb = RmsDb(no, half, noise.size());
    std::printf("    noise in %.1f dBFS -> out %.1f dBFS (%.1f dB reduction)\n", inDb, outDb, inDb - outDb);
    EXPECT(inDb - outDb > 6.0, "expected > 6 dB reduction");

    std::printf("[5] speech-like bursts survive (within 6 dB)\n");
    const size_t b0 = static_cast<size_t>(2.0 * 48000 + kLat + 2400) * kCh, b1 = static_cast<size_t>(2.25 * 48000 + kLat - 2400) * kCh;
    const double sigIn = RmsDb(sig, b0 - static_cast<size_t>(kLat) * kCh, b1 - static_cast<size_t>(kLat) * kCh), sigOut = RmsDb(ref, b0, b1);
    std::printf("    burst in %.1f dBFS -> out %.1f dBFS\n", sigIn, sigOut);
    EXPECT(std::fabs(sigIn - sigOut) < 6.0, "speech-like burst changed by more than 6 dB");

    std::printf("[6] high-pass: 30 Hz cut, 1 kHz passes (NS off)\n");
    Settings hpfOnly = def; hpfOnly.nsEnabled = 0;
    for (auto [hz, minCut, maxCut] : {std::tuple{30.0f, 10.0, 99.0}, std::tuple{1000.0f, -0.5, 0.5}})
    {
        auto s = Sine(frames, hz, 0.25f);
        auto o = Run(s, {480}, hpfOnly);
        const double cut = RmsDb(s, half, s.size()) - RmsDb(o, half, s.size());
        std::printf("    %.0f Hz: %.1f dB attenuation\n", hz, cut);
        EXPECT(cut > minCut && cut < maxCut, "%.0f Hz attenuation %.1f dB out of range", hz, cut);
    }

    std::printf("[6b] cleanup filter levels match their Butterworth response within 0.3 dB (NS/limiter off)\n");
    {
        // Ideal bilinear Butterworth: |H|^2 = 1 / (1 + r^(2n)), r = tan(pi f / fs) / tan(pi fc / fs) (low-pass),
        // inverted for the high-pass.
        auto ideal = [](bool highPass, double f, double fc, int order) {
            double r = std::tan(3.14159265358979 * f / 48000.0) / std::tan(3.14159265358979 * fc / 48000.0);
            if (highPass) r = 1.0 / r;
            return 10.0 * std::log10(1.0 + std::pow(r, 2.0 * order));
        };
        for (int hp = 0; hp < 2; ++hp)
            for (int level = 0; level < settings::kFilterLevels; ++level)
            {
                const auto& lv = hp ? settings::kRumble[level] : settings::kHiss[level];
                // Measured against the same chain with both filters off, so only the filter's own response
                // counts (the band split has a little ripple of its own, and a notch right at 8 kHz).
                Settings off = def; off.nsEnabled = 0; off.limiterEnabled = 0; off.hpfEnabled = 0; off.lpfEnabled = 0;
                Settings st = off;
                st.hpfEnabled = hp ? 1u : 0u; st.lpfEnabled = hp ? 0u : 1u;
                st.hpfLevel = st.lpfLevel = static_cast<uint32_t>(level);
                const std::array<float, 3> freqs = hp ? std::array<float, 3>{40.0f, lv.hz, 1000.0f}
                                                      : std::array<float, 3>{1000.0f, lv.hz == 8000.0f ? 8050.0f : lv.hz, 9700.0f};
                // (A pure tone at exactly 8 kHz = fs/6 sits on the band-split edge and can't be measured
                // this way; 50 Hz off it the chain behaves normally.)
                for (float hz : freqs)
                {
                    auto s = Sine(frames, hz, 0.25f);
                    auto o = Run(s, {480}, st), ref0 = Run(s, {480}, off);
                    const double cut = RmsDb(ref0, half, s.size()) - RmsDb(o, half, s.size());
                    const double want = ideal(hp != 0, hz, lv.hz, lv.order);
                    std::printf("    %s %d (%5.0f Hz, order %d) at %5.0f Hz: %5.1f dB (ideal %5.1f)\n", hp ? "rumble" : "hiss  ",
                                level, lv.hz, lv.order, hz, cut, want);
                    EXPECT(std::fabs(cut - want) < 0.3, "%s level %d at %.0f Hz: %.1f dB, ideal %.1f", hp ? "rumble" : "hiss", level, hz, cut, want);
                }
            }
    }

    std::printf("[6c] changing filter levels while a 100 Hz + 9 kHz tone plays stays finite and click-free\n");
    {
        auto lo = Sine(frames, 100.0f, 0.2f), hi = Sine(frames, 9000.0f, 0.2f);
        for (size_t i = 0; i < lo.size(); ++i) lo[i] += hi[i];
        Settings st = def; st.nsEnabled = 0; st.limiterEnabled = 0;
        auto o = Run(lo, {441}, st, false, [](int k, Settings& s) {
            s.hpfLevel = static_cast<uint32_t>((k / 3) % 3);
            s.lpfLevel = static_cast<uint32_t>((k / 4) % 3);
        });
        EXPECT(AllFinite(o), "non-finite output while changing levels");
        float maxStep = 0;
        for (size_t i = static_cast<size_t>(kLat + 4800) * kCh + kCh; i < o.size(); i += kCh)
            maxStep = std::max(maxStep, std::fabs(o[i] - o[i - kCh]));
        const float clean = 0.2f * 2.0f * 3.14159265f * (100.0f + 9000.0f) / 48000.0f;  // max slope of the clean sum
        std::printf("    largest sample-to-sample step %.4f (clean signal max %.4f)\n", maxStep, clean);
        EXPECT(maxStep < 1.5f * clean, "a level change produced a click");
    }

    std::printf("[7] live switching (every stage, every level, bypass) stays finite and click-free\n");
    auto tone = Sine(frames, 1000.0f, 0.25f);
    auto sw = Run(tone, {441}, def, false, [](int k, Settings& s) {
        s.hpfEnabled = (k / 7) % 2;
        s.lpfEnabled = (k / 5) % 2;
        s.nsEnabled = (k / 11) % 2;
        s.nsLevel = (k / 13) % 4;
        s.bypass = (k / 17) % 2;
        s.hpfLevel = static_cast<uint32_t>((k / 19) % 3);
        s.lpfLevel = static_cast<uint32_t>((k / 23) % 3);
    });
    EXPECT(AllFinite(sw), "non-finite output while switching");
    float maxStep = 0;
    for (size_t i = static_cast<size_t>(kLat + 4800) * kCh + kCh; i < sw.size(); i += kCh)
        maxStep = std::max(maxStep, std::fabs(sw[i] - sw[i - kCh]));
    const float sineStep = 0.25f * 2.0f * 3.14159265f * 1000.0f / 48000.0f;  // max slope of the clean tone
    std::printf("    largest sample-to-sample step %.4f (clean tone max %.4f)\n", maxStep, sineStep);
    EXPECT(maxStep < 3.0f * sineStep, "switching produced a click");

    std::printf("[8] NaN / Inf input never produces non-finite output\n");
    auto bad = sig;
    for (size_t i = 1000; i < 1100; ++i) bad[i] = (i % 2) ? NAN : INFINITY;
    EXPECT(AllFinite(Run(bad, {480}, def)), "non-finite output");

    std::printf("[8b] input gain (slider): +12 dB and -6 dB applied, changes ramp without clicks (NS/HPF off)\n");
    {
        Settings plain = def; plain.nsEnabled = 0; plain.hpfEnabled = 0;
        auto t = Sine(frames, 1000.0f, 0.05f);
        for (float g : {12.0f, -6.0f})
        {
            VoiceProcessor vp; vp.Prepare(kCh, 48000, plain);
            std::vector<float> y(t.size());
            vp.Process(t.data(), y.data(), frames, plain, g);
            const double got = RmsDb(y, half, y.size()) - RmsDb(t, half, t.size());
            std::printf("    requested %+.0f dB -> measured %+.2f dB\n", g, got);
            EXPECT(std::fabs(got - g) < 0.1, "gain %.0f dB measured %.2f", g, got);
        }
        // Slider moves every 10 periods between -17 and +30 dB: must stay click-free.
        VoiceProcessor vp; vp.Prepare(kCh, 48000, plain);
        std::vector<float> y(t.size());
        int pos = 0, k = 0;
        while (pos < frames)
        {
            const int n = std::min(441, frames - pos);
            const float g = ((k++ / 10) % 2) ? 30.0f : -17.0f;
            vp.Process(t.data() + static_cast<size_t>(pos) * kCh, y.data() + static_cast<size_t>(pos) * kCh, n, plain, g);
            pos += n;
        }
        float step = 0;
        for (size_t i = static_cast<size_t>(kLat + 4800) * kCh + kCh; i < y.size(); i += kCh)
            step = std::max(step, std::fabs(y[i] - y[i - kCh]));
        const float maxSlope = 0.05f * 31.6f * 2.0f * 3.14159265f * 1000.0f / 48000.0f;  // tone at +30 dB
        std::printf("    slider jumps -17 <-> +30 dB: largest step %.4f (tone at +30 dB max %.4f)\n", step, maxSlope);
        EXPECT(step < 1.5f * maxSlope && AllFinite(y), "slider change clicks");
    }

    std::printf("[8c] limiter: a +6 dBFS tone is held at or below -1 dBFS; off = untouched\n");
    {
        Settings lim = def; lim.nsEnabled = 0; lim.hpfEnabled = 0;
        auto loud = Sine(frames, 1000.0f, 2.0f);
        VoiceProcessor vp; vp.Prepare(kCh, 48000, lim);
        std::vector<float> y(loud.size());
        vp.Process(loud.data(), y.data(), frames, lim);
        float peak = 0;
        for (size_t i = half; i < y.size(); ++i) peak = std::max(peak, std::fabs(y[i]));
        std::printf("    peak %.3f (ceiling 0.891), reduction %.1f dB\n", peak, vp.LimiterReductionDb());
        EXPECT(peak <= 0.8913f && AllFinite(y), "limiter let %.3f through", peak);
        Settings off = lim; off.limiterEnabled = 0;
        VoiceProcessor v2; v2.Prepare(kCh, 48000, off);
        v2.Process(loud.data(), y.data(), frames, off);
        peak = 0;
        for (size_t i = half; i < y.size(); ++i) peak = std::max(peak, std::fabs(y[i]));
        EXPECT(peak > 1.9f, "limiter off still limits (peak %.3f)", peak);
    }

    std::printf("[8d] AGC2: runs finite; parameter changes swap stages live; slider ignored while AGC is on\n");
    {
        Settings agc = def; agc.agcEnabled = 1;
        auto quiet = sig;  // noise + speech-like bursts
        for (auto& v : quiet) v *= 0.1f;
        VoiceProcessor vp; vp.Prepare(kCh, 48000, agc);
        std::vector<float> y(quiet.size());
        int pos = 0, k = 0;
        while (pos < frames)
        {
            const int n = std::min(480, frames - pos);
            if (k == 100) { Settings s2 = agc; s2.agcMaxGainDb = 50; s2.agcHeadroomDb = 3; vp.RequestStageParams(s2); }
            if (k == 200) { Settings s3 = agc; s3.agcSpeedDbPerSec = 10; vp.RequestStageParams(s3); }
            vp.Process(quiet.data() + static_cast<size_t>(pos) * kCh, y.data() + static_cast<size_t>(pos) * kCh, n, agc, 30.0f);
            pos += n; ++k;
        }
        std::printf("    AGC gain at end %.1f dB, output rms %.1f dBFS (input %.1f dBFS)\n", vp.AgcGainDb(),
                    RmsDb(y, half, y.size()), RmsDb(quiet, half, quiet.size()));
        EXPECT(AllFinite(y), "AGC produced non-finite output");
        // With +30 dB slider ignored, the output must not be ~30 dB louder than AGC alone would make it.
        EXPECT(RmsDb(y, half, y.size()) < RmsDb(quiet, half, quiet.size()) + 52.0, "slider gain leaked through with AGC on");
    }

    std::printf("[9] unsupported formats stay inactive\n");
    VoiceProcessor p;
    EXPECT(!p.Prepare(2, 4000, def) && !p.IsActive(), "4 kHz should be refused");
    EXPECT(!p.Prepare(9, 48000, def), "9 channels should be refused");

    std::printf("[10] other sample rates (resampled via 48 kHz): no underruns, steady latency, tone intact, noise reduced\n");
    for (int rate : {8000, 16000, 22050, 32000, 44100, 88200, 96000, 192000})
    {
        const int n = rate * 4;
        const float toneHz = std::min(1000.0f, rate / 8.0f);
        auto run = [&](const std::vector<float>& x, Settings st, const std::vector<int>& periods, uint64_t& underruns, int& latency) {
            VoiceProcessor vp;
            vp.Prepare(kCh, rate, st, 2048);
            latency = vp.LatencyFrames();
            std::vector<float> y(x.size());
            int pos = 0, k = 0;
            while (pos < n)
            {
                const int len = std::min(periods[static_cast<size_t>(k++) % periods.size()], n - pos);
                vp.Process(x.data() + static_cast<size_t>(pos) * kCh, y.data() + static_cast<size_t>(pos) * kCh, len, st);
                pos += len;
            }
            underruns = vp.Underruns();
            return y;
        };
        // Tone through bypass: must come out as a clean delayed copy (only resampler filtering).
        std::vector<float> tone(static_cast<size_t>(kCh) * n);
        for (int f = 0; f < n; ++f)
            for (int c = 0; c < kCh; ++c)
                tone[static_cast<size_t>(f) * kCh + c] = 0.25f * std::sin(2.0f * 3.14159265f * toneHz * f / rate);
        uint64_t ur = 0; int lat = 0;
        Settings b = def; b.bypass = 1;
        auto y = run(tone, b, {rate / 100, 7, rate / 100 + 13, 1024, 333}, ur, lat);
        // Distortion: least-squares fit of a sine at the tone frequency (any phase = any fractional
        // delay); everything left over is distortion, glitches or dropouts.
        const double w = 2.0 * 3.14159265358979 * toneHz / rate;
        double ss = 0, sc = 0, cc = 0, ys = 0, yc = 0;
        for (int f = n / 2; f < n; ++f)
        {
            const double s = std::sin(w * f), c = std::cos(w * f), v = y[static_cast<size_t>(f) * kCh];
            ss += s * s; sc += s * c; cc += c * c; ys += v * s; yc += v * c;
        }
        const double det = ss * cc - sc * sc, A = (ys * cc - yc * sc) / det, B = (yc * ss - ys * sc) / det;
        double fitPow = 0, resPow = 0;
        for (int f = n / 2; f < n; ++f)
        {
            const double fit = A * std::sin(w * f) + B * std::cos(w * f), v = y[static_cast<size_t>(f) * kCh];
            fitPow += fit * fit; resPow += (v - fit) * (v - fit);
        }
        const double best = -10.0 * std::log10(fitPow / (resPow + 1e-30));
        // Delay from the fitted phase, unwrapped to the period nearest the reported latency.
        const double period = rate / toneHz;
        double d = std::fmod(-std::atan2(B, A) / w, period);
        if (d < 0) d += period;
        d += std::round((lat - d) / period) * period;
        const int bestD = static_cast<int>(std::lround(d));
        // Steady noise through the full chain must be reduced.
        auto nz = Noise(n, -40.0f, 7);
        uint64_t ur2 = 0; int lat2 = 0;
        auto ny = run(nz, def, {rate / 100}, ur2, lat2);
        const double red = RmsDb(nz, nz.size() / 2, nz.size()) - RmsDb(ny, ny.size() / 2, ny.size());
        std::printf("    %6d Hz: latency %4d frames (best match %4d), tone SNR %5.1f dB, noise -%4.1f dB, underruns %llu/%llu\n",
                    rate, lat, bestD, -best, red, ur, ur2);
        EXPECT(ur == 0 && ur2 == 0, "%d Hz: underruns", rate);
        EXPECT(-best > 40.0, "%d Hz: tone SNR %.1f dB too low (resampler path broken?)", rate, -best);
        EXPECT(std::abs(bestD - lat) <= 3, "%d Hz: reported latency %d vs measured %d", rate, lat, bestD);
        EXPECT(red > 3.0, "%d Hz: noise not reduced (%.1f dB)", rate, red);
    }

    // ----------------------------------------------------------------- AEC3
    // Feeds the processor block by block, pushing the matching farEnd-end block into the reference ring
    // first (as AcceptInput does before APOProcess in the engine).
    auto runAec = [&](const std::vector<float>& mic, const std::vector<float>& farEnd, Settings st, bool withRef,
                      std::function<void(int, Settings&)> perBlock = nullptr) {
        ReferenceRing ring;
        ring.Init(48000);
        VoiceProcessor vp;
        vp.SetReference(withRef ? &ring : nullptr);
        vp.Prepare(kCh, 48000, st);
        std::vector<float> y(mic.size());
        const int n = static_cast<int>(mic.size() / kCh);
        ring.Write(farEnd.data(), 480);   // the reference arrives one block ahead (a real system has a backlog)
        for (int pos = 0, k = 0; pos < n; pos += 480, ++k)
        {
            if (perBlock) perBlock(k, st);
            if (pos + 960 <= n) ring.Write(farEnd.data() + pos + 480, 480);
            vp.Process(mic.data() + static_cast<size_t>(pos) * kCh, y.data() + static_cast<size_t>(pos) * kCh, 480, st);
        }
        return y;
    };

    std::printf("[11] latency with and without AEC3 matches the reported %d samples (NS/HPF/AGC/limiter off)\n", kLat);
    {
        Settings plain = def; plain.nsEnabled = 0; plain.hpfEnabled = 0; plain.lpfEnabled = 0; plain.limiterEnabled = 0;
        const int n = 48000;
        std::vector<float> mic(static_cast<size_t>(kCh) * n, 0.0f), farEnd(n, 0.0f);
        for (int f = 9600; f < n; f += 9600) for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(f) * kCh + c] = 0.5f;
        for (bool withRef : {false, true})
        {
            auto y = runAec(mic, farEnd, plain, withRef);
            int peakAt = -1; float peak = 0;
            for (int f = 19200; f < 28800; ++f)
                if (std::fabs(y[static_cast<size_t>(f) * kCh]) > peak) { peak = std::fabs(y[static_cast<size_t>(f) * kCh]); peakAt = f; }
            std::printf("    %s: impulse at 19200 -> output peak at %d (delay %d)\n", withRef ? "AEC3 path " : "stand-in  ", peakAt, peakAt - 19200);
            EXPECT(peakAt - 19200 == kLat, "%s delay %d != reported %d", withRef ? "AEC3" : "stand-in", peakAt - 19200, kLat);
        }
    }

    std::printf("[12] echo cancellation: farEnd-end echo removed, near-end talker kept\n");
    {
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.limiterEnabled = 0;
        const int n = 48000 * 12;
        // Far end: speech-like noise bursts (on 300 ms / off 200 ms), 10 s.
        std::mt19937 rng(11);
        std::normal_distribution<float> g(0.0f, 0.1f);
        std::vector<float> farEnd(n, 0.0f);
        for (int f = 0; f < n; ++f) if ((f / 24000) % 5 < 3 && f < 48000 * 10) farEnd[f] = g(rng);
        // Echo path: 30 ms delay, -6 dB, simple low-pass (a speaker+room stand-in).
        std::vector<float> echo(n, 0.0f);
        float lp = 0.0f;
        for (int f = 1440; f < n; ++f) { lp += 0.3f * (farEnd[f - 1440] - lp); echo[f] = 0.5f * lp; }
        // Near end: a quieter 440 Hz talker during the last 2 s only (no farEnd-end then).
        std::vector<float> mic(static_cast<size_t>(kCh) * n);
        for (int f = 0; f < n; ++f)
        {
            const float nearSig = f >= 48000 * 10 ? 0.05f * std::sin(2.0f * 3.14159265f * 440.0f * f / 48000.0f) : 0.0f;
            for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(f) * kCh + c] = echo[f] + nearSig;
        }
        auto off = st; off.aecEnabled = 0;
        auto yOn = runAec(mic, farEnd, st, true);
        auto yOff = runAec(mic, farEnd, off, true);
        // Echo-only window after convergence: 6..10 s (shifted by the latency).
        const size_t e0 = static_cast<size_t>(48000 * 6 + kLat) * kCh, e1 = static_cast<size_t>(48000 * 10 + kLat) * kCh;
        const double echoOff = RmsDb(yOff, e0, e1), echoOn = RmsDb(yOn, e0, e1);
        // Near-end window: 10.5..12 s.
        const size_t n0 = static_cast<size_t>(48000 * 10.5 + kLat) * kCh, n1 = static_cast<size_t>(n) * kCh;
        const double nearOff = RmsDb(yOff, n0, n1), nearOn = RmsDb(yOn, n0, n1);
        std::printf("    echo  : AEC off %.1f dBFS -> AEC on %.1f dBFS (%.1f dB removed)\n", echoOff, echoOn, echoOff - echoOn);
        std::printf("    talker: AEC off %.1f dBFS -> AEC on %.1f dBFS\n", nearOff, nearOn);
        EXPECT(echoOff - echoOn > 20.0, "only %.1f dB echo removal", echoOff - echoOn);
        EXPECT(std::fabs(nearOff - nearOn) < 3.0, "near-end talker changed by %.1f dB", nearOn - nearOff);
        EXPECT(AllFinite(yOn), "non-finite AEC output");
    }

    std::printf("[12b] room size: a reverberant echo (tail ~150 ms after a 30 ms delay) with small / medium / large filters\n");
    {
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0; st.agcEnabled = 0;
        const int n = 48000 * 12;
        std::mt19937 rng(23);
        std::normal_distribution<float> g(0.0f, 0.1f);
        std::vector<float> farEnd(n, 0.0f);
        for (int f = 0; f < n; ++f) if ((f / 24000) % 5 < 3) farEnd[f] = g(rng);
        // Room: direct sound after 30 ms, then a reflection every ~1 ms decaying 60 dB over 150 ms (random signs).
        struct Tap { int delay; float gain; };
        std::vector<Tap> taps{{1440, 0.5f}};
        std::uniform_int_distribution<int> jitter(-12, 12);
        for (int k = 1; k * 48 <= 7200; ++k)
        {
            const float decay = std::pow(10.0f, -3.0f * (k * 48) / 7200.0f);  // -60 dB at 150 ms
            taps.push_back({1440 + k * 48 + jitter(rng), (rng() & 1 ? 0.25f : -0.25f) * decay});
        }
        std::vector<float> mic(static_cast<size_t>(kCh) * n, 0.0f);
        for (int f = 0; f < n; ++f)
        {
            float e = 0.0f;
            for (const Tap& t : taps) if (f >= t.delay) e += t.gain * farEnd[f - t.delay];
            for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(f) * kCh + c] = e;
        }
        // The suppressor hides almost any residual when nobody talks at the near end, so the output level says
        // little about the filter length. AEC3's own ERLE (the linear filter's echo reduction) shows how much of
        // the tail the filter models: that part is removed without touching the near-end voice.
        auto off = st; off.aecEnabled = 0;
        const auto yOff = runAec(mic, farEnd, off, true);
        const size_t e0 = static_cast<size_t>(48000 * 7 + kLat) * kCh, e1 = static_cast<size_t>(48000 * 12) * kCh;
        const double echoOff = RmsDb(yOff, e0, e1);
        const char* names[3] = {"small  (13 blocks,  52 ms)", "medium (20 blocks,  80 ms)", "large  (30 blocks, 120 ms)"};
        double erle[3] = {};
        for (uint32_t room = 0; room < 3; ++room)
        {
            Settings on = st; on.aecRoom = room;
            ReferenceRing ring;
            ring.Init(48000);
            VoiceProcessor vp;
            vp.SetReference(&ring);
            vp.Prepare(kCh, 48000, on);
            std::vector<float> yOn(mic.size());
            double sum = 0; int count = 0;
            for (int pos = 0; pos < n; pos += 480)
            {
                ring.Write(farEnd.data() + pos, 480);
                vp.Process(mic.data() + static_cast<size_t>(pos) * kCh, yOn.data() + static_cast<size_t>(pos) * kCh, 480, on);
                VoiceProcessor::Meters m;
                if (vp.TakeMeters(m) && pos >= 48000 * 7) { sum += m.echoRemovedDb; ++count; }
            }
            erle[room] = count ? sum / count : 0;
            const double echoOn = RmsDb(yOn, e0, e1);
            std::printf("    %s: linear filter %5.1f dB, output %5.1f dB removed\n", names[room], erle[room], echoOff - echoOn);
            EXPECT(echoOff - echoOn > 15.0, "room %u: only %.1f dB echo removal", room, echoOff - echoOn);
            EXPECT(AllFinite(yOn), "room %u: non-finite AEC output", room);
        }
        EXPECT(erle[2] > erle[0] + 1.0, "large room filter not better than small on a long tail (%.1f vs %.1f dB)", erle[2], erle[0]);
    }

    std::printf("[13] stuck / bursty / drifting devices: the echo reference stays bounded and AEC recovers\n");
    {
        // A timeline in "real" 10 ms ticks. The playback device plays `played` (silence while it is stuck)
        // and hands it to the echo reference; the capture device records the echo of what was played.
        // Each scenario decides per tick how many reference samples arrive and whether capture runs.
        constexpr int kTicks = 1600;          // 16 s
        constexpr int kEchoDelay = 2400;      // 50 ms speaker -> room -> mic
        struct Scenario
        {
            const char* name;
            double renderRate;                // reference samples per capture sample (clock drift)
            std::function<bool(int)> renderStuck, captureStuck;
            std::function<int(int)> burst;    // extra ticks of reference delivered at once at this tick
        };
        auto never = [](int) { return false; };
        auto between = [](int a, int b) { return [a, b](int t) { return t >= a && t < b; }; };
        const Scenario scenarios[] = {
            {"playback stuck 2 s", 1.0, between(600, 800), never, nullptr},
            {"capture stuck 2 s", 1.0, never, between(600, 800), nullptr},
            {"both stuck 2 s", 1.0, between(600, 800), between(600, 800), nullptr},
            {"reference late then 1 s burst", 1.0, between(600, 700), never, [](int t) { return t == 700 ? 100 : 0; }},
            {"playback clock +0.1 %", 1.001, never, never, nullptr},
            {"playback clock +100 ppm", 1.0001, never, never, nullptr},
            {"playback clock +20 ppm", 1.00002, never, never, nullptr},
            {"playback clock -100 ppm", 0.9999, never, never, nullptr},
            {"playback clock -0.1 %", 0.999, never, never, nullptr},
        };
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
        for (const Scenario& sc : scenarios)
        {
            // Far-end source (speech-like bursts), indexed in playback samples.
            const int srcLen = static_cast<int>(kTicks * 480 * 1.01) + 48000 * 2;
            std::mt19937 rng(5);
            std::normal_distribution<float> g(0.0f, 0.1f);
            std::vector<float> src(static_cast<size_t>(srcLen));
            for (int i = 0; i < srcLen; ++i) src[i] = ((i / 24000) % 5 < 3) ? g(rng) : 0.0f;

            double results[2] = {};
            size_t maxAvail = 0;
            uint64_t underruns = 0;
            double worstMs = 0;
            bool finite = true;
            for (int aecOn = 0; aecOn < 2; ++aecOn)
            {
                Settings s = st; s.aecEnabled = static_cast<uint32_t>(aecOn);
                ReferenceRing ring;
                ring.Init(48000);
                VoiceProcessor vp;
                vp.SetReference(&ring);
                vp.Prepare(kCh, 48000, s);
                // played[t] for every capture-clock sample (what the speaker emits at that instant).
                std::vector<float> played(static_cast<size_t>(kTicks) * 480, 0.0f);
                std::vector<float> pending;      // reference held back by a stuck-then-bursting device
                double renderPos = 0;            // playback samples consumed so far
                std::vector<float> y(static_cast<size_t>(kTicks) * 480 * kCh, 0.0f), mic(480 * kCh);
                float lp = 0;
                LARGE_INTEGER freq, t0, t1;
                QueryPerformanceFrequency(&freq);
                for (int t = 0; t < kTicks; ++t)
                {
                    // Playback side for this tick.
                    const bool rStuck = sc.renderStuck(t);
                    const double next = renderPos + 480 * sc.renderRate;
                    const int a = static_cast<int>(renderPos), b = static_cast<int>(next);
                    if (!rStuck)
                    {
                        for (int i = 0; i < 480; ++i)
                            played[static_cast<size_t>(t) * 480 + i] = src[static_cast<size_t>(a + static_cast<int>(i * sc.renderRate))];
                        ring.Write(src.data() + a, static_cast<size_t>(b - a));
                        renderPos = next;
                    }
                    else if (sc.burst)  // the device kept playing, but its reference is delivered late
                    {
                        for (int i = 0; i < 480; ++i)
                            played[static_cast<size_t>(t) * 480 + i] = src[static_cast<size_t>(a + i)];
                        pending.insert(pending.end(), src.begin() + a, src.begin() + b);
                        renderPos = next;
                    }
                    if (sc.burst && sc.burst(t) > 0)
                    {
                        ring.Write(pending.data(), pending.size());
                        pending.clear();
                    }
                    maxAvail = std::max(maxAvail, ring.Available());

                    // Capture side: the mic hears the echo of what was played 50 ms earlier.
                    for (int i = 0; i < 480; ++i)
                    {
                        const long long idx = static_cast<long long>(t) * 480 + i - kEchoDelay;
                        lp += 0.3f * ((idx >= 0 ? played[static_cast<size_t>(idx)] : 0.0f) - lp);
                        for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(i) * kCh + c] = 0.5f * lp;
                    }
                    if (sc.captureStuck(t))
                        continue;  // those mic samples are lost; the playback side kept running
                    QueryPerformanceCounter(&t0);
                    vp.Process(mic.data(), y.data() + static_cast<size_t>(t) * 480 * kCh, 480, s);
                    QueryPerformanceCounter(&t1);
                    worstMs = std::max(worstMs, 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart);
                }
                finite = finite && AllFinite(y);
                // Echo left 3..7 s after the event (11..15 s); the drift cases measure the same window.
                results[aecOn] = RmsDb(y, static_cast<size_t>(1100) * 480 * kCh, static_cast<size_t>(1500) * 480 * kCh);
                if (aecOn) underruns = vp.ReferenceUnderruns();
            }
            const double removed = results[0] - results[1];
            std::printf("    %-30s echo removed %5.1f dB after recovery, reference queue max %5zu (cap 48000), ref underruns %4llu, worst call %.2f ms\n",
                        sc.name, removed, maxAvail, static_cast<unsigned long long>(underruns), worstMs);
            EXPECT(finite, "%s: non-finite output", sc.name);
            EXPECT(maxAvail <= 48000, "%s: reference queue exceeded its capacity", sc.name);
            EXPECT(std::fabs(sc.renderRate - 1.0) > 0.0005 || removed > 15.0, "%s: only %.1f dB echo removal after recovery", sc.name, removed);
        }
    }

    std::printf("[14] settings hammered from another thread while processing (stage swaps, seqlock reads)\n");
    {
        Settings base = def; base.agcEnabled = 1;
        settings::Publish(base);
        ReferenceRing ring;
        ring.Init(48000);
        VoiceProcessor vp;
        vp.SetReference(&ring);
        vp.Prepare(kCh, 48000, base);
        std::atomic<bool> stop{false};
        std::atomic<int> changes{0};
        std::thread watcher([&] {
            Settings s = base;
            for (int i = 0; !stop.load(); ++i)
            {
                s.agcMaxGainDb = 20 + (i % 30);              // AGC2 rebuild
                s.aecStrength = static_cast<uint32_t>(i % 3); // AEC3 rebuild
                s.aecRoom = static_cast<uint32_t>((i / 3) % 3);
                s.nsLevel = static_cast<uint32_t>(i % 4);
                s.nsSmooth = static_cast<uint32_t>((i / 2) % 2);
                s.voiceEnhance = static_cast<uint32_t>((i / 5) % 2);
                settings::Publish(s);
                VoiceProcessor::OnSettingsChanged(s);
                ++changes;
                std::this_thread::sleep_for(std::chrono::microseconds(500 + (i % 7) * 300));
            }
        });
        auto noise = Noise(48000 * 4, -30.0f, 3);
        std::vector<float> y(noise.size()), refBlock(480, 0.01f);
        double worstMs = 0;
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        // Keep processing (looping the noise) until the watcher has made plenty of changes.
        for (int pos = 0, blocks = 0; changes.load() < 300 && blocks < 200000; pos = (pos + 480) % (48000 * 4), ++blocks)
        {
            ring.Write(refBlock.data(), 480);
            const Settings cur = settings::Current();
            QueryPerformanceCounter(&t0);
            vp.Process(noise.data() + static_cast<size_t>(pos) * kCh, y.data() + static_cast<size_t>(pos) * kCh, 480, cur);
            QueryPerformanceCounter(&t1);
            worstMs = std::max(worstMs, 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart);
        }
        stop = true;
        watcher.join();
        std::printf("    %d settings changes while processing, output finite: %s, worst call %.2f ms\n", changes.load(),
                    AllFinite(y) ? "yes" : "NO", worstMs);
        EXPECT(changes.load() >= 300, "watcher only made %d changes", changes.load());
        EXPECT(AllFinite(y), "non-finite output under concurrent settings changes");
        settings::Publish(Settings{});
    }

    std::printf("[15] echo timeline: 10 s steps, quiet steps marked, summary over playing steps only\n");
    {
        EchoTimeline tl;
        tl.Reset();
        // 6 minutes of meters (100 ms each): playing at 30 dB, then 1 min nothing playing, then 40 dB,
        // with a NaN thrown in; AEC off for the last 10 s (ignored).
        for (int m = 0; m < 3600; ++m)
        {
            const int sec = m / 10;
            const bool quiet = sec >= 120 && sec < 180;
            const float erle = m == 50 ? NAN : (sec < 120 ? 30.0f : 40.0f);
            tl.Add(erle, quiet ? -90.0f : -30.0f, sec < 350);
        }
        std::vector<std::string> lines;
        tl.Report([&](const char* l) { lines.emplace_back(l); });
        for (const auto& l : lines) std::printf("    %s\n", l.c_str());
        EXPECT(lines.size() == 3, "expected a summary + 2 timeline lines, got %zu", lines.size());
        EXPECT(!lines.empty() && lines[0].find("avg 35.9 dB, min 30.0, max 40.0 over 29 of 36 steps") != std::string::npos,
               "summary wrong: %s", lines.empty() ? "" : lines[0].c_str());
        EXPECT(lines.size() == 3 && lines[1].rfind("  00:00  30", 0) == 0 && lines[1].find("  .") != std::string::npos,
               "timeline line wrong: %s", lines.size() > 1 ? lines[1].c_str() : "");
    }

    std::printf("[16] speech meter (for the tray's activity dots): a 0..1 probability, low on steady noise, also with AGC off\n");
    {
        for (const bool agc : {true, false})
        {
            Settings s{};
            s.agcEnabled = agc ? 1u : 0u;
            VoiceProcessor p;
            p.Prepare(kCh, 48000, s);
            const auto in = Noise(48000 * 5, -50.0f, 7);
            std::vector<float> out(in.size());
            float lo = 1.0f, hi = 0.0f, last = 0.0f;
            int meters = 0;
            for (int pos = 0; pos < 48000 * 5; pos += 480)
            {
                const size_t off = static_cast<size_t>(pos) * kCh;
                p.Process(in.data() + off, out.data() + off, 480, s);
                VoiceProcessor::Meters m;
                if (p.TakeMeters(m))
                {
                    ++meters;
                    lo = std::min(lo, m.speech);
                    hi = std::max(hi, m.speech);
                    last = m.speech;
                }
            }
            std::printf("    AGC %-3s: %d meters, speech %.2f..%.2f, last %.2f\n", agc ? "on" : "off", meters, lo, hi, last);
            EXPECT(meters >= 45, "too few meters (%d)", meters);
            EXPECT(std::isfinite(lo) && std::isfinite(hi) && lo >= 0.0f && hi <= 1.0f, "speech out of range");
            EXPECT(last < 0.5f, "steady noise reads as speech (%.2f)", last);
        }
    }

    std::printf("[17] mic mute and a broken slider value: mute gives silence (also with AGC on); NaN never reaches the output\n");
    {
        for (const bool agc : {true, false})
        {
            Settings s{};
            s.agcEnabled = agc ? 1u : 0u;
            VoiceProcessor p;
            p.Prepare(kCh, 48000, s);
            const auto in = Noise(48000 * 2, -20.0f, 11);
            std::vector<float> out(in.size());
            for (int pos = 0; pos < 48000 * 2; pos += 480)
            {
                const size_t off = static_cast<size_t>(pos) * kCh;
                p.Process(in.data() + off, out.data() + off, 480, s, VoiceProcessor::kMutedDb);
            }
            const double muted = RmsDb(out, out.size() / 2, out.size());
            std::printf("    AGC %-3s muted: %.1f dBFS\n", agc ? "on" : "off", muted);
            EXPECT(muted < -100.0, "muted output not silent (%.1f dBFS)", muted);
        }
        Settings s{};
        VoiceProcessor p;
        p.Prepare(kCh, 48000, s);
        const auto in = Noise(48000 * 2, -20.0f, 12);
        std::vector<float> out(in.size());
        bool finite = true;
        for (int pos = 0; pos < 48000 * 2; pos += 480)
        {
            const size_t off = static_cast<size_t>(pos) * kCh;
            p.Process(in.data() + off, out.data() + off, 480, s, pos < 48000 ? std::numeric_limits<float>::quiet_NaN() : 0.0f);
            for (size_t i = off; i < off + 480 * kCh; ++i) finite &= std::isfinite(out[i]);
        }
        const double level = RmsDb(out, out.size() / 2, out.size());
        std::printf("    NaN slider then 0 dB: all samples finite=%d, output %.1f dBFS\n", finite ? 1 : 0, level);
        EXPECT(finite && level > -60.0, "NaN slider corrupted the output");
    }

    std::printf("[18] automatic echo timing: an echo that comes too early is lined up, everything else is left alone\n");
    {
        struct TimingRun { std::vector<float> y; int delay = 0; int shift = 0; int changes = 0; int latency = 0; int latencyStart = 0; };
        // Runs with a tick every 100 blocks (1 s), like the effect's timer.
        auto runTiming = [&](const std::vector<float>& mic, const std::vector<float>& farEnd, Settings st, bool automatic,
                             int initial = 0, bool withRef = true) {
            ReferenceRing ring;
            ring.Init(48000);
            VoiceProcessor vp;
            vp.SetReference(withRef ? &ring : nullptr);
            vp.SetEchoTimingSetup(automatic, initial);
            vp.Prepare(kCh, 48000, st);
            TimingRun r;
            r.latencyStart = vp.LatencyFrames();
            r.y.resize(mic.size());
            const int n = static_cast<int>(mic.size() / kCh);
            ring.Write(farEnd.data(), 480);   // one block ahead, like runAec
            for (int pos = 0, k = 0; pos + 480 <= n; pos += 480, ++k)
            {
                if (pos + 960 <= n) ring.Write(farEnd.data() + pos + 480, 480);
                vp.Process(mic.data() + static_cast<size_t>(pos) * kCh, r.y.data() + static_cast<size_t>(pos) * kCh, 480, st);
                if (k % 100 == 99 && vp.EchoTimingTick().decision.change) ++r.changes;
            }
            r.delay = vp.MicDelaySamples();
            r.shift = vp.Sync().ShiftSamples();
            r.latency = vp.LatencyFrames();
            return r;
        };
        const int n = 48000 * 24;
        std::mt19937 rng(31);
        std::normal_distribution<float> g(0.0f, 0.1f);
        std::vector<float> farEnd(n, 0.0f);
        for (int f = 0; f < n; ++f) if ((f / 24000) % 5 < 3) farEnd[f] = g(rng);
        // Echo = low-passed far end at -6 dB, `shift` samples AFTER the reference (negative = before).
        auto makeMic = [&](int shift, float nearSineAmp, float echoGain) {
            std::vector<float> mic(static_cast<size_t>(kCh) * n, 0.0f);
            float lp = 0.0f;
            for (int f = 0; f < n; ++f)
            {
                const int src = f - shift;
                lp += 0.3f * ((src >= 0 && src < n ? farEnd[src] : 0.0f) - lp);
                const float v = echoGain * lp + nearSineAmp * std::sin(2.0f * 3.14159265f * 100.0f * f / 48000.0f);
                for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(f) * kCh + c] = v;
            }
            return mic;
        };
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
        const size_t e0 = static_cast<size_t>(48000 * 18) * kCh, e1 = static_cast<size_t>(48000 * 23) * kCh;

        // a) echo 4 ms BEFORE the reference -> mic delayed ~18 ms (the 14 ms margin), and the echo is removed much better.
        {
            auto mic = makeMic(-192, 0.0f, 0.5f);
            auto on = runTiming(mic, farEnd, st, true), off = runTiming(mic, farEnd, st, false);
            auto aecOff = st; aecOff.aecEnabled = 0;
            auto raw = runTiming(mic, farEnd, aecOff, false);
            const double echo = RmsDb(raw.y, e0, e1), withAuto = RmsDb(on.y, e0, e1), without = RmsDb(off.y, e0, e1);
            std::printf("    echo -4 ms: mic delay %.1f ms + reference moved %.1f ms (%d change), latency %d -> %d; echo removed %.1f dB with vs %.1f dB without\n",
                        on.delay / 48.0, on.shift / 48.0, on.changes, on.latencyStart, on.latency, echo - withAuto, echo - without);
            EXPECT(on.delay + on.shift >= 18 * 48 - 48 && on.delay + on.shift <= 18 * 48 + 48, "delay %.2f + shift %.2f ms, expected ~18 in total",
                   on.delay / 48.0, on.shift / 48.0);
            EXPECT(on.shift == 0, "the reference moved %.1f ms although the mic delay alone reaches", on.shift / 48.0);
            EXPECT(on.changes == 1, "%d delay changes, expected 1", on.changes);
            EXPECT(on.latency == kLat && on.latencyStart == kLat, "latency %d (start %d), expected the fixed %d", on.latency, on.latencyStart, kLat);
            EXPECT(echo - withAuto > (echo - without) + 10.0, "automatic timing gained only %.1f dB", without - withAuto);
            EXPECT(AllFinite(on.y), "non-finite output");
        }
        // b) echo 16 ms after the reference (the built-in mic): untouched.
        {
            auto r = runTiming(makeMic(768, 0.0f, 0.5f), farEnd, st, true);
            std::printf("    echo +16 ms: mic delay %.1f ms\n", r.delay / 48.0);
            EXPECT(r.delay == 0 && r.changes == 0, "delay %d changes %d", r.delay, r.changes);
        }
        // c) speakers silent, and d) speakers playing but no echo in the mic (headset): untouched.
        {
            std::vector<float> silent(n, 0.0f);
            auto r1 = runTiming(makeMic(-192, 0.0f, 0.5f), silent, st, true);
            auto noise = Noise(n, -40.0f, 77);
            auto r2 = runTiming(noise, farEnd, st, true);
            std::printf("    speakers silent: delay %.1f ms; no echo in the mic: delay %.1f ms\n", r1.delay / 48.0, r2.delay / 48.0);
            EXPECT(r1.delay == 0 && r2.delay == 0, "delay without an echo (%d / %d)", r1.delay, r2.delay);
        }
        // e) remembered delay: applied from the first sample and reported; ignored without a reference.
        {
            Settings byp = st; byp.bypass = 1;
            std::vector<float> imp(static_cast<size_t>(kCh) * 48000, 0.0f), quiet(48000, 0.0f);
            for (int c = 0; c < kCh; ++c) imp[static_cast<size_t>(9600) * kCh + c] = 0.5f;
            auto r = runTiming(imp, quiet, byp, true, 576);
            int peakAt = -1;
            for (int f = 0; f < 48000; ++f) if (r.y[static_cast<size_t>(f) * kCh] > 0.25f) { peakAt = f; break; }
            auto noRef = runTiming(imp, quiet, byp, true, 576, false);
            std::printf("    remembered 12 ms: impulse delay %d (reported %d); without reference reported %d\n", peakAt - 9600,
                        r.latencyStart, noRef.latencyStart);
            EXPECT(peakAt - 9600 == kLat && r.latencyStart == kLat && noRef.latencyStart == kLat,
                   "the total latency must stay %d with a remembered mic delay", kLat);
        }
        // f) the switch is crossfaded: no step in a 100 Hz tone (bypass shows the raw delayed mic).
        {
            Settings byp = st; byp.bypass = 1;
            auto mic = makeMic(-192, 0.2f, 0.05f);
            auto r = runTiming(mic, farEnd, byp, true);
            float jumpIn = 0, jumpOut = 0;
            for (size_t i = kCh; i < mic.size(); i += kCh)
            {
                jumpIn = std::max(jumpIn, std::fabs(mic[i] - mic[i - kCh]));
                jumpOut = std::max(jumpOut, std::fabs(r.y[i] - r.y[i - kCh]));
            }
            // After the change the output is the input delayed by exactly kLat again (the padding moved too).
            float err = 0;
            for (size_t f = static_cast<size_t>(48000 * 20); f < mic.size() / kCh; ++f)
                err = std::max(err, std::fabs(r.y[f * kCh] - mic[(f - kLat) * kCh]));
            std::printf("    switch (delay %.1f ms): largest sample step in %.4f, out %.4f; output = input delayed %d afterwards: max error %.6f\n",
                        r.delay / 48.0, jumpIn, jumpOut, kLat, err);
            EXPECT(r.changes == 1 && jumpOut < jumpIn * 1.5f, "audible step at the delay change");
            EXPECT(err < 1e-6f, "output timing moved after a mic delay change (error %.6f)", err);
        }
        // g) the estimator's cost (it runs on a worker thread once per second).
        {
            EchoTimingEstimator est;
            std::vector<float> a(EchoTimingEstimator::kSpan), b(EchoTimingEstimator::kSpan);
            for (size_t i = 0; i < a.size(); ++i) { a[i] = g(rng); b[i] = g(rng); }
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 20; ++i) est.Estimate(a.data(), b.data());
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 20;
            std::printf("    one measurement: %.0f us (once per second, off the audio thread)\n", us);
        }
    }

    std::printf("[19] cost per 10 ms block on this machine (informational; the audio thread has 10 ms)\n");
    {
        std::printf("    CPU: AVX2 %s (WebRTC picks its AVX2 kernels at runtime; SSE2 otherwise)\n",
                    webrtc::cpu_info::Supports(webrtc::cpu_info::ISA::kAVX2) ? "detected" : "not detected");
        const int n = 48000 * 20;
        std::mt19937 rng(5);
        std::normal_distribution<float> g(0.0f, 0.05f);
        std::vector<float> farEnd(n), mic(static_cast<size_t>(kCh) * n);
        for (int f = 0; f < n; ++f)
        {
            farEnd[f] = g(rng);
            for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(f) * kCh + c] = 0.3f * farEnd[f] + 0.01f * g(rng);
        }
        auto bench = [&](const char* name, Settings st, bool withRef, int rate = 48000) {
            ReferenceRing ring;
            ring.Init(48000);
            VoiceProcessor vp;
            vp.SetReference(withRef ? &ring : nullptr);
            vp.Prepare(kCh, rate, st);
            const int block = rate / 100;
            std::vector<float> y(static_cast<size_t>(kCh) * block);
            std::vector<double> us;
            ring.Write(farEnd.data(), 480);
            for (int pos = 0; pos + block <= n; pos += block)
            {
                if (pos + 960 <= n) ring.Write(farEnd.data() + pos + 480, 480);
                const auto t0 = std::chrono::steady_clock::now();
                vp.Process(mic.data() + static_cast<size_t>(pos) * kCh, y.data(), block, st);
                us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
            }
            us.erase(us.begin(), us.begin() + 100);  // warm-up
            std::sort(us.begin(), us.end());
            double sum = 0;
            for (double v : us) sum += v;
            std::printf("    %-34s mean %5.0f us (%4.1f %% of one core), p99 %5.0f us, max %5.0f us\n", name, sum / us.size(),
                        sum / us.size() / 100.0, us[us.size() * 99 / 100], us.back());
        };
        Settings all = def; all.aecEnabled = 1; all.nsEnabled = 1; all.agcEnabled = 1; all.limiterEnabled = 1;
        bench("everything on (AEC with speakers)", all, true);
        Settings medium = all; medium.aecRoom = 1;
        bench("everything on, medium room", medium, true);
        Settings large = all; large.aecRoom = 2;
        bench("everything on, large room", large, true);
        Settings noAec = all; noAec.aecEnabled = 0;
        bench("AEC switched off (reference kept)", noAec, true);
        bench("no speaker reference (no AEC3)", all, false);
        Settings smooth = all; smooth.nsSmooth = 1;
        bench("everything on, NS smoothed", smooth, true);
        Settings enhance = all; enhance.voiceEnhance = 1;
        bench("everything on, Voice Isolation", enhance, true);
        Settings noNs = all; noNs.nsEnabled = 0;
        bench("NS switched off", noNs, true);
        Settings none = all; none.aecEnabled = 0; none.nsEnabled = 0; none.agcEnabled = 0; none.hpfEnabled = 0; none.lpfEnabled = 0;
        none.limiterEnabled = 0;
        bench("all switched off (reference kept)", none, true);
        bench("everything on, 32 kHz mic (resampled)", all, true, 32000);
    }

    std::printf("[20] reference sync: the reference content runs faster/slower than the mic (as measured: +60 ppm)\n");
    {
        // Event simulation on the capture clock (ticks = capture samples, 48000 per second); the mic hears the
        // echo 30 ms after the sound was played; 6 minutes, echo timing ticking every second (the rate is learnt
        // from the echo slide). Two delivery models:
        // - timely:   each 480-sample chunk is delivered when it has finished playing (stamped then);
        // - lockstep: as measured on a Realtek laptop: one chunk per capture block, and the surplus (deficit)
        //   comes as an extra (missing) chunk whenever it reaches a whole chunk.
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
        constexpr int kSeconds = 360;
        struct Case { double ppm; bool lockstep; };
        for (const Case cs : {Case{60.0, true}, Case{-150.0, true}, Case{62.0, false}, Case{-150.0, false}, Case{0.0, true}})
        {
            const double ppm = cs.ppm;
            const double rate = 1.0 + ppm * 1e-6;   // playback samples per capture sample
            const int nCap = 48000 * kSeconds;
            const int nPlay = static_cast<int>(nCap * rate) + 48000;
            std::mt19937 rng(17);
            std::normal_distribution<float> g(0.0f, 0.1f);
            std::vector<float> played(static_cast<size_t>(nPlay));
            for (int i = 0; i < nPlay; ++i) played[i] = ((i / 24000) % 5 < 3) ? g(rng) : 0.0f;
            ReferenceRing ring;
            ring.Init(48000);
            VoiceProcessor vp;
            vp.SetReference(&ring);
            vp.SetEchoTimingSetup(true, 0);
            vp.Prepare(kCh, 48000, st);
            std::vector<float> mic(480 * kCh), y(480 * kCh);
            double echoSq = 0, outSq = 0;
            int nextChunk = 0;
            uint64_t resyncsLate = 0, dryLate = 0;
            float lp = 0;
            for (int b = 0; b < nCap / 480; ++b)
            {
                const int64_t now = static_cast<int64_t>(b + 1) * 480;
                const auto deliver = [&](int64_t at) {
                    ring.Write(played.data() + static_cast<size_t>(nextChunk) * 480, 480, at);
                    ++nextChunk;
                };
                if (cs.lockstep)
                {
                    // Content played by now = now * rate; deliver whole chunks of it, but at most one per block
                    // more than one (the extra packet), never more than what has played.
                    const int due = static_cast<int>(static_cast<double>(now) * rate / 480.0);
                    for (int k = 0; k < 2 && nextChunk < due; ++k) deliver(now);
                }
                else
                    while (static_cast<double>(nextChunk + 1) * 480 / rate <= static_cast<double>(now))
                        deliver(static_cast<int64_t>(std::llround((nextChunk + 1) * 480 / rate)));
                for (int i = 0; i < 480; ++i)
                {
                    // Capture sample (b*480+i) hears what was played 30 ms (1440 capture samples) earlier.
                    const double tPlay = (static_cast<double>(b) * 480 + i - 1440) * rate;
                    const float v = tPlay >= 0 ? played[static_cast<size_t>(tPlay)] : 0.0f;
                    lp += 0.3f * (v - lp);
                    for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(i) * kCh + c] = 0.5f * lp;
                }
                vp.SetClock(now, 48000);
                vp.Process(mic.data(), y.data(), 480, st);
                if (b % 100 == 99)
                {
                    const auto ev = vp.EchoTimingTick();
                    if (ev.rateChanged)
                        std::printf("      %3d s: echo slides %+.1f ppm -> rate %+.1f ppm\n", (b + 1) / 100, ev.slidePpm, ev.ratePpm);
                    if (ev.decision.change)
                        std::printf("      %3d s: echo %+.1f ms -> reference moved %+.1f ms (total %.1f), mic delay %.1f ms%s\n", (b + 1) / 100,
                                    ev.decision.rawOffsetMs, ev.decision.refShiftSamples / 48.0, ev.refShiftSamples / 48.0,
                                    ev.decision.delaySamples / 48.0, ev.decision.capped ? " CAPPED" : "");
                }
                if (b == 120 * 100) { resyncsLate = vp.Sync().Resyncs(); dryLate = vp.ReferenceUnderruns(); }
                if (b >= (kSeconds - 60) * 100)   // the last minute
                    for (int i = 0; i < 480; ++i)
                    {
                        echoSq += static_cast<double>(mic[static_cast<size_t>(i) * kCh]) * mic[static_cast<size_t>(i) * kCh];
                        outSq += static_cast<double>(y[static_cast<size_t>(i) * kCh]) * y[static_cast<size_t>(i) * kCh];
                    }
            }
            resyncsLate = vp.Sync().Resyncs() - resyncsLate;
            dryLate = vp.ReferenceUnderruns() - dryLate;
            const double removed = 10.0 * std::log10((echoSq + 1e-20) / (outSq + 1e-20));
            std::printf("    %+6.0f ppm %-8s: rate %+6.1f ppm, %llu resync(s) (%llu after 2 min), %llu dry block(s) (%llu after 2 min), backlog %.1f ms (target %.1f); last minute %.1f dB\n",
                        ppm, cs.lockstep ? "lockstep" : "timely", vp.Sync().RatePpm(), static_cast<unsigned long long>(vp.Sync().Resyncs()),
                        static_cast<unsigned long long>(resyncsLate), static_cast<unsigned long long>(vp.ReferenceUnderruns()),
                        static_cast<unsigned long long>(dryLate), vp.Sync().BacklogSamples() / 48.0, vp.Sync().TargetSamples() / 48.0, removed);
            EXPECT(std::fabs(vp.Sync().RatePpm() - ppm) < 5.0, "rate settled at %.1f ppm, expected %.0f", vp.Sync().RatePpm(), ppm);
            EXPECT(resyncsLate == 0 && dryLate == 0, "%llu resyncs / %llu dry blocks after 2 min", static_cast<unsigned long long>(resyncsLate),
                   static_cast<unsigned long long>(dryLate));
            EXPECT(removed > 30.0, "only %.1f dB echo removed", removed);
        }
    }

    TestBacklogValidity();
    TestMeterSentinel();
    TestSlotClaim();

    {
        std::printf("reference sync: capture pause, then idle speakers (2026-11-28 regression)\n");
        // Clocked like the real APO (48000 ticks per second). The reference keeps arriving while capture is
        // paused for 2 s; later the speakers go idle for 1 s. The old code learnt the whole pause as one
        // "write chunk" and the next re-settle put the target at 100 ms (backlog stuck near 80 ms).
        ReferenceRing ring;
        ring.Init(48000);
        ReferenceSync sync;
        std::vector<float> chunk(480, 0.1f), out(480);
        int64_t peakTarget = 0, idleTarget = 0;
        for (int b = 0; b < 30 * 100; ++b)
        {
            const int64_t now = static_cast<int64_t>(b + 1) * 480;
            const bool capturePaused = b >= 1000 && b < 1200;   // 10..12 s
            const bool speakersIdle = b >= 1500 && b < 1600;    // 15..16 s
            if (!speakersIdle) ring.Write(chunk.data(), 480, now);
            if (!capturePaused) sync.Pull(ring, out.data(), 480, now, 48000);
            if (b > 1700) peakTarget = std::max<int64_t>(peakTarget, sync.TargetSamples());
            if (speakersIdle) idleTarget = std::max<int64_t>(idleTarget, sync.TargetSamples());
        }
        std::printf("    target %.1f ms (peak after recovery %.1f), backlog %.1f ms, %llu capture pause(s), largest write %.1f ms\n",
                    sync.TargetSamples() / 48.0, peakTarget / 48.0, sync.BacklogSamples() / 48.0,
                    static_cast<unsigned long long>(sync.CaptureGaps()), sync.PeakChunkSamples() / 48.0);
        EXPECT(idleTarget <= ReferenceSync::kStartCap, "idle speakers raised the target to %.1f ms", idleTarget / 48.0);
        EXPECT(sync.CaptureGaps() == 1, "%llu capture pauses seen, expected 1", static_cast<unsigned long long>(sync.CaptureGaps()));
        EXPECT(peakTarget <= ReferenceSync::kStartCap + 960, "target rose to %.1f ms after the pause", peakTarget / 48.0);
        EXPECT(std::fabs(sync.BacklogSamples() - sync.TargetSamples()) <= 480, "backlog %.1f ms vs target %.1f ms",
               sync.BacklogSamples() / 48.0, sync.TargetSamples() / 48.0);

        // The reference shift survives re-settles, also when the first write after a pause carries two packets
        // (seen live: the 20 ms write lifted the floor and only 4.8 of a 14 ms shift was left).
        ReferenceRing ring2;
        ring2.Init(48000);
        ReferenceSync shifted;
        shifted.SetInitialShift(14 * 48);
        for (int b = 0; b < 20 * 100; ++b)
        {
            const int64_t now = static_cast<int64_t>(b + 1) * 480;
            const bool capturePaused = b >= 1000 && b < 1300;
            if (b == 1300) ring2.Write(chunk.data(), 480, now - 240);   // two packets in one go on resume
            ring2.Write(chunk.data(), 480, now);
            if (!capturePaused) shifted.Pull(ring2, out.data(), 480, now, 48000);
        }
        std::printf("    with a 14 ms shift: moved %.1f ms after the pause, target %.1f ms, backlog %.1f ms\n", shifted.ShiftSamples() / 48.0,
                    shifted.TargetSamples() / 48.0, shifted.BacklogSamples() / 48.0);
        EXPECT(shifted.ShiftSamples() == 14 * 48, "shift %.1f ms after the pause, expected 14", shifted.ShiftSamples() / 48.0);
        EXPECT(shifted.CaptureGaps() == 1, "%llu capture pauses", static_cast<unsigned long long>(shifted.CaptureGaps()));

        // Review 2026-11-28: a 60 ms scheduling stall (capture called late, then catching up) is not a pause:
        // the queued reference belongs to the delayed mic audio and must be kept.
        {
            ReferenceRing r3;
            r3.Init(48000);
            ReferenceSync st;
            int64_t clock = 0;
            for (int b = 0; b < 10 * 100; ++b)
            {
                clock += 480;
                r3.Write(chunk.data(), 480, clock);
                if (b == 500) { for (int k = 0; k < 6; ++k) { clock += 480; r3.Write(chunk.data(), 480, clock); } }  // 60 ms late
                st.Pull(r3, out.data(), 480, clock, 48000);
                if (b == 500) for (int k = 0; k < 6; ++k) st.Pull(r3, out.data(), 480, clock, 48000);   // catching up
            }
            std::printf("    60 ms stall: %llu capture pause(s), %llu dry block(s), target %.1f ms\n", static_cast<unsigned long long>(st.CaptureGaps()),
                        static_cast<unsigned long long>(st.DryBlocks()), st.TargetSamples() / 48.0);
            EXPECT(st.CaptureGaps() == 0, "a 60 ms stall counted as a capture pause");
        }
        // Review 2026-11-28: a remembered shift larger than fits must not eat the jitter bump of a later hiccup.
        {
            ReferenceRing r4;
            r4.Init(48000);
            ReferenceSync st;
            st.SetInitialShift(30 * 48);   // more than 40 ms - floor allows
            int64_t clock = 0;
            for (int b = 0; b < 10 * 100; ++b)
            {
                clock += 480;
                if (b < 400 || b > 402) r4.Write(chunk.data(), 480, clock);   // a three-packet hiccup...
                if (b == 403) for (int k = 0; k < 3; ++k) r4.Write(chunk.data(), 480, clock);   // ...made up late
                st.Pull(r4, out.data(), 480, clock, 48000);
            }
            std::printf("    remembered 30 ms shift: applied %.1f ms, requested now %.1f ms, target %.1f ms, slack %.1f ms\n",
                        st.ShiftSamples() / 48.0, st.RequestedShiftSamples() / 48.0, st.TargetSamples() / 48.0, st.SlackSamples() / 48.0);
            EXPECT(st.RequestedShiftSamples() == st.ShiftSamples(), "an impossible shift request stayed pending");
            EXPECT(st.TargetSamples() > 40 * 48 - st.ShiftSamples(), "the jitter bump was trimmed away (target %.1f ms)", st.TargetSamples() / 48.0);
        }
    }

    {
        std::printf("echo timing: echo 24 ms BEFORE the reference (beyond the 25 ms mic delay): the reference covers the rest\n");
        // Clocked, lockstep delivery, 0 ppm. The mic hears the sound 6 ms after it played, but the reference
        // sits in the queue, so AEC3 sees the echo about 24 ms early. Needed: about 38 ms with the 14 ms margin:
        // the mic delay gives its 25 ms first, the reference backlog shrinks for the other 13 (floor ~25 ms).
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
        constexpr int kSeconds = 90;
        const int nCap = 48000 * kSeconds;
        std::mt19937 rng(23);
        std::normal_distribution<float> g(0.0f, 0.1f);
        std::vector<float> played(static_cast<size_t>(nCap) + 48000);
        for (size_t i = 0; i < played.size(); ++i) played[i] = ((i / 24000) % 5 < 3) ? g(rng) : 0.0f;
        ReferenceRing ring;
        ring.Init(48000);
        VoiceProcessor vp;
        vp.SetReference(&ring);
        vp.SetEchoTimingSetup(true, 0);
        vp.Prepare(kCh, 48000, st);
        std::vector<float> mic(480 * kCh), y(480 * kCh);
        double echoSq = 0, outSq = 0;
        float lp = 0;
        bool capped = false;
        for (int b = 0; b < nCap / 480; ++b)
        {
            const int64_t now = static_cast<int64_t>(b + 1) * 480;
            ring.Write(played.data() + static_cast<size_t>(b) * 480, 480, now);
            for (int i = 0; i < 480; ++i)
            {
                const int t = b * 480 + i - 288;   // heard 6 ms after it played (an extreme case)
                const float v = t >= 0 ? played[static_cast<size_t>(t)] : 0.0f;
                lp += 0.3f * (v - lp);
                for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(i) * kCh + c] = 0.5f * lp;
            }
            vp.SetClock(now, 48000);
            vp.Process(mic.data(), y.data(), 480, st);
            if (b % 100 == 99)
            {
                const auto ev = vp.EchoTimingTick();
                if (ev.decision.change)
                    std::printf("      %3d s: echo %+.1f ms -> reference moved %.1f ms (total %.1f), mic delay %.1f ms%s\n", (b + 1) / 100,
                                ev.decision.rawOffsetMs, ev.decision.refShiftSamples / 48.0, ev.refShiftSamples / 48.0,
                                ev.decision.delaySamples / 48.0, ev.decision.capped ? " CAPPED" : "");
                if (ev.decision.agreedNow) capped = ev.decision.capped;
            }
            if (b >= (kSeconds - 30) * 100)
                for (int i = 0; i < 480; ++i)
                {
                    echoSq += static_cast<double>(mic[static_cast<size_t>(i) * kCh]) * mic[static_cast<size_t>(i) * kCh];
                    outSq += static_cast<double>(y[static_cast<size_t>(i) * kCh]) * y[static_cast<size_t>(i) * kCh];
                }
        }
        const double removed = 10.0 * std::log10((echoSq + 1e-20) / (outSq + 1e-20));
        const double total = (vp.MicDelaySamples() + vp.Sync().ShiftSamples()) / 48.0;
        std::printf("    reference moved %.1f ms, mic delay %.1f ms (total %.1f), backlog target %.1f ms, latency %d; last 30 s %.1f dB\n",
                    vp.Sync().ShiftSamples() / 48.0, vp.MicDelaySamples() / 48.0, total, vp.Sync().TargetSamples() / 48.0,
                    vp.LatencyFrames(), removed);
        EXPECT(vp.Sync().ShiftSamples() > 0, "the reference did not move");
        EXPECT(vp.MicDelaySamples() >= 24 * 48, "mic delay %.1f ms: it must be used up before the reference moves", vp.MicDelaySamples() / 48.0);
        EXPECT(total >= 36.0 && total <= 40.0, "total compensation %.1f ms, expected ~38", total);
        EXPECT(!capped, "still capped");
        EXPECT(removed > 30.0, "only %.1f dB echo removed", removed);
        EXPECT(vp.LatencyFrames() == kLat, "latency %d, expected the fixed %d", vp.LatencyFrames(), kLat);
    }

    {
        std::printf("echo timing: a remembered reference shift that is not needed is given back\n");
        // A stream starts with a 14 ms shift remembered from another situation, but here the echo comes 6 ms
        // before the reference at the full backlog: the mic delay alone (20 ms) reaches the margin, so the
        // backlog returns to 40 ms (it is what absorbs late reference packets).
        Settings st = def; st.nsEnabled = 0; st.hpfEnabled = 0; st.lpfEnabled = 0; st.limiterEnabled = 0;
        constexpr int kSeconds = 60;
        const int nCap = 48000 * kSeconds;
        std::mt19937 rng(29);
        std::normal_distribution<float> g(0.0f, 0.1f);
        std::vector<float> played(static_cast<size_t>(nCap) + 48000);
        for (size_t i = 0; i < played.size(); ++i) played[i] = ((i / 24000) % 5 < 3) ? g(rng) : 0.0f;
        ReferenceRing ring;
        ring.Init(48000);
        VoiceProcessor vp;
        vp.SetReference(&ring);
        vp.SetEchoTimingSetup(true, 0, 0.0, 14 * 48);
        vp.Prepare(kCh, 48000, st);
        std::vector<float> mic(480 * kCh), y(480 * kCh);
        double echoSq = 0, outSq = 0;
        float lp = 0;
        int changes = 0;
        for (int b = 0; b < nCap / 480; ++b)
        {
            const int64_t now = static_cast<int64_t>(b + 1) * 480;
            ring.Write(played.data() + static_cast<size_t>(b) * 480, 480, now);
            for (int i = 0; i < 480; ++i)
            {
                const int t = b * 480 + i - 1152;   // heard 24 ms after it played
                const float v = t >= 0 ? played[static_cast<size_t>(t)] : 0.0f;
                lp += 0.3f * (v - lp);
                for (int c = 0; c < kCh; ++c) mic[static_cast<size_t>(i) * kCh + c] = 0.5f * lp;
            }
            vp.SetClock(now, 48000);
            vp.Process(mic.data(), y.data(), 480, st);
            if (b % 100 == 99)
            {
                const auto ev = vp.EchoTimingTick();
                if (ev.decision.change)
                {
                    ++changes;
                    std::printf("      %3d s: echo %+.1f ms -> reference moved %+.1f ms (total %.1f), mic delay %.1f ms\n", (b + 1) / 100,
                                ev.decision.rawOffsetMs, ev.decision.refShiftSamples / 48.0, ev.refShiftSamples / 48.0, ev.decision.delaySamples / 48.0);
                }
            }
            if (b >= (kSeconds - 30) * 100)
                for (int i = 0; i < 480; ++i)
                {
                    echoSq += static_cast<double>(mic[static_cast<size_t>(i) * kCh]) * mic[static_cast<size_t>(i) * kCh];
                    outSq += static_cast<double>(y[static_cast<size_t>(i) * kCh]) * y[static_cast<size_t>(i) * kCh];
                }
        }
        const double removed = 10.0 * std::log10((echoSq + 1e-20) / (outSq + 1e-20));
        std::printf("    reference shift %.1f ms, mic delay %.1f ms, backlog target %.1f ms, %d change(s); last 30 s %.1f dB\n",
                    vp.Sync().ShiftSamples() / 48.0, vp.MicDelaySamples() / 48.0, vp.Sync().TargetSamples() / 48.0, changes, removed);
        EXPECT(vp.Sync().ShiftSamples() == 0, "shift %.1f ms kept although not needed", vp.Sync().ShiftSamples() / 48.0);
        EXPECT(vp.Sync().TargetSamples() == ReferenceSync::kStartCap, "backlog target %.1f ms, expected 40", vp.Sync().TargetSamples() / 48.0);
        EXPECT(std::abs(vp.MicDelaySamples() - 20 * 48) <= 48, "mic delay %.1f ms, expected ~20", vp.MicDelaySamples() / 48.0);
        EXPECT(changes == 1, "%d changes, expected 1", changes);
        EXPECT(removed > 30.0, "only %.1f dB echo removed", removed);
        EXPECT(vp.LatencyFrames() == kLat, "latency %d, expected the fixed %d", vp.LatencyFrames(), kLat);
    }

    TestSmoothNs();
    TestNoiseSwitch();
    TestSettingsRegistry();
    TestStackUse();
    TestSplitRnnoise();
    TestVoiceEnhance();
    TestSlideBeyondMicDelay();
    TestCappedFloor();
    TestGiveBackAmount();

    std::printf(g_failures == 0 ? "ALL PASSED\n" : "%d FAILURE(S)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
