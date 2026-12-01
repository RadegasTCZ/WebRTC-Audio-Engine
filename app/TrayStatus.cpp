// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "TrayStatus.h"
#include "SessionWatch.h"
#include "TrayLog.h"
#include <algorithm>
#include <cmath>
#include <mutex>

namespace traystatus
{
    namespace
    {
        using micstatus::State;

        std::mutex g_lock;   // guards everything below (the watcher thread and the tray window)
        micstatus::Model g_model;
        View g_view;
        HWND g_window = nullptr;
        UINT g_message = 0;
        bool g_running = false, g_allBusy = false;

        const wchar_t* Word(State s)
        {
            switch (s)
            {
            case State::Working: return L"in use";
            case State::EchoTiming: return L"echo timing";
            case State::Bypassed: return L"recorded without the effect";
            default: return L"idle";
            }
        }

        const micstatus::MicView* Find(const std::vector<micstatus::MicView>& mics, const std::wstring& guid)
        {
            for (const auto& m : mics)
                if (_wcsicmp(m.guid.c_str(), guid.c_str()) == 0) return &m;
            return nullptr;
        }

        std::wstring Cause(const micstatus::MicView* v)
        {
            if (!v) return L"";
            wchar_t s[120];
            switch (v->echoCause)
            {
            case micstatus::EchoCause::TooEarly:
                return L"the echo came too early to line up";
            case micstatus::EchoCause::Backlog:
                swprintf_s(s, L"reference backlog %.0f ms, target %.0f ms", v->echoValues.refBacklogMs, v->echoValues.refTargetMs);
                return s;
            case micstatus::EchoCause::Target:
                swprintf_s(s, L"backlog target %.0f ms", v->echoValues.refTargetMs);
                return s;
            default:
                return L"";
            }
        }

        // Spec F6: bypass start (sessions, whether the effect processed it just before) and end (duration), echo
        // timing start and end. Every other change only with the opt-in test log. No app names: there are none.
        void LogChanges(const std::vector<micstatus::Transition>& changes, const std::vector<micstatus::MicView>& mics)
        {
            const bool test = traylog::TestLog();
            for (const auto& t : changes)
            {
                const wchar_t* name = t.name.c_str();
                const double secs = t.durationMs / 1000.0;
                bool logged = false;
                if (t.from == State::Bypassed)
                {
                    traylog::Write(L"%s: no longer recorded without the effect, after %.1f s (now %s)", name, secs, Word(t.to));
                    logged = true;
                }
                else if (t.from == State::EchoTiming)
                {
                    traylog::Write(L"%s: echo timing alert ended after %.1f s (now %s)", name, secs, Word(t.to));
                    logged = true;
                }
                if (t.to == State::Bypassed)
                {
                    traylog::Write(L"%s: recorded without the effect (%d active session%s; the effect %s processing it just before)", name,
                                   t.activeSessions, t.activeSessions == 1 ? L"" : L"s", t.processedBefore ? L"was" : L"was not");
                    logged = true;
                }
                else if (t.to == State::EchoTiming)
                {
                    traylog::Write(L"%s: echo timing alert (%s)", name, Cause(Find(mics, t.guid)).c_str());
                    logged = true;
                }
                if (test && !logged)
                    traylog::Write(L"[test] %s: %s -> %s after %.1f s (%d active session%s)", name, Word(t.from), Word(t.to), secs,
                                   t.activeSessions, t.activeSessions == 1 ? L"" : L"s");
            }
        }

