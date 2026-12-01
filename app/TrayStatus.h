// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
// Microphone status for the tray (spec F1-F4): runs the session watcher, feeds each pass to the status model
// (MicStatus.h), writes the state changes to the tray log, and posts `message` to the tray window when anything
// the tray shows changed. The tray window then reads a copy with Get(). Thread-safe.
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include "MicStatus.h"

namespace traystatus
{
    struct View
    {
        micstatus::State icon = micstatus::State::Idle;   // the worst state of all microphones
        uint64_t blinkUntilMs = 0;                        // a bypass blinks until then (0: nothing blinks)
        std::wstring hoverText = L"WebRTC Audio Engine";
        std::vector<micstatus::MicView> mics;             // the last pass, one entry per watched microphone
    };

    bool Start(HWND window, UINT message);
    View Get();
    void FlyoutOpened();   // bypasses running now stop blinking (steady red); a later bypass blinks again
    void Poke();           // a window opened: read the microphone list and the sessions again now
    void Stop();           // tray exit: stops the watcher (bounded wait) and logs the end of every state
}
