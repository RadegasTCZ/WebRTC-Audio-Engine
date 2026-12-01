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
    sessionwatch::PassFn g_onPass;

    struct Watched
    {
        std::wstring guid, name;
        IAudioSessionManager2* mgr = nullptr;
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

    // The active capture endpoints with our pack selected, each with its session manager. Keeps the managers
    // of microphones that stay (no gap in their counts). Returns the HRESULT of the enumeration.
    HRESULT BuildSet(std::vector<Watched>& set)
    {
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
            col->GetCount(&n);
            for (UINT i = 0; i < n; ++i)
            {
                IMMDevice* dev = nullptr;
                IPropertyStore* ps = nullptr;
                LPWSTR id = nullptr;
                if (SUCCEEDED(col->Item(i, &dev)) && SUCCEEDED(dev->GetId(&id)) && SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) &&
                    app::UsesOurPack(ps))
                {
                    Watched w{app::EndpointGuid(id), FriendlyName(ps)};
                    for (Watched& old : set)   // keep a working manager
                        if (old.mgr && _wcsicmp(old.guid.c_str(), w.guid.c_str()) == 0)
                            std::swap(w.mgr, old.mgr);
                    if (!w.mgr)
                        dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&w.mgr));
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

    DWORD WINAPI Worker(void*)
    {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::vector<Watched> set;
        std::wstring lastNames;
        HRESULT lastError = S_OK;
        ULONGLONG setAt = 0;
        DWORD wait = 0;
        while (!g_stop.load())
        {
            if (wait > 0)
                WaitForSingleObject(g_wake, wait);
            if (g_stop.load())
                break;
            const ULONGLONG now = GetTickCount64();
            bool failed = false;   // any read of this pass: then rebuild everything next pass
            auto fail = [&](HRESULT hr, const wchar_t* what) {
                failed = true;
                if (hr != lastError)   // once per new error code, not every second
                    traylog::Write(L"Watcher: %s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
                lastError = hr;
            };
            if (g_refresh.exchange(false) || now - setAt >= kSetRefreshMs)
            {
                const HRESULT hr = BuildSet(set);
                setAt = now;
                if (FAILED(hr))
                    fail(hr, L"listing the microphones");
                else
                {
                    const std::wstring names = Names(set);
                    if (names != lastNames)
                        traylog::Write(L"Watching microphones with the effect: %s", names.c_str());
                    lastNames = names;
                }
            }
            sessionwatch::Sample sample;
            sample.tickMs = now;
            for (const Watched& w : set)
            {
                sessionwatch::Mic m{w.guid, w.name};
                m.error = CountActive(w.mgr, m.activeSessions);
                if (FAILED(m.error))
                {
                    // Device gone, audio service restarted, ...: counted as not in use until it reads again.
                    m.activeSessions = 0;
                    fail(m.error, L"reading a microphone's sessions");
                }
                sample.mics.push_back(std::move(m));
            }
            if (failed)
                g_refresh = true;
            else if (lastError != S_OK)
            {
                traylog::Write(L"Watcher: reading the microphones works again");
                lastError = S_OK;
            }
            sample.slotCount = telemetry::ReadAll(sample.slots, 1500);
            wait = g_onPass ? g_onPass(sample) : 1000;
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
        g_onPass = std::move(onPass);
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
