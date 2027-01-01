// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>

// User settings, stored as DWORDs in HKLM\SOFTWARE\WebrtcVoiceApo (key ACL lets Users write,
// so the settings app needs no elevation). A watcher in audiodg re-reads the key whenever it
// changes and publishes a snapshot that the real-time thread reads lock-free (seqlock).
struct Settings
{
    uint32_t bypass = 0;        // 1 = whole chain bypassed (latency kept constant)
    // Cleanup filters (registry "CleanupFilters": 0 = off, 1 = rumble, 2 = hiss, 3 = both [default]), first in the chain.
    // Each has three levels (registry "RumbleLevel" / "HissLevel", see settings::kRumble / kHiss). The level is
    // kept while a filter is off, so switching it back on returns to the same level.
    uint32_t hpfEnabled = 1;    // "rumble": high-pass
    uint32_t hpfLevel = 1;      // 0 = gentle, 1 = normal [default], 2 = strong
    uint32_t lpfEnabled = 1;    // "hiss": low-pass
    uint32_t lpfLevel = 0;      // 0 = gentle [default], 1 = normal, 2 = strong
    uint32_t nsEnabled = 1;     // WebRTC noise suppression
    uint32_t nsLevel = 1;       // 0 = 6 dB, 1 = 12 dB, 2 = 18 dB, 3 = 21 dB
    uint32_t nsSmooth = 0;      // 1 = noise suppression evens out its gains across neighbouring frequencies (less warbling)
    uint32_t voiceEnhance = 0;  // 1 = Voice Isolation: replaces noise suppression (nsEnabled, nsLevel and nsSmooth keep
                                // their values, but are not used) by 21 dB smoothed suppression + RNNoise
    uint32_t voiceEnhanceResume = 0;   // not 0 = the one-switch views (tray, Windows Settings) switched Voice Isolation off:
                                // their switch brings it back, with nsEnabled as it was (1 = on, 2 = off). An explicit choice in the full settings clears it.
    uint32_t gainMode = 0;      // mic volume slider in software (effect pack only):
                                // 0 = auto (not for USB/Bluetooth, whose volume is in hardware), 1 = always, 2 = never
                                // While AGC2 is on, the slider gain is not applied (AGC sets the level).
    uint32_t agcEnabled = 0;    // WebRTC AGC2 adaptive digital gain (after NS)
    int32_t agcHeadroomDb = 5;      // 0..20      presets: gentle 8 / normal 5 / strong 3
    int32_t agcMaxGainDb = 30;      // 1..50      presets: gentle 20 / normal 30 / strong 50
    int32_t agcSpeedDbPerSec = 6;   // 1..30      presets: gentle 3 / normal 6 / strong 10
    int32_t agcNoiseCeilingDbfs = -50; // -80..-20 presets: gentle -60 / normal -50 / strong -45
    uint32_t limiterEnabled = 1;    // -1 dBFS safety limiter, last in the chain
    uint32_t aecEnabled = 1;        // WebRTC AEC3 (Communications streams with an echo reference)
    uint32_t aecStrength = 1;       // 0 = gentle, 1 = normal, 2 = strong (AEC3-Echo-Canceller presets)
    uint32_t aecRoom = 0;           // echo tail: 0 = small (13 blocks), 1 = medium (20), 2 = large (30)

    bool operator==(const Settings&) const = default;

    // Noise suppression and Voice Isolation as ONE switch (tray, Windows Settings): off switches both off, on brings
    // back the one that was in use.
    bool NoiseOn() const noexcept { return nsEnabled || voiceEnhance; }
    void SwitchNoise(bool on) noexcept
    {
        if (on == NoiseOn()) return;
        if (on)
        {
            nsEnabled = voiceEnhanceResume == 2 ? 0u : 1u;
            voiceEnhance = voiceEnhanceResume ? 1u : 0u;
            voiceEnhanceResume = 0;
        }
        else
        {
            voiceEnhanceResume = !voiceEnhance ? 0u : nsEnabled ? 1u : 2u;
            nsEnabled = voiceEnhance = 0;
        }
    }

    // Defaults live in HKLM\SOFTWARE\WebrtcVoiceApo; a microphone with custom settings has its own full
    // set under ...\Devices\{endpoint-guid} (value "Custom" = 1). device = nullptr -> the defaults.
    static Settings ReadFromRegistry(const wchar_t* device = nullptr) noexcept;  // clamps ranges
    // Writes every value (settings app / effect). Returns a Win32 error code (ERROR_SUCCESS on success).
    static LONG WriteToRegistry(const Settings& s, const wchar_t* device = nullptr) noexcept;
    static bool IsDeviceCustom(const wchar_t* device) noexcept;
    // custom = true: the microphone gets its own settings (starting from the current defaults the first
    // time); false: it follows the defaults again (its custom values are kept for next time).
    static LONG SetDeviceCustom(const wchar_t* device, bool custom, const wchar_t* name = nullptr) noexcept;
};

namespace settings
{
    inline constexpr wchar_t kRegistryPath[] = L"SOFTWARE\\WebrtcVoiceApo";

    // Cleanup filter levels: Butterworth, corner = -3 dB point, order 1/2/3 = 6/12/18 dB per octave.
    struct FilterLevel { float hz; int order; };
    inline constexpr int kFilterLevels = 3;
    inline constexpr FilterLevel kRumble[kFilterLevels]{{60.0f, 2}, {80.0f, 2}, {120.0f, 3}};     // high-pass
    inline constexpr FilterLevel kHiss[kFilterLevels]{{10000.0f, 1}, {9000.0f, 2}, {8000.0f, 3}};  // low-pass

    // Starts the registry watcher once per process (idempotent, non-RT callers only).
    void EnsureWatcher() noexcept;
    bool WatcherStarted() noexcept;

    inline constexpr int kMaxDevices = 32;  // distinct microphones per audiodg lifetime with their own snapshot

    // Non-RT: start tracking a microphone (endpoint GUID "{...}"); returns its index for Current(),
    // or -1 when the table is full (that microphone then follows the defaults).
    int RegisterDevice(const wchar_t* device) noexcept;

    // Lock-free read of the latest snapshot (safe on the real-time thread). -1 = the defaults.
    Settings Current(int deviceIndex = -1) noexcept;

    // For tests: publish a snapshot directly.
    void Publish(const Settings& s) noexcept;

    // Called on the watcher thread (non-RT) after each change, e.g. to rebuild stages that allocate.
    using ChangeHook = void (*)(const Settings&);
    void SetChangeHook(ChangeHook hook) noexcept;
}
