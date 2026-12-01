// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "Telemetry.h"
#include <sddl.h>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace telemetry
{
    namespace
    {
        Section* OpenSection() noexcept
        {
            static std::atomic<Section*> s_section{nullptr};
            if (Section* s = s_section.load())
                return s;
            // SYSTEM full; LOCAL SERVICE + app containers (audiodg) read/write (no WRITE_DAC); Users, Admins read.
            SECURITY_ATTRIBUTES sa{sizeof(sa)};
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;;GA;;;SY)(A;;GRGW;;;LS)(A;;GRGW;;;AC)(A;;GRGW;;;S-1-15-2-2)(A;;GR;;;BU)(A;;GR;;;BA)", SDDL_REVISION_1,
                    &sd, nullptr))
                return nullptr;
            sa.lpSecurityDescriptor = sd;
            HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(Section), kSectionName);
            LocalFree(sd);
            if (!h)
                return nullptr;
            auto* s = static_cast<Section*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(Section)));
            if (!s)
            {
                CloseHandle(h);
                return nullptr;
            }
            s->version = kVersion;  // handle kept for the process lifetime
            Section* expected = nullptr;
            if (!s_section.compare_exchange_strong(expected, s))
            {
                UnmapViewOfFile(s);
                CloseHandle(h);
                return expected;
            }
            return s;
        }

    }

    LONG64 KeyOf(const wchar_t* id) noexcept
    {
        uint64_t h = 1469598103934665603ull;  // FNV-1a
        for (; id && *id; ++id) { h ^= static_cast<uint16_t>(*id); h *= 1099511628211ull; }
        return static_cast<LONG64>(h ? h : 1);
    }

    bool Owns(const Slot* slot, LONG64 key) noexcept { return slot && slot->key == key; }

    Slot* ClaimSlot(const wchar_t* endpointId, const wchar_t* friendlyName, const wchar_t* deviceGuid) noexcept
    {
        Section* s = OpenSection();
        if (!s)
            return nullptr;
        // nullptr: more than kMaxSlots active devices, no meters for this one
        return ClaimSlotIn(*s, KeyOf(endpointId), GetTickCount64(), friendlyName ? friendlyName : L"Microphone",
                           deviceGuid ? deviceGuid : L"");
    }

    Slot* ClaimSlotIn(Section& s, LONG64 key, uint64_t now, const wchar_t* name, const wchar_t* device) noexcept
    {
        // Stale = not updated for kSlotStaleMs. A tick newer than `now` (its owner published meanwhile) is fresh.
        auto stale = [&](const Slot& slot) { const uint64_t t = slot.tickMs; return now > t && now - t > kSlotStaleMs; };
        auto setNames = [&](Slot& slot) {
            if (name) wcsncpy_s(slot.name, name, _TRUNCATE);
            if (device) wcsncpy_s(slot.device, device, _TRUNCATE);
        };
        // A slot that changes owner: odd seq while the names and values change (readers skip it), so the tray
        // never sees the new owner's tick with the previous owner's name or meters (2026-12-01 review).
        const uint64_t claimTick = now > kClaimAgeMs ? now - kClaimAgeMs : 0;
        auto take = [&](Slot& slot) {
            const uint32_t even = slot.seq & ~1u;   // never inherit a half-finished update
            slot.seq = even + 1;
            setNames(slot);
            slot.values = Values{};
            slot.tickMs = claimTick;  // not current for readers, not stale for another device for 3 s
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&slot.seq), static_cast<LONG>(even + 2));   // full barrier
            return &slot;
        };
        auto own = [&](Slot& slot) {   // another stream of the same device, or this stream locking again
            setNames(slot);
            if (slot.tickMs >= claimTick)
                return &slot;   // published within 2 s (another stream of this device runs): keep its meters and tick
            // Nobody publishes: the meters are an earlier stream's (maybe an echo alert). Clear them like a take,
            // so the tray never shows them as this stream's (they looked current for ~0.3 s before 2026-12-01).
            // A writer holding the slot right now means it is current after all: then leave it.
            const uint32_t s = slot.seq;
            if (!(s & 1u) && static_cast<uint32_t>(InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&slot.seq),
                                                                              static_cast<LONG>(s + 1), static_cast<LONG>(s))) == s)
            {
                slot.values = Values{};
                slot.tickMs = claimTick;
                InterlockedExchange(reinterpret_cast<volatile LONG*>(&slot.seq), static_cast<LONG>(s + 2));   // full barrier
            }
            return &slot;
        };
        for (Slot& slot : s.slots)
            if (slot.key == key) return own(slot);
        // A free slot first, only then a stale one (2026-12-01): taking the first stale slot in index order
        // could take the slot of a microphone that is merely paused while free slots were left, and that
        // microphone then had no meters after it resumed (a false "recorded without the effect" in the tray).
        // A lost compare-exchange may have been won by another stream of the same device: then share its slot.
        // Left open (rare, older than 2026-12-01): two devices racing for the same stale slot in the few
        // instructions between one's compare-exchange and its tick write.
        for (Slot& slot : s.slots)
            if (slot.key == 0)
            {
                if (InterlockedCompareExchange64(&slot.key, key, 0) == 0) return take(slot);
                if (slot.key == key) return own(slot);
            }
        for (int attempt = 0; attempt < kMaxSlots; ++attempt)   // the longest unused stale slot
        {
            Slot* oldest = nullptr;
            for (Slot& slot : s.slots)
            {
                if (slot.key == key) return own(slot);
                if (slot.key != 0 && stale(slot) && (!oldest || slot.tickMs < oldest->tickMs))
                    oldest = &slot;
            }
            if (!oldest)
                return nullptr;
            const LONG64 old = oldest->key;
            if (old != 0 && stale(*oldest) && InterlockedCompareExchange64(&oldest->key, key, old) == old)
                return take(*oldest);
        }
        return nullptr;
    }

    // Several streams of one microphone share its slot: a writer takes the slot by moving seq from even
    // to odd with a compare-exchange, and skips this update (no waiting: real-time) if another writer
    // holds it or the slot now belongs to another device.
    void Publish(Slot* slot, LONG64 key, const Values& v) noexcept
    {
        if (!slot || slot->key != key)
            return;
        const uint32_t s = slot->seq;
        if ((s & 1u) || static_cast<uint32_t>(InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&slot->seq),
                                                                          static_cast<LONG>(s + 1), static_cast<LONG>(s))) != s)
            return;
        slot->values = v;
        slot->tickMs = GetTickCount64();
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&slot->seq), static_cast<LONG>(s + 2));  // full barrier
    }

    int ReadAll(Device (&out)[kMaxSlots], uint64_t maxAgeMs) noexcept
    {
        HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, kSectionName);
        if (!h)
            return 0;
        const auto* s = static_cast<const Section*>(MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(Section)));
        int n = 0;
        if (s && s->version == kVersion)
        {
            const uint64_t now = GetTickCount64();
            for (const Slot& slot : s->slots)
            {
                if (slot.key == 0)
                    continue;
                for (int tries = 0; tries < 8; ++tries)
                {
                    const uint32_t s1 = slot.seq;
                    if (s1 & 1u)
                    {
                        YieldProcessor();   // a write in progress: give it a moment (full review 2026-12-01)
                        continue;
                    }
                    std::atomic_thread_fence(std::memory_order_acquire);
                    Device d{};
                    std::memcpy(d.name, slot.name, sizeof(d.name));
                    std::memcpy(d.device, slot.device, sizeof(d.device));
                    std::memcpy(&d.values, const_cast<const Values*>(&slot.values), sizeof(Values));
                    d.name[std::size(d.name) - 1] = d.device[std::size(d.device) - 1] = 0;  // never trust the other side to terminate
                    const uint64_t tick = slot.tickMs;
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (slot.seq != s1)
                        continue;
                    if (tick && (tick >= now || now - tick <= maxAgeMs))   // published after `now` was read: fresh
                        out[n++] = d;
                    break;
                }
            }
        }
        if (s)
            UnmapViewOfFile(s);
        CloseHandle(h);
        return n;
    }
}
