// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "SessionWatch.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <algorithm>
#include <atomic>
#include "App.h"
#include "TrayLog.h"

namespace
{
    constexpr DWORD kSetRefreshMs = 10000;   // look for added/removed/changed microphones at least this often
    constexpr DWORD kStopWaitMs = 2000;      // an exit never waits longer for a stuck audio call

    HANDLE g_thread = nullptr;
    HANDLE g_wake = nullptr;                 // auto-reset: Poke or Stop
    std::atomic<bool> g_stop{false}, g_refresh{true};
    std::atomic<sessionwatch::PassFn> g_onPass{nullptr};

    struct Watched
    {
        std::wstring guid, name;
        IAudioSessionManager2* mgr = nullptr;
        HRESULT activated = S_OK;   // why mgr is missing
    };

    void Release(std::vector<Watched>& set)
    {
        for (Watched& w : set)
            if (w.mgr) w.mgr->Release();
        set.clear();
    }

    std::wstring FriendlyName(IPropertyStore* ps)
    {
        std::wstring s;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            s = v.pwszVal;
        PropVariantClear(&v);
        return s.empty() ? L"Microphone" : s;
    }

    // The active capture endpoints with our pack selected, each with a session manager activated afresh (a
    // manager kept from before an audio service restart could keep reporting sessions that are gone, or fail
    // for good; 2026-12-01 review). Returns the HRESULT of the enumeration; on a failure the old set stays.
    // unreadable: endpoints that could not be read (left out until the next rebuild).
    HRESULT BuildSet(std::vector<Watched>& set, int& unreadable)
    {
        unreadable = 0;
        IMMDeviceEnumerator* en = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&en));
        if (FAILED(hr))
            return hr;
        std::vector<Watched> next;
        IMMDeviceCollection* col = nullptr;
        hr = en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col);
        if (SUCCEEDED(hr))
        {
            UINT n = 0;
            hr = col->GetCount(&n);
            for (UINT i = 0; SUCCEEDED(hr) && i < n; ++i)
            {
                IMMDevice* dev = nullptr;
                IPropertyStore* ps = nullptr;
                LPWSTR id = nullptr;
                const bool read = SUCCEEDED(col->Item(i, &dev)) && SUCCEEDED(dev->GetId(&id)) && SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps));
                if (!read)
                    ++unreadable;
                else if (app::UsesOurPack(ps))
                {
                    Watched w{app::EndpointGuid(id), FriendlyName(ps)};
                    w.activated = dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&w.mgr));
                    if (FAILED(w.activated))
                        w.mgr = nullptr;
                    next.push_back(std::move(w));
                }
                if (ps) ps->Release();
                if (id) CoTaskMemFree(id);
                if (dev) dev->Release();
            }
            col->Release();
        }
        en->Release();
        if (SUCCEEDED(hr))
        {
            Release(set);
            set = std::move(next);
        }
        else
            Release(next);
        return hr;
    }

    // Active sessions on one microphone, without the system-sounds session. Nothing about their apps is read.
    HRESULT CountActive(IAudioSessionManager2* mgr, int& count)
    {
        count = 0;
        if (!mgr)
            return E_POINTER;
        IAudioSessionEnumerator* sessions = nullptr;
        HRESULT hr = mgr->GetSessionEnumerator(&sessions);
        if (FAILED(hr))
            return hr;
        int n = 0;
        hr = sessions->GetCount(&n);
        for (int i = 0; SUCCEEDED(hr) && i < n; ++i)
        {
            IAudioSessionControl* ctl = nullptr;
            if (FAILED(sessions->GetSession(i, &ctl)))
                continue;
            AudioSessionState state = AudioSessionStateInactive;
            if (SUCCEEDED(ctl->GetState(&state)) && state == AudioSessionStateActive)
            {
                IAudioSessionControl2* ctl2 = nullptr;
                const bool system = SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2))) &&
                                    ctl2->IsSystemSoundsSession() == S_OK;
                if (ctl2) ctl2->Release();
                if (!system) ++count;
            }
            ctl->Release();
        }
        sessions->Release();
        return hr;
    }

    std::wstring Names(const std::vector<Watched>& set)
    {
        std::wstring s;
        for (const Watched& w : set)
            s += (s.empty() ? L"" : L", ") + w.name;
        return s.empty() ? L"none" : s;
    }

    bool HasTelemetry(const sessionwatch::Sample& s, const std::wstring& guid)
    {
        for (int k = 0; k < s.slotCount; ++k)
            if (_wcsicmp(s.slots[k].device, guid.c_str()) == 0) return true;
        return false;
    }

    DWORD WINAPI Worker(void*)
    {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::vector<Watched> set;
        std::wstring lastNames;
        std::vector<HRESULT> logged;   // error codes logged since the last good pass (each only once)
        int lastUnreadable = 0;
        ULONGLONG setAt = 0;
        std::vector<std::wstring> suspectBefore;   // microphones in use without telemetry on the previous pass
        DWORD wait = 0;
        while (!g_stop.load())
        {
            if (wait > 0)
                WaitForSingleObject(g_wake, wait);
            if (g_stop.load())
                break;
            const ULONGLONG now = GetTickCount64();
            bool failed = false;   // any read of this pass: then rebuild everything next pass
            auto fail = [&](HRESULT hr, const wchar_t* what, const wchar_t* name) {
                failed = true;
                if (std::find(logged.begin(), logged.end(), hr) != logged.end())
                    return;   // once per error code until it works again, not every second
                logged.push_back(hr);
                traylog::Write(L"Watcher: %s%s failed (0x%08lX)", what, name, static_cast<unsigned long>(hr));
            };
            if (g_refresh.exchange(false) || now - setAt >= kSetRefreshMs)
            {
                int unreadable = 0;
                const HRESULT hr = BuildSet(set, unreadable);
                setAt = now;
                if (FAILED(hr))
                    fail(hr, L"listing the microphones", L"");
                else
                {
                    const std::wstring names = Names(set);
                    if (names != lastNames)
                        traylog::Write(L"Watching microphones with the effect: %s", names.c_str());
                    lastNames = names;
                    if (unreadable != lastUnreadable && unreadable > 0)
                        traylog::Write(L"Watcher: %d microphone(s) could not be read (left out until the next check)", unreadable);
                    else if (unreadable != lastUnreadable)
                        traylog::Write(L"Watcher: every microphone can be read again");
                    lastUnreadable = unreadable;
                }
            }
            sessionwatch::Sample sample;
            sample.tickMs = now;
            for (const Watched& w : set)
            {
                sessionwatch::Mic m{w.guid, w.name};
                if (!w.mgr)
                {
                    m.error = FAILED(w.activated) ? w.activated : E_POINTER;
                    fail(m.error, L"connecting to the sessions of ", w.name.c_str());
                }
                else if (FAILED(m.error = CountActive(w.mgr, m.activeSessions)))
                    fail(m.error, L"reading the sessions of ", w.name.c_str());
                if (FAILED(m.error))
                    m.activeSessions = 0;   // device gone, audio service restarted, ...: not in use until it reads again
                sample.mics.push_back(std::move(m));
            }
            if (failed)
                g_refresh = true;
            else if (!logged.empty())
            {
                traylog::Write(L"Watcher: reading the microphones works again");
                logged.clear();
            }
            sample.slotCount = telemetry::ReadAll(sample.slots, 1500);
            // A microphone in use without telemetry is about to be called a bypass: list the microphones and
            // connect to their sessions afresh first (once per suspicion of each microphone, also while another
            // one stays red; the on-delay is 2 s, passes 250 ms).
            std::vector<std::wstring> suspect;
            for (const sessionwatch::Mic& m : sample.mics)
                if (m.activeSessions > 0 && !HasTelemetry(sample, m.guid))
                    suspect.push_back(m.guid);
            for (const std::wstring& guid : suspect)
                if (std::find(suspectBefore.begin(), suspectBefore.end(), guid) == suspectBefore.end())
                    g_refresh = true;
            suspectBefore = std::move(suspect);
            const sessionwatch::PassFn onPass = g_onPass.load();
            wait = onPass ? onPass(sample) : 1000;
            wait = std::clamp<DWORD>(wait, 100, failed ? 1000 : 60000);
        }
        Release(set);
        if (SUCCEEDED(co))
            CoUninitialize();
        return 0;
    }
}

namespace sessionwatch
{
    bool Start(PassFn onPass)
    {
        if (g_thread)
            return true;
        g_onPass = onPass;
        g_stop = false;
        g_refresh = true;
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!g_wake)
            return false;
        g_thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (!g_thread)
        {
            CloseHandle(g_wake);
            g_wake = nullptr;
            return false;
        }
        return true;
    }

    void Poke()
    {
        g_refresh = true;
        if (g_wake)
            SetEvent(g_wake);
    }

    void Stop()
    {
        if (!g_thread)
            return;
        g_stop = true;
        SetEvent(g_wake);
        if (WaitForSingleObject(g_thread, kStopWaitMs) == WAIT_OBJECT_0)
        {
            CloseHandle(g_wake);   // only once the thread is gone (it may still be waiting on it otherwise)
            g_wake = nullptr;
        }
        else
            traylog::Write(L"Watcher: did not stop within %lu ms (an audio call hangs); exiting anyway",
                           static_cast<unsigned long>(kStopWaitMs));
        CloseHandle(g_thread);
        g_thread = nullptr;
    }
}
