// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "ReferenceSync.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace
{
    constexpr int kRate = 48000;
    constexpr int kSettleBlocks = 50;           // 0.5 s to learn the natural backlog
    constexpr double kEma = 1.0 / 200.0;        // backlog smoothing for the meters (2 s)
    constexpr double kStallSeconds = 0.1;       // no reference write for this long: the speakers' stream stalled
    constexpr double kReadGapSeconds = 0.05;    // more than this between two of our reads: do not learn the write size
    constexpr double kCaptureGapSeconds = 0.25; // more than this: capture was paused (a scheduling stall is shorter)
    constexpr int kMaxDryBump = 2 * 480;        // isolated dry blocks may raise the target by at most 20 ms per settle

    double BesselI0(double x)
    {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 50; ++k)
        {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            sum += term;
            if (term < 1e-12 * sum) break;
        }
        return sum;
    }
}

ReferenceSync::ReferenceSync()
{
    // Row p holds the taps for a fractional position p / kPhases; tap j sits at offset j - (kHalf - 1).
    constexpr double beta = 8.0;
    const double i0b = BesselI0(beta);
    for (int p = 0; p <= kPhases; ++p)
    {
        const double frac = static_cast<double>(p) / kPhases;
        double sum = 0.0;
        double h[kTaps];
        for (int j = 0; j < kTaps; ++j)
        {
            const double x = static_cast<double>(j - (kHalf - 1)) - frac;
            const double sinc = std::fabs(x) < 1e-12 ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
            const double r = x / kHalf;
            const double w = std::fabs(r) >= 1.0 ? 0.0 : BesselI0(beta * std::sqrt(1.0 - r * r)) / i0b;
            h[j] = sinc * w;
            sum += h[j];
        }
        for (int j = 0; j < kTaps; ++j) m_table[p][j] = static_cast<float>(h[j] / sum);   // unity gain at DC
    }
    Reset();
}

void ReferenceSync::Reset() noexcept
{
    m_buf.fill(0.0f);
    m_len = 0;
    m_pos = 0.0;
    m_state = State::Waiting;
    m_settleBlocks = 0;
    m_settleSum = 0.0;
    m_target = kStartCap;
    m_fillEma = 0.0;
    m_backlogValid = false;
    m_ratePpb.store(0);
    m_ratioPpm = 0.0;
    m_resyncs = m_dry = 0;
    m_dryRun = 0;
    m_lastStampW = 0;
    m_maxChunk = 0;
    m_lastPullTicks = 0;
    m_settledTarget = kStartCap;
    m_refilling = false;
    m_refillTo = 0.0;
    m_captureGaps = 0;
    m_peakChunk = 0;
    m_floor = 0;
    m_shiftApplied = 0;
    m_shiftReq = 0;
    m_shiftPub = 0;
    m_slackPub = 0;
    m_shifts = 0;
}

double ReferenceSync::Backlog(const ReferenceRing& ring, int64_t nowTicks, int64_t freq) const noexcept
{
    const double local = static_cast<double>(m_len) - m_pos;   // pulled from the ring, not yet consumed
    size_t written = 0;
    int64_t ticks = 0;
    if (nowTicks != 0 && freq > 0 && ring.LastStamp(written, ticks))
    {
        // Reference written "by now": the last write plus the time since, so the backlog moves smoothly
        // instead of in 10 ms steps. The extrapolation stops after a stall.
        const double since = std::clamp(static_cast<double>(nowTicks - ticks) / static_cast<double>(freq), 0.0, kStallSeconds);
        return static_cast<double>(written) + since * kRate - static_cast<double>(ring.ReadCount()) + local;
    }
    return static_cast<double>(ring.Available()) + local;
}

void ReferenceSync::Restart(ReferenceRing& ring) noexcept
{
    ring.TrimTo(kStartCap);
    // kHalf - 1 samples of silent history, so the first output is exactly the first reference sample.
    m_buf.fill(0.0f);
    m_len = kHalf - 1;
    m_pos = static_cast<double>(kHalf - 1);
    m_state = State::Settling;
    m_settleBlocks = 0;
    m_settleSum = 0.0;
    m_refilling = false;
    m_refillTo = 0.0;
    // Relearn the write size from consecutive reads of this run only (2026-11-28: a value learnt across a
    // capture pause was kept forever and lifted the next target to 100 ms).
    m_lastStampW = 0;
    m_maxChunk = 0;
}

