// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "MicStatus.h"
#include <algorithm>
#include <cmath>
#include <cwchar>
#include <utility>

namespace micstatus
{
    namespace
    {
        constexpr float kPlayingDbfs = -70.0f;   // below this the reference is silence: nothing playing
        // The echo lines up when it lands at least this far after the reference: the engine's own floor
        // (EchoTimingController::kFloorMs). Measurements beyond kEchoSaneMs are not taken as real.
        constexpr float kEchoInPlaceMs = 8.0f;
        constexpr float kEchoSaneMs = 500.0f;
        // The hover text shortens names down to this many characters before it drops lines. Windows names often
        // start alike ("Microphone (..."), so much shorter names would all look the same.
        constexpr size_t kMinName = 20;

        // Today's flyout clamp: NaN/inf read as the low end.
        float Sane(float v, float lo, float hi) { return std::isfinite(v) ? std::clamp(v, lo, hi) : lo; }

        bool Same(const std::wstring& a, const std::wstring& b) { return !a.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0; }

        uint64_t Elapsed(uint64_t from, uint64_t now) { return now >= from ? now - from : 0; }

        bool IsHigh(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }

        // At most `max` characters; never ends on the first half of a surrogate pair.
        std::wstring Cut(const std::wstring& s, size_t max)
        {
            if (s.size() <= max) return s;
            size_t n = max;
            if (n > 0 && IsHigh(s[n - 1])) --n;
            return s.substr(0, n);
        }

        // A name of at most `max` characters: cut, trailing spaces dropped, then an ellipsis.
        std::wstring ShortName(const std::wstring& name, size_t max)
        {
            if (name.size() <= max) return name;
            std::wstring s = Cut(name, max > 0 ? max - 1 : 0);
            while (!s.empty() && s.back() == L' ') s.pop_back();
            return s + L'\x2026';
        }
    }

    EchoCause EchoAlertCause(const telemetry::Values& v)
    {
        // No reference, or nothing playing (NaN fails the comparison too): the timing says nothing.
        if (!v.aecRunning || !(v.referenceDbfs >= kPlayingDbfs)) return EchoCause::None;
        if (v.timingCapped) return EchoCause::TooEarly;
        // The engine's own measurement of where the echo lands settles what the backlog and the target only hint at
        // (2026-12-01):
        //  - in place (at least the floor after the reference): the echo lines up however long the queue is (a webcam
        //    whose delay creeps: the engine kept the echo at +57 ms while the queue grew from 40 to 64 ms, and the
        //    backlog rule raised a false alert);
        //  - not measured this stream (headphones: no echo picked up, or not yet): nothing to line up, no alert (release
        //    review: the same webcam on headphones still went red for about 6 of every 32 minutes);
        //  - measured below the floor (or an implausible value): the hints decide, as before.
        // An echo earlier than the measurement's window (EchoTimingEstimator::kActMinMs) is not seen this way; the
        // engine's capped flag covers what its timing can reach.
        if (!std::isfinite(v.echoAfterRefMs) || v.echoAfterRefMs <= -kEchoSaneMs) return EchoCause::None;
        if (v.echoAfterRefMs >= kEchoInPlaceMs && v.echoAfterRefMs < kEchoSaneMs) return EchoCause::None;
        const float target = Sane(v.refTargetMs, 0.0f, 999.0f);
        // A negative backlog means "not available" (the engine publishes it while the reference is not
        // locked, e.g. right after the speakers stop); an old engine never sends one. With the target clamped
        // to >= 0 it could not pass the test below anyway; the check says so explicitly.
        if (std::isfinite(v.refBacklogMs) && v.refBacklogMs >= 0.0f && std::min(v.refBacklogMs, 999.0f) > target + 20.0f)
            return EchoCause::Backlog;
        if (target > 60.0f) return EchoCause::Target;
        return EchoCause::None;
    }