        bool SameView(const View& a, const View& b)
        {
            if (a.icon != b.icon || a.blinkUntilMs != b.blinkUntilMs || a.hoverText != b.hoverText || a.mics.size() != b.mics.size())
                return false;
            for (size_t i = 0; i < a.mics.size(); ++i)
            {
                const auto &x = a.mics[i], &y = b.mics[i];
                if (x.guid != y.guid || x.state != y.state || x.inUse != y.inUse || x.processed != y.processed || x.unknown != y.unknown)
                    return false;
                // The flyout's red echo text shows the cause and its value in whole ms (full review 2026-12-01).
                auto shown = [](float v) { return std::isfinite(v) ? static_cast<int>(std::clamp(v, -1.0f, 999.0f) + 0.5f) : -1; };
                if (x.echoCause != y.echoCause || shown(x.echoValues.refBacklogMs) != shown(y.echoValues.refBacklogMs) ||
                    shown(x.echoValues.refTargetMs) != shown(y.echoValues.refTargetMs))
                    return false;
            }
            return true;
        }

        View MakeView()   // under g_lock
        {
            View v;
            v.icon = g_model.IconState();
            v.blinkUntilMs = g_model.BlinkUntilMs();
            v.hoverText = g_model.HoverText();
            v.mics = g_model.Mics();
            return v;
        }

        // One watcher pass (worker thread). Returns the wait before the next pass.
        DWORD Pass(const sessionwatch::Sample& sample)
        {
            std::vector<micstatus::MicInput> in;
            in.reserve(sample.mics.size());
            for (const auto& m : sample.mics)
            {
                micstatus::MicInput i;
                i.guid = m.guid;
                i.name = m.name;
                i.usesEffect = true;   // the watcher lists only connected microphones with the effect selected
                i.connected = true;
                i.activeSessions = m.activeSessions;   // 0 after a failed read: "not in use", never "still in use"
                for (int k = 0; k < sample.slotCount; ++k)
                    if (_wcsicmp(sample.slots[k].device, m.guid.c_str()) == 0)
                    {
                        i.telemetry = sample.slots[k].values;
                        break;
                    }
                in.push_back(std::move(i));
            }
            const bool allBusy = sample.slotCount >= telemetry::kMaxSlots;

            std::vector<micstatus::Transition> changes;
            std::vector<micstatus::MicView> mics;
            bool changed = false, busyChanged = false;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                if (!g_running)
                    return 1000;
                changes = g_model.Update(in, allBusy, sample.tickMs);
                View v = MakeView();
                changed = !SameView(v, g_view);
                g_view = std::move(v);
                mics = g_view.mics;
                busyChanged = allBusy != g_allBusy;
                g_allBusy = allBusy;
            }
            if (busyChanged)
                traylog::Write(allBusy ? L"All %d telemetry slots are busy: a microphone without one cannot be checked for a bypass"
                                       : L"Telemetry slots free again (%d in all)",
                               telemetry::kMaxSlots);
            LogChanges(changes, mics);
            if (changed)
                PostMessageW(g_window, g_message, 0, 0);
            // 250 ms while anything is recording or a state is on (on/off delays run), else 750 ms: a bypass then
            // shows within 3 s of its start (first seen <= 0.75 s, on-delay 2 s, next pass <= 0.25 s).
            for (const auto& m : mics)
                if (m.inUse || m.state != State::Idle)
                    return 250;
            return 750;
        }
    }

    bool Start(HWND window, UINT message)
    {
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_window = window;
            g_message = message;
            g_running = true;
        }
        return sessionwatch::Start(Pass);
    }

    View Get()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        return g_view;
    }

    void FlyoutOpened()
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_model.FlyoutOpened(GetTickCount64());
        g_view.blinkUntilMs = g_model.BlinkUntilMs();
    }

    void Poke() { sessionwatch::Poke(); }

    void Stop()
    {
        sessionwatch::Stop();
        std::vector<micstatus::Transition> changes;
        std::vector<micstatus::MicView> mics;
        {
            // Under the lock: a watcher stuck in an audio call (Stop gave up waiting) cannot run a pass meanwhile,
            // and g_running keeps it from running one afterwards.
            std::lock_guard<std::mutex> lock(g_lock);
            if (!g_running)
                return;
            g_running = false;
            mics = g_view.mics;
            changes = g_model.EndAll(GetTickCount64());
            g_view = View{};
        }
        LogChanges(changes, mics);
    }
}
