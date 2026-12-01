// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
// Microphone status (spec section 3, F2-F4): one definition of Bypassed / Echo timing / Working / Idle per
// microphone, shared by the tray icon, the flyout, the settings window and the tray log. Also the icon's worst
// state and blink, the hover text, the picker labels and which microphone a window opens on.
// Pure: no clock, no audio, no registry. The caller passes what it read and the time in milliseconds
// (GetTickCount64). Not thread-safe: the caller serialises the calls on one Model.
#include "../src/Telemetry.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace micstatus
{
    // Ordered: a larger value is worse (the icon shows the worst; the hover text lists the worst first).
    enum class State { Idle, Working, EchoTiming, Bypassed };

    inline constexpr uint64_t kBypassOnMs = 2000;   // Bypassed: on after 2 s of the condition, off at once
    inline constexpr uint64_t kMaxPassGapMs = 1500; // a longer gap between two passes counts as only this much of it
    inline constexpr uint64_t kLongGapMs = 5000;    // a gap this long (sleep and resume, a stalled watcher)...
    inline constexpr uint64_t kResumeHoldMs = 8000; // ...lets no new bypass show for this long after it
    inline constexpr uint64_t kEchoOffMs = 2000;    // Echo timing: on at once, off 2 s after the condition ends
    inline constexpr uint64_t kBlinkMs = 60000;     // a bypass blinks for its first 60 s, or until the flyout opens
    inline constexpr size_t kTipChars = 127;        // NOTIFYICONDATA szTip holds 128 including the NUL

    // ---- echo alert: one rule for the flyout's echo row and the icon
    // Reference running and sound playing (reference >= -70 dBFS), and the echo came too early to line up, or
    // a valid backlog (>= 0; negative = not available) is above target + 20 ms, or the target is above 60 ms.
    enum class EchoCause { None, TooEarly, Backlog, Target };
    EchoCause EchoAlertCause(const telemetry::Values& v);
    inline bool EchoAlert(const telemetry::Values& v) { return EchoAlertCause(v) != EchoCause::None; }

    // ---- one pass of the watcher
    struct MicInput
    {
        std::wstring guid;        // endpoint GUID "{...}" (the state is kept per GUID)
        std::wstring name;        // display name
        bool usesEffect = false;  // WebRTC Audio Engine is selected for it
        bool connected = false;   // active endpoint
        int activeSessions = 0;   // Active capture sessions on it, not counting the system-sounds session
        std::optional<telemetry::Values> telemetry;   // set when a fresh telemetry slot is this microphone's
    };

    struct MicView
    {
        std::wstring guid, name;
        State state = State::Idle;
        uint64_t sinceMs = 0;      // when `state` began
        bool watched = false;      // connected and uses the effect: only those get a state other than Idle
        bool inUse = false;        // at least one active session
        bool processed = false;    // watched and its telemetry is fresh
        bool unknown = false;      // all slots busy and none is this microphone's: cannot tell, never flagged
        int activeSessions = 0;
        EchoCause echoCause = EchoCause::None;   // while Echo timing: what raised it
        telemetry::Values echoValues{};          // while Echo timing: the values that raised it (the red text)
    };

    // A state change, for the tray log (start and end lines).
    struct Transition
    {
        std::wstring guid, name;
        State from = State::Idle, to = State::Idle;
        uint64_t durationMs = 0;       // how long `from` lasted
        int activeSessions = 0;        // at the change
        bool processedBefore = false;  // to Bypassed: the effect processed it in the pass just before the bypass began
    };

    class Model
    {
    public:
        // One pass with every microphone the caller watches. A microphone missing from `mics` ends its state.
        // allSlotsBusy: all telemetry slots are fresh (a microphone without one is "unknown").
        // Returns the state changes in input order, then those of microphones that disappeared.
        std::vector<Transition> Update(const std::vector<MicInput>& mics, bool allSlotsBusy, uint64_t nowMs);
        // The flyout became visible: bypasses running now stop blinking (steady red); a later bypass blinks again.
        void FlyoutOpened(uint64_t nowMs);
        // Tray exit: every state ends (to Idle), so the log gets its end lines. Forgets everything.
        std::vector<Transition> EndAll(uint64_t nowMs);

        const std::vector<MicView>& Mics() const { return m_view; }   // the last pass, in input order
        State IconState() const;                                       // the worst state of all microphones
        // The icon blinks while any bypass is in its blink phase (until BlinkUntilMs). With "Animation effects"
        // off the caller shows steady red instead.
        uint64_t BlinkUntilMs() const;   // 0 = nothing blinks
        bool Blinking(uint64_t nowMs) const { return nowMs < BlinkUntilMs(); }
        std::wstring HoverText() const;

    private:
        struct Track
        {
            std::wstring guid, name;
            State state = State::Idle;
            uint64_t since = 0;
            bool bypassCond = false, processedBefore = false, prevProcessed = false;
            uint64_t bypassMs = 0;   // how long the condition has held, each gap counted as at most kMaxPassGapMs
            bool echo = false;
            uint64_t echoLast = 0;
            EchoCause echoCause = EchoCause::None;
            telemetry::Values echoValues{};
            uint64_t blinkEnd = 0;
        };
        std::vector<Track> m_tracks;
        std::vector<MicView> m_view;
        std::optional<uint64_t> m_lastUpdateMs;   // the previous pass (none yet)
        uint64_t m_holdUntilMs = 0;               // no new bypass shows before this (set by a long gap)
    };

    // "recorded without the effect", "echo timing", "in use", or empty for Idle (hover text and pickers).
    const wchar_t* StateText(State s);
    // The state of one microphone in a pass (GUIDs compare case-insensitively); Idle when it is not there.
    State StateOf(const std::vector<MicView>& mics, const std::wstring& guid);

    // Tray hover text: "WebRTC Audio Engine", then one line per microphone that is not idle, worst first
    // (ties in list order), e.g. "Headset Microphone: recorded without the effect". At most maxChars: long
    // names are shortened first (with an ellipsis, never inside a surrogate pair), then the least important
    // lines give way to "+N more".
    std::wstring HoverText(const std::vector<MicView>& mics, size_t maxChars = kTipChars);

    // ---- which microphone a window opens on (spec F3)
    // Tiers, smallest wins; ties: Windows default device, then default communications device, then list order.
    enum Tier
    {
        kTierBypassed = 0,
        kTierEchoTiming = 1,
        kTierWorking = 2,
        kTierDefault = 3,    // the Windows default device, uses the effect, idle
        kTierLastPicked = 4, // LastMic, if it still uses the effect and is connected
        kTierOther = 5,      // flyout: any other usable microphone; settings window: "Default (all microphones)"
        kTierUnusable = 6,   // flyout only: no microphone uses the effect, the first in the list
    };
    enum class Window { Flyout, Settings };
    struct ListMic   // one entry of the window's own microphone list
    {
        std::wstring guid;
        bool usesEffect = false;
        bool connected = false;
    };
    struct Choice
    {
        std::wstring guid;   // empty: settings window "Default (all microphones)", or the list is empty
        int tier = kTierOther;
    };
    // `status` is the watcher's last pass (a GUID only in `status` is ignored; one only in `list` is idle).
    // defaultGuid / commsGuid / lastMic may be empty.
    Choice OpenOn(Window w, const std::vector<ListMic>& list, const std::vector<MicView>& status, const std::wstring& defaultGuid,
                  const std::wstring& commsGuid, const std::wstring& lastMic);

    // ---- per-microphone label in the flyout list and the settings dropdown (spec F4); drawing is the caller's
    enum class Badge
    {
        None,          // idle: no text
        NotConnected,  // "not connected"
        InUse,         // "in use", blue dot
        EchoTiming,    // "echo timing", red
        Bypassed,      // "recorded without the effect", red
    };
    struct PickerLabel
    {
        std::wstring text;   // e.g. "custom \x00B7 in use"
        Badge badge = Badge::None;
    };
    // custom: the dropdown's "custom" (the microphone has its own settings); the flyout passes false.
    PickerLabel Label(State s, bool connected, bool custom);
}