    std::vector<Transition> Model::Update(const std::vector<MicInput>& mics, bool allSlotsBusy, uint64_t nowMs)
    {
        std::vector<Transition> out;
        std::vector<Track> next;
        next.reserve(mics.size());
        m_view.clear();
        // The 2 s of the bypass condition are counted from the passes themselves, each gap between two passes as at
        // most kMaxPassGapMs: two passes around a stalled watcher cannot make one out of two normal starts, and a
        // watcher that is slow on every pass still shows a bypass (reviews 2026-12-01). After a long gap (sleep
        // and resume, a stalled watcher) no new bypass shows for kResumeHoldMs: a microphone can need seconds to
        // deliver sound again, while its session stayed Active. A bypass already shown stays.
        uint64_t step = 0;
        if (m_lastUpdateMs.has_value())
        {
            const uint64_t gapMs = Elapsed(*m_lastUpdateMs, nowMs);
            step = std::min(gapMs, kMaxPassGapMs);
            if (gapMs >= kLongGapMs)
                m_holdUntilMs = nowMs + kResumeHoldMs;
        }
        m_lastUpdateMs = nowMs;
        for (const MicInput& in : mics)
        {
            // No GUID: nothing to key it by. The same GUID twice: the first entry counts.
            if (in.guid.empty()) continue;
            if (std::any_of(next.begin(), next.end(), [&](const Track& t) { return Same(t.guid, in.guid); })) continue;

            // The state is kept per GUID across changes of the list (order, new or removed microphones).
            Track t;
            const auto old = std::find_if(m_tracks.begin(), m_tracks.end(), [&](const Track& k) { return Same(k.guid, in.guid); });
            if (old != m_tracks.end())
            {
                t = std::move(*old);
                m_tracks.erase(old);
            }
            else
                t.since = nowMs;
            t.guid = in.guid;   // as the caller spells it now
            t.name = in.name;

            const bool watched = in.connected && in.usesEffect;
            const bool processed = watched && in.telemetry.has_value();
            const bool inUse = in.activeSessions > 0;
            const bool unknown = watched && !processed && allSlotsBusy;

            // Bypassed: in use, not processed, not unknown, for 2 s without a break; ends at once.
            const bool bypassCond = watched && inUse && !processed && !unknown;
            if (!bypassCond)
                t.bypassCond = false;
            else if (!t.bypassCond)
            {
                t.bypassCond = true;
                t.bypassMs = 0;
                t.processedBefore = t.prevProcessed;
            }
            else
                t.bypassMs += step;
            const bool bypassed = bypassCond && (t.state == State::Bypassed || (t.bypassMs >= kBypassOnMs && nowMs >= m_holdUntilMs));

            // Echo timing: on at once, off 2 s after the last pass that raised it (like today's flyout row).
            // The values that raised it are kept for the red text. Only while the microphone is in use: it ends
            // at once when the recording stops or the microphone is no longer watched (owner, 2026-12-01; the
            // meters stay readable ~1.5 s after a stop, which made the red last ~3.5 s after a call). While a
            // bypass is pending it stays, so the icon goes from echo red to bypass red without a plain pass between.
            const EchoCause cause = processed && inUse ? EchoAlertCause(*in.telemetry) : EchoCause::None;
            if (cause != EchoCause::None)
            {
                t.echo = true;
                t.echoLast = nowMs;
                t.echoCause = cause;
                t.echoValues = *in.telemetry;
            }
            else if (!watched || !inUse || (Elapsed(t.echoLast, nowMs) >= kEchoOffMs && !bypassCond))
                t.echo = false;

            const State s = bypassed ? State::Bypassed : t.echo ? State::EchoTiming : processed ? State::Working : State::Idle;
            if (s != t.state)
            {
                out.push_back({t.guid, t.name, t.state, s, Elapsed(t.since, nowMs), in.activeSessions, s == State::Bypassed && t.processedBefore});
                t.state = s;
                t.since = nowMs;
                if (s == State::Bypassed) t.blinkEnd = nowMs + kBlinkMs;   // every new bypass blinks again
            }
            t.prevProcessed = processed;

            MicView v;
            v.guid = t.guid;
            v.name = t.name;
            v.state = t.state;
            v.sinceMs = t.since;
            v.watched = watched;
            v.inUse = inUse;
            v.processed = processed;
            v.unknown = unknown;
            v.activeSessions = in.activeSessions;
            if (t.echo)
            {
                v.echoCause = t.echoCause;
                v.echoValues = t.echoValues;
            }
            m_view.push_back(std::move(v));
            next.push_back(std::move(t));
        }
        // Microphones that are gone: their states end.
        for (const Track& t : m_tracks)
            if (t.state != State::Idle) out.push_back({t.guid, t.name, t.state, State::Idle, Elapsed(t.since, nowMs), 0, false});
        m_tracks = std::move(next);
        return out;
    }

    void Model::FlyoutOpened(uint64_t nowMs)
    {
        for (Track& t : m_tracks)
            if (t.state == State::Bypassed) t.blinkEnd = std::min(t.blinkEnd, nowMs);
    }

    std::vector<Transition> Model::EndAll(uint64_t nowMs)
    {
        std::vector<Transition> out;
        for (const Track& t : m_tracks)
            if (t.state != State::Idle) out.push_back({t.guid, t.name, t.state, State::Idle, Elapsed(t.since, nowMs), 0, false});
        m_tracks.clear();
        m_view.clear();
        m_lastUpdateMs.reset();
        return out;
    }