bool ReferenceSync::Fill(ReferenceRing& ring, size_t upTo) noexcept
{
    if (upTo <= m_len) return true;
    const size_t need = upTo - m_len;
    if (upTo > kBuf || !ring.Read(&m_buf[m_len], need)) return false;
    m_len = upTo;
    return true;
}

bool ReferenceSync::Pull(ReferenceRing& ring, float* out, int n, int64_t nowTicks, int64_t freq) noexcept
{
    m_backlogValid = false;   // set again only at the end of a block that delivered reference while running
    auto silence = [&] {
        std::fill(out, out + n, 0.0f);
        ++m_dry;
        // Not running normally: no room to move the reference (the controller must not ask on stale slack).
        m_shiftPub.store(m_shiftApplied, std::memory_order_relaxed);
        m_slackPub.store(0, std::memory_order_relaxed);
        return false;
    };
    if (nowTicks != 0 && freq > 0)
    {
        const double sincePull = m_lastPullTicks != 0 ? static_cast<double>(nowTicks - m_lastPullTicks) / static_cast<double>(freq) : 0.0;
        m_lastPullTicks = nowTicks;
        // A late read (a scheduling stall): the writes since the last read are not one chunk, do not learn from them.
        if (sincePull > kReadGapSeconds)
            m_lastStampW = 0;
        // Capture paused (the engine stopped calling us) while the speakers may have kept writing: what is
        // queued is stale. Start over. (A short stall is left to the resync below: its reference is not stale.)
        if (sincePull > kCaptureGapSeconds)
        {
            ++m_captureGaps;
            ring.Reset();
            m_state = State::Waiting;
            m_dryRun = 0;
            m_lastStampW = 0;
            m_maxChunk = 0;
        }
    }
    if (m_state == State::Waiting)
    {
        if (ring.Available() < static_cast<size_t>(n))
            return silence();
        Restart(ring);
    }

    const double ratio = 1.0 + RatePpm() * 1e-6;
    const double backlog = Backlog(ring, nowTicks, freq);
    size_t written = 0;
    int64_t ticks = 0;
    const bool stamped = nowTicks != 0 && freq > 0 && ring.LastStamp(written, ticks);
    const bool stalled = stamped && static_cast<double>(nowTicks - ticks) / static_cast<double>(freq) > kStallSeconds;
    if (stamped)
    {
        // Largest write seen between two of our reads (an over-estimate when writes bunch up: that is safe).
        // Not in the first half of a settle: right after a (re)start the speakers' side often delivers two
        // packets at once, which would lift the floor for good and undo the reference shift (2026-11-28).
        const bool learn = m_state == State::Running || m_settleBlocks >= kSettleBlocks / 2;
        if (learn && m_lastStampW != 0 && written > m_lastStampW)
        {
            m_maxChunk = std::max(m_maxChunk, static_cast<int>(std::min<size_t>(written - m_lastStampW, kMaxTarget)));
            if (m_maxChunk > m_peakChunk.load(std::memory_order_relaxed)) m_peakChunk.store(m_maxChunk, std::memory_order_relaxed);
        }
        m_lastStampW = written;
    }
    if (m_state == State::Settling)
    {
        // The second half only: the first blocks still carry the start-up transient.
        if (++m_settleBlocks > kSettleBlocks / 2) m_settleSum += backlog;
        if (m_settleBlocks >= kSettleBlocks)
        {
            // A fixed target (2026-11-28): every (re)start lands on the same backlog, so the echo sits at the same
            // place against the reference and a remembered mic delay stays valid. 40 ms (the old start bound),
            // more if the writes are large: the stamped backlog counts reference not yet delivered, so keep a
            // whole chunk + a block + the look-ahead + 5 ms spare.
            int base = kStartCap;
            // The floor is learnt once per stream (the first settle): a later settle may catch one doubled write
            // in its short window, which would move the floor, and the echo with it, by a packet (2026-11-28).
            // Real extra jitter is handled by the dry-block bump.
            if (m_floor == 0)
                m_floor = std::clamp((stamped ? m_maxChunk : 0) + n + kHalf + kRate / 200, kMinTarget, kMaxTarget);
            if (stamped)
                base = std::max(base, m_floor);
            else   // no clock (tests, old hosts): keep what the stream naturally holds, as before
                base = static_cast<int>(std::lround(m_settleSum / (kSettleBlocks - kSettleBlocks / 2)));
            base = std::clamp(base, kMinTarget, kMaxTarget);
            // The reference shift asked for so far (this stream or remembered) applies from the start.
            int req = m_shiftReq.load(std::memory_order_relaxed);
            const int target = std::max(std::min(m_floor, base), base - req);
            m_shiftApplied = base - target;
            // A request beyond what fits is dropped (it would otherwise eat the jitter bumps later). The timer
            // cannot add one meanwhile in practice: slack is published as 0 during the whole settle.
            while (req > m_shiftApplied && !m_shiftReq.compare_exchange_weak(req, m_shiftApplied, std::memory_order_relaxed))
            {
            }
            m_target = m_settledTarget = target;
            m_state = State::Running;
            if (backlog > m_target)
                ring.Drop(static_cast<size_t>(backlog - m_target));
            else if (backlog < m_target - 48)
                m_refilling = true;   // fill up to the target before reading on
            m_fillEma = m_target;
        }
    }
    else if (m_refilling)
    {
        // A fill after a settle or a resync goes up to the target. A fill after a give-back goes up by the
        // amount given back only (m_refillTo), wherever the backlog sat inside the band.
        const bool giveBack = m_refillTo > 0.0;
        const double goal = giveBack ? m_refillTo : static_cast<double>(m_target);
        if (backlog >= goal || stalled)
        {
            // The reference comes in whole packets, so the fill overshoots: trim back to the exact goal, so
            // every re-settle puts the echo at the same place (it used to stop up to 5 ms short) and a
            // give-back moves the reference by exactly its amount.
            m_refilling = false;
            m_refillTo = 0.0;
            if (!stalled && backlog > goal)
                ring.Drop(static_cast<size_t>(backlog - goal));
            if (!giveBack)
                m_fillEma = m_target;   // (a give-back moved the meter value along when it was asked)
        }
        else
            return silence();   // still filling up to the goal (consume nothing)
    }
    else if (!stalled)
    {
        // Room to move: from the settled target (never the headroom a dry-block bump added) and from what is
        // really queued (the backlog may sit below the target inside the band), down to the floor.
        const int want = m_shiftReq.load(std::memory_order_relaxed) - m_shiftApplied;
        const int move = std::min({want, m_settledTarget - m_floor, static_cast<int>(backlog) - m_floor});
        if (move > 0)
        {
            // Move the reference: drop `move` samples once (the reference is not heard, so no click; AEC3
            // sees one delay step and re-aligns).
            // Book what was really dropped: the backlog counts reference extrapolated from the last write, so
            // right after a speaker pause less may be queued than the move.
            const int moved = static_cast<int>(ring.Drop(static_cast<size_t>(move)));
            m_target -= moved;
            m_settledTarget -= moved;
            m_fillEma -= moved;
            m_shiftApplied += moved;
            if (moved > 0) m_shifts.fetch_add(1, std::memory_order_relaxed);
        }
        else if (want < 0 && m_shiftApplied > 0)
        {
            // Give shift back: the target rises and the queue fills up by the same amount (one or two silent
            // reference blocks, then AEC3 re-aligns once). The controller raises the mic delay by that amount.
            // The fill goes up by `back` from where the backlog is now, NOT up to the new target: inside the
            // band the backlog may sit well below the target (the packet saw, a slide not learnt yet, a
            // dry-block bump of the target), and a fill to the target added all of that to the move. The
            // controller planned for `back` only, so the echo landed that much short of the margin and the
            // same shift was taken again 7 s later (full review 2026-12-01: 3.0 ms asked, 6.4 ms moved).
            // Target, settled target and the meter value all rise by `back`, so they stay where they were
            // against the real backlog.
            const int back = std::min(-want, m_shiftApplied);
            m_target += back;
            m_settledTarget += back;
            m_fillEma += back;
            m_shiftApplied -= back;
            m_refilling = true;
            m_refillTo = backlog + back;
            m_shifts.fetch_add(1, std::memory_order_relaxed);
        }
        else if (backlog > m_target + kResyncSamples)
        {
            // A burst or a capture stall: drop straight back to the target instead of slewing for minutes.
            const size_t excess = static_cast<size_t>(backlog - m_target);
            const size_t drop = std::min(ring.Available(), excess);
            ring.Drop(drop);
            // Only a real burst sets the meter value. When less is queued than the excess, the backlog was mostly
            // extrapolated: the speakers just stopped and the estimate kept counting after their last write. That
            // value is made up (target + 20-35 ms) and, if one packet arrived before the next settle, used to be
            // published as valid (2026-12-01). m_fillEma feeds only the meters, never a decision here.
            // Such a stop still counts 1-2 resyncs in the log's resync timeline (not changed: drop < excess is the
            // same condition, if it ever matters).
            if (drop == excess)
                m_fillEma = backlog - static_cast<double>(drop);
            ++m_resyncs;
        }
        else if (backlog < m_target - kResyncSamples)
        {
            ++m_resyncs;
            m_refilling = true;
            return silence();   // the reference fell far behind: wait for it up to the target (consume nothing)
        }
        else
            m_fillEma += kEma * (backlog - m_fillEma);   // inside the band: the rate alone decides (no chasing)
    }
    m_ratioPpm = (ratio - 1.0) * 1e6;
    m_shiftPub.store(m_shiftApplied, std::memory_order_relaxed);
    {
        // Room the controller may still ask for: as in the move above, minus what is asked but not yet applied.
        const int pending = std::max(0, m_shiftReq.load(std::memory_order_relaxed) - m_shiftApplied);
        const int room = std::min(m_settledTarget - m_floor, static_cast<int>(backlog) - m_floor) - pending;
        m_slackPub.store(m_state == State::Running && !stalled && !m_refilling ? std::max(0, room) : 0, std::memory_order_relaxed);
    }

    // Make room (keep kHalf - 1 samples of history before the read position).
    if (m_pos > 2048.0)
    {
        const size_t shift = static_cast<size_t>(m_pos) - (kHalf - 1);
        std::memmove(m_buf.data(), m_buf.data() + shift, sizeof(float) * (m_len - shift));
        m_len -= shift;
        m_pos -= static_cast<double>(shift);
    }
    const size_t last = static_cast<size_t>(m_pos + (n - 1) * ratio) + kHalf;
    if (!Fill(ring, last + 1))
    {
        // Ran dry. Several blocks in a row: the speakers' stream stalled; start over when it comes back.
        if (++m_dryRun >= 5)
        {
            m_state = State::Waiting;
            m_dryRun = 0;
        }
        return silence();
    }
    // Back after 1-4 dry blocks: a delivery hiccup, so the backlog was too small for the jitter; allow one
    // block more from now on. (Counted on recovery, not at the first dry block: a stall that starts there
    // must not raise the target - 2026-11-28, seen as 50 ms targets after idle speakers.)
    if (m_dryRun > 0 && m_state == State::Running)
        m_target = std::min({m_target + 480, m_settledTarget + kMaxDryBump, kMaxTarget});
    m_dryRun = 0;

    for (int i = 0; i < n; ++i)
    {
        const size_t idx = static_cast<size_t>(m_pos);
        const double ph = (m_pos - static_cast<double>(idx)) * kPhases;
        const int p = std::min(static_cast<int>(ph), kPhases - 1);
        const float t = static_cast<float>(ph - p);
        const float* a = m_table[p].data();
        const float* b = m_table[p + 1].data();
        const float* x = &m_buf[idx - (kHalf - 1)];
        float acc = 0.0f;
        for (int j = 0; j < kTaps; ++j) acc += (a[j] + t * (b[j] - a[j])) * x[j];
        out[i] = acc;
        m_pos += ratio;
    }
    m_backlogValid = m_state == State::Running;
    return true;
}
