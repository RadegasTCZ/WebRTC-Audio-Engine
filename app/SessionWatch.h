// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>
#include "../src/Telemetry.h"

// Watches which microphones with our effect pack are recorded right now (2026-12-01), so the tray can tell
// "recorded through the effect" from "recorded without it" (raw or exclusive mode: Windows then does not run
// the effect at all, so only the tray can notice). One worker thread polls (no session callbacks):
// - every pass: the Active audio sessions of each watched microphone (the system-sounds session excluded)
//   and the effect's telemetry;
// - the watched set (active capture endpoints with "WebRTC Audio Engine" selected) every 10 s, after any
//   error, on Poke() (e.g. when a window opens), and as soon as a microphone is in use without telemetry
//   (before the tray calls it a bypass: the effect may just have been switched off for it). Each rebuild
//   connects to the sessions afresh, so a connection left from before an audio service restart cannot
//   report sessions that no longer exist.
// It never reads which app a session belongs to: no process id, name, icon or session identifier.
// Research and timings: docs\round3\research-bypass-detection.md (outside the repo).
namespace sessionwatch
{
    struct Mic
    {
        std::wstring guid, name;   // endpoint GUID "{...}" (as in the settings and the telemetry) and friendly name
        int activeSessions = 0;    // Active capture sessions other than the system-sounds session; 0 if unknown
        HRESULT error = S_OK;      // the last session read failed with this (then counted as not in use)
    };
    struct Sample
    {
        uint64_t tickMs = 0;       // GetTickCount64 of this pass
        std::vector<Mic> mics;     // the watched microphones
        telemetry::Device slots[telemetry::kMaxSlots];
        int slotCount = 0;         // fresh telemetry slots (any microphone)
    };
    // Called on the worker thread after each pass; returns how long to wait before the next one (ms). The
    // callback must be thread-safe towards the UI (post a message, guard shared data). A plain function: a
    // worker abandoned at exit (stuck in an audio call) may still call it after static destructors ran.
    using PassFn = DWORD (*)(const Sample&);

    bool Start(PassFn onPass);   // false if the thread could not start
    void Poke();                 // a pass now, with a fresh watched set
    void Stop();                 // waits up to ~2 s for the thread, then gives up (never blocks an exit)
}