    State Model::IconState() const
    {
        State worst = State::Idle;
        for (const MicView& v : m_view) worst = std::max(worst, v.state);
        return worst;
    }

    uint64_t Model::BlinkUntilMs() const
    {
        uint64_t until = 0;
        for (const Track& t : m_tracks)
            if (t.state == State::Bypassed) until = std::max(until, t.blinkEnd);
        return until;
    }

    std::wstring Model::HoverText() const { return micstatus::HoverText(m_view); }

    const wchar_t* StateText(State s)
    {
        switch (s)
        {
        case State::Bypassed: return L"recorded without the effect";
        case State::EchoTiming: return L"echo timing";
        case State::Working: return L"in use";
        default: return L"";
        }
    }

    State StateOf(const std::vector<MicView>& mics, const std::wstring& guid)
    {
        for (const MicView& v : mics)
            if (Same(v.guid, guid)) return v.state;
        return State::Idle;
    }

    std::wstring HoverText(const std::vector<MicView>& mics, size_t maxChars)
    {
        static const std::wstring kTitle = L"WebRTC Audio Engine";
        std::vector<const MicView*> shown;
        for (const MicView& v : mics)
            if (v.state != State::Idle) shown.push_back(&v);
        std::stable_sort(shown.begin(), shown.end(), [](const MicView* a, const MicView* b) { return a->state > b->state; });
        size_t longest = 0;
        for (const MicView* v : shown) longest = std::max(longest, v->name.size());

        // The first `count` lines with names of at most `nameMax` characters; "+N more" for the rest.
        auto build = [&](size_t count, size_t nameMax) {
            std::wstring s = kTitle;
            for (size_t i = 0; i < count; ++i)
            {
                s += L'\n';
                s += ShortName(shown[i]->name, nameMax);
                s += L": ";
                s += StateText(shown[i]->state);
            }
            if (count < shown.size()) s += L"\n+" + std::to_wstring(shown.size() - count) + L" more";
            return s;
        };
        for (size_t count = shown.size();; --count)
        {
            for (size_t nameMax = longest;; --nameMax)
            {
                std::wstring s = build(count, nameMax);
                if (s.size() <= maxChars) return s;
                if (nameMax <= kMinName) break;
            }
            if (count == 0) break;
        }
        return Cut(kTitle, maxChars);
    }

    Choice OpenOn(Window w, const std::vector<ListMic>& list, const std::vector<MicView>& status, const std::wstring& defaultGuid,
                  const std::wstring& commsGuid, const std::wstring& lastMic)
    {
        int bestTier = kTierUnusable + 1, bestTie = 3;
        const ListMic* best = nullptr;
        for (const ListMic& m : list)
        {
            const bool usable = m.usesEffect && m.connected;
            int tier = kTierUnusable;
            switch (StateOf(status, m.guid))
            {
            case State::Bypassed: tier = kTierBypassed; break;
            case State::EchoTiming: tier = kTierEchoTiming; break;
            case State::Working: tier = kTierWorking; break;
            default:
                tier = !usable ? kTierUnusable : Same(m.guid, defaultGuid) ? kTierDefault : Same(m.guid, lastMic) ? kTierLastPicked : kTierOther;
                break;
            }
            const int tie = Same(m.guid, defaultGuid) ? 0 : Same(m.guid, commsGuid) ? 1 : 2;
            // Strictly better only: on a full tie the earlier one in the list stays.
            if (tier < bestTier || (tier == bestTier && tie < bestTie))
            {
                best = &m;
                bestTier = tier;
                bestTie = tie;
            }
        }
        if (w == Window::Settings && (!best || bestTier >= kTierOther)) return {L"", kTierOther};
        if (!best) return {L"", kTierUnusable};
        return {best->guid, bestTier};
    }

    PickerLabel Label(State s, bool connected, bool custom)
    {
        PickerLabel l;
        switch (s)
        {
        case State::Bypassed: l.badge = Badge::Bypassed; break;
        case State::EchoTiming: l.badge = Badge::EchoTiming; break;
        case State::Working: l.badge = Badge::InUse; break;
        default: l.badge = connected ? Badge::None : Badge::NotConnected; break;
        }
        l.text = l.badge == Badge::NotConnected ? L"not connected" : StateText(s);
        if (custom) l.text = l.text.empty() ? std::wstring(L"custom") : L"custom \x00B7 " + l.text;
        return l;
    }
}
