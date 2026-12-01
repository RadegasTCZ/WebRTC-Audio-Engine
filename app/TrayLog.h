// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
#include <windows.h>

// The tray app's own small log (2026-12-01): %TEMP%\WebrtcAudioEngine-Tray\tray.log of the signed-in user,
// rolled to tray.old.log at 256 KB (so at most ~512 KB on disk). A few lines per day: start/stop, the watched
// microphones, when a microphone was recorded without the effect, echo-timing alerts, errors. Never app
// names, process ids or audio. Thread-safe; never throws; silently does nothing if the folder is unusable.
// Not the engine's Log.cpp: that one makes an admin-only folder, which a normal run could not open after one
// elevated run, and it is linked into the effect DLL.
namespace traylog
{
    void Write(const wchar_t* fmt, ...) noexcept;
    // HKCU\Software\WebrtcAudioEngine TrayTestLog = 1: also log every tray icon state change (for automated
    // live tests; off by default). Read once at the first call.
    bool TestLog() noexcept;
    // Full path of the folder ("" if not prepared yet or unusable), for the about/diagnostic text.
    const wchar_t* Folder() noexcept;
}
