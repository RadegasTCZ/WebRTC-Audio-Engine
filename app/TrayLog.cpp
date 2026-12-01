// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "TrayLog.h"
#include <aclapi.h>
#include <strsafe.h>
#include <cstdarg>

namespace
{
    constexpr wchar_t kFolderName[] = L"WebrtcAudioEngine-Tray";
    constexpr LONGLONG kRollBytes = 256 * 1024;
    constexpr LONGLONG kMaxBytes = 4 * kRollBytes;   // when the roll is blocked, append up to this, then drop

    SRWLOCK g_lock = SRWLOCK_INIT;  // guards everything below
    int g_state = -1;               // -1 = prepare at the next line, 0 = unusable (tried again after kRetryMs), 1 = ok
    ULONGLONG g_failedAt = 0;       // when it became unusable
    constexpr ULONGLONG kRetryMs = 30000;
    wchar_t g_dir[MAX_PATH] = L"";
    wchar_t g_file[MAX_PATH] = L"";
    wchar_t g_old[MAX_PATH] = L"";
    int g_testLog = -1;             // -1 = not read yet

    // The folder must not be a link and must belong to this account, SYSTEM or Administrators (an elevated
    // run of the same user creates it owned by Administrators). It inherits the ACL of the user's temp folder.
    bool OwnerTrusted(PSID owner) noexcept
    {
        if (!owner)
            return false;
        if (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid))
            return true;
        bool self = false;
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        {
            BYTE buf[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
            DWORD len = 0;
            if (GetTokenInformation(token, TokenUser, buf, sizeof(buf), &len))
                self = EqualSid(owner, reinterpret_cast<TOKEN_USER*>(buf)->User.Sid) != FALSE;
            CloseHandle(token);
        }
        return self;
    }

    bool Prepare() noexcept
    {
        wchar_t temp[MAX_PATH];
        const DWORD n = GetTempPathW(MAX_PATH, temp);
        if (n == 0 || n >= MAX_PATH || FAILED(StringCchPrintfW(g_dir, MAX_PATH, L"%s%s", temp, kFolderName)) ||
            FAILED(StringCchPrintfW(g_file, MAX_PATH, L"%s\\tray.log", g_dir)) ||
            FAILED(StringCchPrintfW(g_old, MAX_PATH, L"%s\\tray.old.log", g_dir)))
            return false;
        CreateDirectoryW(g_dir, nullptr);  // fails harmlessly if it already exists; checked below either way
        const DWORD attrs = GetFileAttributesW(g_dir);
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            return false;
        PSID owner = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        const bool ok = GetNamedSecurityInfoW(g_dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr,
                                              &sd) == ERROR_SUCCESS &&
                        OwnerTrusted(owner);
        LocalFree(sd);
        return ok;
    }

    // Opens tray.log for appending; never follows a link. INVALID_HANDLE_VALUE on failure.
    HANDLE OpenLog(LONGLONG& size) noexcept
    {
        HANDLE h = CreateFileW(g_file, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return h;
        FILE_ATTRIBUTE_TAG_INFO tag{};
        LARGE_INTEGER sz{};
        if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag)) || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !GetFileSizeEx(h, &sz))
        {
            CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
        size = sz.QuadPart;
        return h;
    }
}

namespace traylog
{
    void Write(const wchar_t* fmt, ...) noexcept
    {
        wchar_t msg[1024];
        va_list args;
        va_start(args, fmt);
        StringCchVPrintfW(msg, ARRAYSIZE(msg), fmt, args);
        va_end(args);

        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t line[1100];
        StringCchPrintfW(line, ARRAYSIZE(line), L"%04u-%02u-%02u %02u:%02u:%02u.%03u  %s\r\n", t.wYear, t.wMonth, t.wDay, t.wHour,
                         t.wMinute, t.wSecond, t.wMilliseconds, msg);
        OutputDebugStringW(line);  // visible in DebugView even without a file
        char utf8[3300];           // microphone names may hold any characters: store as UTF-8
        const int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr);
        if (n <= 1)
            return;

        AcquireSRWLockExclusive(&g_lock);
        // TEMP not ready at the first line, or the folder removed by a temp cleaner while the tray runs: prepare it
        // again, at most every kRetryMs (full review 2026-12-01).
        if (g_state == 0 && GetTickCount64() - g_failedAt >= kRetryMs)
            g_state = -1;
        if (g_state < 0)
        {
            g_state = Prepare() ? 1 : 0;
            g_failedAt = GetTickCount64();
        }
        if (g_state == 1)
        {
            LONGLONG size = 0;
            HANDLE h = OpenLog(size);
            if (h == INVALID_HANDLE_VALUE)
            {
                // The folder removed meanwhile: prepare it again and try once more. A file that another program
                // holds open (a copy in progress) loses only this line; only a folder that cannot be prepared waits
                // kRetryMs (release review 2026-12-01: one refused open silenced the log for 30 s).
                if (Prepare())
                    h = OpenLog(size);
                else
                {
                    g_state = 0;
                    g_failedAt = GetTickCount64();
                }
            }
            if (h != INVALID_HANDLE_VALUE && size >= kRollBytes)
            {
                // Roll: the current file becomes tray.old.log (replacing the previous one), then start a new one.
                // Another program holding either file open can block the rename: then keep appending (up to
                // kMaxBytes) rather than lose every line until it lets go (review 2026-12-01).
                CloseHandle(h);
                h = INVALID_HANDLE_VALUE;
                if (MoveFileExW(g_file, g_old, MOVEFILE_REPLACE_EXISTING) || size < kMaxBytes)
                    h = OpenLog(size);
            }
            if (h != INVALID_HANDLE_VALUE)
            {
                DWORD written = 0;
                WriteFile(h, utf8, static_cast<DWORD>(n - 1), &written, nullptr);
                CloseHandle(h);
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }

    bool TestLog() noexcept
    {
        AcquireSRWLockExclusive(&g_lock);
        if (g_testLog < 0)
        {
            DWORD v = 0, size = sizeof(v);
            g_testLog = RegGetValueW(HKEY_CURRENT_USER, L"Software\\WebrtcAudioEngine", L"TrayTestLog", RRF_RT_REG_DWORD, nullptr, &v,
                                     &size) == ERROR_SUCCESS && v == 1
                            ? 1
                            : 0;
        }
        const bool on = g_testLog == 1;
        ReleaseSRWLockExclusive(&g_lock);
        return on;
    }
}
