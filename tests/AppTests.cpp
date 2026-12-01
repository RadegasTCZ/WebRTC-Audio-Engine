// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
// Offline tests for the settings app's pure logic: the accent contrast guard (app/Theme) and the microphone
// status model (app/MicStatus). No window, no audio, no registry; time is passed in.
#include "../app/MicStatus.h"
#include "../app/Theme.h"
#include "../app/Glyph.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

static int g_failures = 0, g_checks = 0;
#define EXPECT(cond, ...) do { ++g_checks; if (!(cond)) { std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)

using namespace micstatus;

// ================================================================================================ theme

static COLORREF Hex(unsigned v) { return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF); }
static unsigned ToHex(COLORREF c) { return (unsigned(GetRValue(c)) << 16) | (unsigned(GetGValue(c)) << 8) | GetBValue(c); }
static bool Near(double a, double b, double tol) { return std::abs(a - b) <= tol; }
static bool IsGrey(COLORREF c) { return GetRValue(c) == GetGValue(c) && GetGValue(c) == GetBValue(c); }

// HSL, only to make "Windows-like" synthetic palettes for the tests (the app itself never steps colours).
static void ToHsl(COLORREF c, double& h, double& s, double& l)
{
    const double r = GetRValue(c) / 255.0, g = GetGValue(c) / 255.0, b = GetBValue(c) / 255.0;
    const double mx = std::max({r, g, b}), mn = std::min({r, g, b});
    l = (mx + mn) / 2;
    h = s = 0;
    if (mx == mn) return;
    const double d = mx - mn;
    s = l > 0.5 ? d / (2 - mx - mn) : d / (mx + mn);
    if (mx == r) h = (g - b) / d + (g < b ? 6 : 0);
    else if (mx == g) h = (b - r) / d + 2;
    else h = (r - g) / d + 4;
    h /= 6;
}

static double HueChannel(double p, double q, double t)
{
    if (t < 0) t += 1;
    if (t > 1) t -= 1;
    if (t < 1.0 / 6) return p + (q - p) * 6 * t;
    if (t < 0.5) return q;
    if (t < 2.0 / 3) return p + (q - p) * (2.0 / 3 - t) * 6;
    return p;
}

static COLORREF ShiftL(COLORREF c, double delta)
{
    double h, s, l;
    ToHsl(c, h, s, l);
    l = std::clamp(l + delta, 0.0, 1.0);
    double r = l, g = l, b = l;
    if (s > 0)
    {
        const double q = l < 0.5 ? l * (1 + s) : l + s - l * s, p = 2 * l - q;
        r = HueChannel(p, q, h + 1.0 / 3);
        g = HueChannel(p, q, h);
        b = HueChannel(p, q, h - 1.0 / 3);
    }
    auto to = [](double v) { return static_cast<BYTE>(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
    return RGB(to(r), to(g), to(b));
}

// Shades about as far apart as Windows' own for the default blue (L +7/+23/+38 %, -4/-13/-22 %).
static theme::AccentPalette Stepped(COLORREF base)
{
    return {base, ShiftL(base, 0.08), ShiftL(base, 0.22), ShiftL(base, 0.36), ShiftL(base, -0.05), ShiftL(base, -0.13), ShiftL(base, -0.22)};
}
// Worst case: Windows' shades are all the base colour itself.
static theme::AccentPalette Flat(COLORREF c) { return {c, c, c, c, c, c, c}; }

static double Worst(COLORREF c, std::initializer_list<COLORREF> surfaces)
{
    double w = 99;
    for (COLORREF s : surfaces) w = std::min(w, theme::Contrast(c, s));
    return w;
}

// Settings > Personalization > Colors (CommunityToolkit FluentColorPalette), in the grid order.
static const unsigned kPresets[48] = {
    0xFFB900, 0xFF8C00, 0xF7630C, 0xCA5010, 0xDA3B01, 0xEF6950, 0xD13438, 0xFF4343, 0xE74856, 0xE81123, 0xEA005E, 0xC30052,
    0xE3008C, 0xBF0077, 0xC239B3, 0x9A0089, 0x0078D4, 0x0063B1, 0x8E8CD8, 0x6B69D6, 0x8764B8, 0x744DA9, 0xB146C2, 0x881798,
    0x0099BC, 0x2D7D9A, 0x00B7C3, 0x038387, 0x00B294, 0x018574, 0x00CC6A, 0x10893E, 0x7A7574, 0x5D5A58, 0x68768A, 0x515C6B,
    0x567C73, 0x486860, 0x498205, 0x107C10, 0x767676, 0x4C4A48, 0x69797E, 0x4A5459, 0x647C64, 0x525E54, 0x847545, 0x7E735F,
};
static const unsigned kGreys[5] = {0x303030, 0x767676, 0x808080, 0xE0E0E0, 0xF8F8F8};

// The guard's promises for one palette, both modes. Returns false (and describes the first broken one) on a miss.
static bool GuardHolds(const theme::AccentPalette& p, char* why, size_t whySize)
{
    const theme::AccentPalette& blue = theme::kDefaultBlue;
    for (bool dark : {true, false})
    {
        const theme::Surfaces s = theme::DefaultSurfaces(dark);
        const COLORREF sw = theme::SwitchAccent(p, dark, s), link = theme::LinkAccent(p, dark, s);
        const double swWorst = Worst(sw, {s.bg, s.card, s.control}), linkWorst = Worst(link, {s.bg, s.card});
        const double knob = theme::Contrast(sw, theme::OnAccent(sw));
        // Windows' shade, its next shade the mode's way, or the default blue's shade: nothing else.
        const COLORREF first = dark ? p.light2 : p.dark1, second = dark ? p.light3 : p.dark2;
        const bool swSource = sw == first || sw == second || sw == (dark ? blue.light2 : blue.dark1);
        const bool swFirst = Worst(first, {s.bg, s.card, s.control}) < theme::kSwitchContrast || sw == first;
        const COLORREF linkFirst = dark ? p.light3 : p.dark2;
        const bool linkSource = link == linkFirst || (!dark && link == p.dark3) || link == (dark ? blue.light3 : blue.dark2);
        const bool linkPrefers = Worst(linkFirst, {s.bg, s.card}) < theme::kLinkContrast || link == linkFirst;
        const char* broken = swWorst < 3.0 ? "switch < 3:1" : linkWorst < 4.5 ? "link < 4.5:1" : knob < 4.5 ? "knob < 4.5:1"
                           : !swSource ? "switch from elsewhere" : !swFirst ? "readable Windows shade skipped"
                           : !linkSource ? "link from elsewhere" : !linkPrefers ? "readable link shade skipped" : nullptr;
        if (broken)
        {
            std::snprintf(why, whySize, "%s mode, accent #%06X: %s (switch #%06X %.2f, link #%06X %.2f, knob %.2f)", dark ? "dark" : "light",
                          ToHex(p.accent), broken, ToHex(sw), swWorst, ToHex(link), linkWorst, knob);
            return false;
        }
    }
    return true;
}

static void CheckGuardOver(const char* what, const std::vector<theme::AccentPalette>& palettes)
{
    int bad = 0;
    char first[256] = "";
    for (const theme::AccentPalette& p : palettes)
    {
        char why[256];
        if (!GuardHolds(p, why, sizeof(why)) && bad++ == 0) std::snprintf(first, sizeof(first), "%s", why);
    }
    EXPECT(bad == 0, "%s: %d of %zu palettes break the guard; first: %s", what, bad, palettes.size(), first);
}

static void TestWcag()
{
    std::printf("[1] WCAG luminance and contrast against known values\n");
    EXPECT(Near(theme::Luminance(RGB(255, 255, 255)), 1.0, 1e-12), "white luminance %.6f", theme::Luminance(RGB(255, 255, 255)));
    EXPECT(theme::Luminance(RGB(0, 0, 0)) == 0.0, "black luminance %.6f", theme::Luminance(RGB(0, 0, 0)));
    EXPECT(Near(theme::Luminance(RGB(255, 0, 0)), 0.2126, 1e-9), "red luminance");
    EXPECT(Near(theme::Luminance(RGB(0, 255, 0)), 0.7152, 1e-9), "green luminance");
    EXPECT(Near(theme::Luminance(RGB(0, 0, 255)), 0.0722, 1e-9), "blue luminance");
    EXPECT(Near(theme::Luminance(Hex(0x808080)), 0.21586, 1e-4), "#808080 luminance %.5f", theme::Luminance(Hex(0x808080)));
    EXPECT(Near(theme::Contrast(RGB(0, 0, 0), RGB(255, 255, 255)), 21.0, 1e-9), "black/white");
    EXPECT(theme::Contrast(Hex(0x123456), Hex(0x123456)) == 1.0, "same colour");
    EXPECT(theme::Contrast(Hex(0x0078D4), Hex(0xFFFFFF)) == theme::Contrast(Hex(0xFFFFFF), Hex(0x0078D4)), "not symmetric");
    struct Known { unsigned a, b; double ratio; } const known[] = {
        {0x767676, 0xFFFFFF, 4.54}, {0x777777, 0xFFFFFF, 4.48}, {0x0078D4, 0xFFFFFF, 4.53}, {0x0078D4, 0x202020, 3.60},
        {0x4CC2FF, 0x383838, 5.85}, {0x4CC2FF, 0x202020, 8.12}, {0x0067C0, 0xF0F0F0, 4.98}, {0x0A213A, 0x2B2B2B, 1.15},
        {0xE84855, 0x202020, 4.26}, {0x99EBFF, 0x2B2B2B, 10.6}, {0x003E92, 0xF3F3F3, 9.0}, {0xFFB900, 0xFFFFFF, 1.72},
    };
    for (const Known& k : known)
    {
        const double c = theme::Contrast(Hex(k.a), Hex(k.b));
        EXPECT(Near(c, k.ratio, 0.006 + (k.ratio >= 9 ? 0.05 : 0)), "#%06X on #%06X: %.3f, expected %.2f", k.a, k.b, c, k.ratio);
    }
}

static void TestGuardKnownPalettes()
{
    std::printf("[2] Windows' shades: default blue, this PC, the next shade, the default blue as last resort\n");
    const theme::Surfaces dark = theme::DefaultSurfaces(true), light = theme::DefaultSurfaces(false);
    // control = the hovered row (ui::Theme::controlHover), the surface the app checks (review 2026-12-01).
    EXPECT(dark.bg == Hex(0x202020) && dark.card == Hex(0x2B2B2B) && dark.control == Hex(0x404040), "dark surfaces");
    EXPECT(light.bg == Hex(0xF3F3F3) && light.card == Hex(0xFFFFFF) && light.control == Hex(0xE8E8E8), "light surfaces");

    const theme::AccentPalette& blue = theme::kDefaultBlue;
    EXPECT(ToHex(theme::SwitchAccent(blue, true, dark)) == 0x4CC2FF, "default blue, dark switch #%06X", ToHex(theme::SwitchAccent(blue, true, dark)));
    EXPECT(ToHex(theme::SwitchAccent(blue, false, light)) == 0x0067C0, "default blue, light switch");
    EXPECT(ToHex(theme::LinkAccent(blue, true, dark)) == 0x99EBFF, "default blue, dark link");
    EXPECT(ToHex(theme::LinkAccent(blue, false, light)) == 0x003E92, "default blue, light link");
    EXPECT(theme::OnAccent(Hex(0x4CC2FF)) == RGB(0, 0, 0), "knob on Light2 should be black (WinUI)");
    EXPECT(theme::OnAccent(Hex(0x0067C0)) == RGB(255, 255, 255), "knob on Dark1 should be white (WinUI)");

    // The test laptop (research Q7): UISettings Dark3..Light3.
    const theme::AccentPalette pc{Hex(0x2475D1), Hex(0x3A8BDD), Hex(0x86C4EC), Hex(0xAFE5F7), Hex(0x1C5CB4), Hex(0x123C90), Hex(0x061866)};
    EXPECT(ToHex(theme::SwitchAccent(pc, true, dark)) == 0x86C4EC, "this PC, dark switch");
    EXPECT(ToHex(theme::SwitchAccent(pc, false, light)) == 0x1C5CB4, "this PC, light switch");
    EXPECT(ToHex(theme::LinkAccent(pc, true, dark)) == 0xAFE5F7, "this PC, dark link");
    EXPECT(ToHex(theme::LinkAccent(pc, false, light)) == 0x123C90, "this PC, light link");
    EXPECT(theme::OnAccent(Hex(0x86C4EC)) == RGB(0, 0, 0) && theme::OnAccent(Hex(0x1C5CB4)) == RGB(255, 255, 255), "this PC knobs");

    // Dark mode: Light2 too dark -> Light3; both too dark -> the default blue's Light2 (never the base or Light1).
    const COLORREF white = Hex(0xFFFFFF);
    EXPECT(ToHex(theme::SwitchAccent({white, white, Hex(0x606060), Hex(0xC0C0C0), 0, 0, 0}, true, dark)) == 0xC0C0C0, "dark: Light3 after a failing Light2");
    EXPECT(ToHex(theme::SwitchAccent({white, white, Hex(0x505050), Hex(0x606060), 0, 0, 0}, true, dark)) == 0x4CC2FF, "dark: default blue after Light2 + Light3");
    // Light mode: Dark1 too light -> Dark2; both -> the default blue's Dark1 (Dark3 is not tried for the switch).
    const COLORREF black = Hex(0x000000);
    EXPECT(ToHex(theme::SwitchAccent({black, 0, 0, 0, Hex(0xC0C0C0), Hex(0x505050), black}, false, light)) == 0x505050, "light: Dark2 after a failing Dark1");
    EXPECT(ToHex(theme::SwitchAccent({black, 0, 0, 0, Hex(0xC0C0C0), Hex(0xB0B0B0), black}, false, light)) == 0x0067C0, "light: default blue after Dark1 + Dark2");
    // Links: dark Light3 only, then blue; light Dark2, Dark3, then blue.
    EXPECT(ToHex(theme::LinkAccent({white, white, white, Hex(0x808080), 0, 0, 0}, true, dark)) == 0x99EBFF, "dark link: default blue after Light3");
    EXPECT(ToHex(theme::LinkAccent({black, 0, 0, 0, black, Hex(0x909090), Hex(0x202020)}, false, light)) == 0x202020, "light link: Dark3 after Dark2");
    EXPECT(ToHex(theme::LinkAccent({black, 0, 0, 0, black, Hex(0x909090), Hex(0x8A8A8A)}, false, light)) == 0x003E92, "light link: default blue last");
    // A link is text on bg/card: it is not held to the control track. #A0A0A0 passes the card but not 4.5 on #383838.
    const COLORREF l3 = Hex(0xA0A0A0);
    EXPECT(Worst(l3, {dark.bg, dark.card}) >= 4.5 && theme::LinkAccent({white, white, white, l3, 0, 0, 0}, true, dark) == l3, "dark link #A0A0A0 kept");
}

static void TestGuardGreys()
{
    std::printf("[3] grey accents: a readable grey like Windows' switches; blue only as the last resort\n");
    const theme::Surfaces dark = theme::DefaultSurfaces(true), light = theme::DefaultSurfaces(false);
    // Flat palettes (Windows' shades = the grey itself): readable greys stay, the others get the default blue.
    struct Flat1 { unsigned grey, darkSwitch, lightSwitch; } const flat[] = {
        {0x303030, 0x4CC2FF, 0x303030}, {0x767676, 0x4CC2FF, 0x767676}, {0x808080, 0x4CC2FF, 0x808080},
        {0xE0E0E0, 0xE0E0E0, 0x0067C0}, {0xF8F8F8, 0xF8F8F8, 0x0067C0},
    };
    for (const Flat1& f : flat)
    {
        const theme::AccentPalette p = Flat(Hex(f.grey));
        EXPECT(ToHex(theme::SwitchAccent(p, true, dark)) == f.darkSwitch, "flat #%06X dark: #%06X", f.grey, ToHex(theme::SwitchAccent(p, true, dark)));
        EXPECT(ToHex(theme::SwitchAccent(p, false, light)) == f.lightSwitch, "flat #%06X light: #%06X", f.grey, ToHex(theme::SwitchAccent(p, false, light)));
    }
    // Windows-like shades: every grey stays grey, except the two very light ones in light mode, whose darker
    // shades are still too light (research table (b)).
    for (unsigned g : kGreys)
    {
        const theme::AccentPalette p = Stepped(Hex(g));
        const COLORREF d = theme::SwitchAccent(p, true, dark), l = theme::SwitchAccent(p, false, light);
        EXPECT(IsGrey(d), "stepped #%06X dark: #%06X is not grey", g, ToHex(d));
        const bool blueExpected = g == 0xE0E0E0 || g == 0xF8F8F8;
        EXPECT(blueExpected ? ToHex(l) == 0x0067C0 : IsGrey(l), "stepped #%06X light: #%06X", g, ToHex(l));
    }
    std::vector<theme::AccentPalette> greys;
    for (unsigned g : kGreys) { greys.push_back(Flat(Hex(g))); greys.push_back(Stepped(Hex(g))); }
    CheckGuardOver("greys", greys);
}

static void TestGuardInvariants()
{
    std::printf("[4] guard invariants: 48 presets, greys, a grid and random palettes, both modes\n");
    std::vector<theme::AccentPalette> presets;
    int baseFailDark = 0, baseFailLight = 0;
    for (unsigned c : kPresets)
    {
        presets.push_back(Flat(Hex(c)));
        presets.push_back(Stepped(Hex(c)));
        const theme::Surfaces d = theme::DefaultSurfaces(true), l = theme::DefaultSurfaces(false);
        if (Worst(Hex(c), {d.bg, d.card}) < 3.0) ++baseFailDark;
        if (Worst(Hex(c), {l.bg, l.card}) < 3.0) ++baseFailLight;
    }
    std::printf("    base colours below 3:1 on bg/card: %d dark, %d light (research: 14 / 8)\n", baseFailDark, baseFailLight);
    EXPECT(baseFailDark == 14 && baseFailLight == 8, "preset table differs from the research");
    CheckGuardOver("48 presets", presets);

    std::vector<theme::AccentPalette> grid;
    for (int r = 0; r <= 255; r += 17)
        for (int g = 0; g <= 255; g += 17)
            for (int b = 0; b <= 255; b += 17)
            {
                grid.push_back(Flat(RGB(r, g, b)));
                grid.push_back(Stepped(RGB(r, g, b)));
            }
    CheckGuardOver("grid 16x16x16 (flat + stepped)", grid);

    std::mt19937 rng(7);
    std::uniform_int_distribution<int> channel(0, 255);
    auto any = [&] { return RGB(channel(rng), channel(rng), channel(rng)); };
    std::vector<theme::AccentPalette> random;
    for (int i = 0; i < 3000; ++i) random.push_back({any(), any(), any(), any(), any(), any(), any()});
    CheckGuardOver("3000 random palettes", random);

    // Black or white on any colour: always >= sqrt(21) = 4.58:1.
    double worstKnob = 99;
    for (int r = 0; r <= 255; r += 5)
        for (int g = 0; g <= 255; g += 5)
            for (int b = 0; b <= 255; b += 5)
                worstKnob = std::min(worstKnob, theme::Contrast(RGB(r, g, b), theme::OnAccent(RGB(r, g, b))));
    EXPECT(worstKnob >= 4.58, "on-accent colour down to %.3f:1", worstKnob);
    std::printf("    %zu palettes checked; on-accent never below %.2f:1\n", presets.size() + grid.size() + random.size(), worstKnob);
}

// ================================================================================================ status

// Sound playing, backlog and target fine. The echo is measured below the engine's floor, so the backlog / target rules
// decide (with no measurement, or the echo in place, they are not asked at all).
static telemetry::Values Quiet()
{
    telemetry::Values v{};
    v.aecRunning = 1;
    v.referenceDbfs = -30;
    v.refTargetMs = 40;
    v.refBacklogMs = 41;
    v.echoAfterRefMs = 3;
    return v;
}
static telemetry::Values Alerting(float backlog = 75) { telemetry::Values v = Quiet(); v.refBacklogMs = backlog; return v; }

static MicInput In(const wchar_t* guid, int sessions, std::optional<telemetry::Values> tel, const wchar_t* name = L"Mic", bool uses = true, bool connected = true)
{
    MicInput m;
    m.guid = guid;
    m.name = name;
    m.usesEffect = uses;
    m.connected = connected;
    m.activeSessions = sessions;
    m.telemetry = tel;
    return m;
}

static State One(Model& m, const MicInput& in, uint64_t t, bool busy = false)
{
    m.Update({in}, busy, t);
    return m.Mics().empty() ? State::Idle : m.Mics()[0].state;
}

// The watcher's 250 ms passes from `from` to `to` (inclusive) with the same input: the bypass on-delay needs passes
// in between (a gap over kMaxPassGapMs restarts it).
static void Hold(Model& m, const std::vector<MicInput>& in, uint64_t from, uint64_t to, bool busy = false)
{
    for (uint64_t t = from; t <= to; t += 250) m.Update(in, busy, t);
}
static void Hold(Model& m, const MicInput& in, uint64_t from, uint64_t to, bool busy = false)
{
    Hold(m, std::vector<MicInput>{in}, from, to, busy);
}

static const char* Name(State s)
{
    switch (s)
    {
    case State::Bypassed: return "Bypassed";
    case State::EchoTiming: return "EchoTiming";
    case State::Working: return "Working";
    default: return "Idle";
    }
}

static void TestEchoAlert()
{
    std::printf("[5] EchoAlert: playing reference, target > 60, valid backlog > target + 20, capped; sentinel; measured echo in place\n");
    EXPECT(!EchoAlert(Quiet()), "quiet values alert");
    telemetry::Values v = Quiet();
    v.refBacklogMs = 60;    EXPECT(!EchoAlert(v), "backlog = target + 20 is not above");
    v.refBacklogMs = 60.5f; EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "backlog 60.5 over a 40 target");
    v.referenceDbfs = -80;  EXPECT(!EchoAlert(v), "nothing playing must not alert (the false red after the speakers stop)");
    v.referenceDbfs = std::nanf(""); EXPECT(!EchoAlert(v), "NaN reference level");
    v = Alerting(); v.aecRunning = 0; EXPECT(!EchoAlert(v), "no reference running");
    v = Quiet(); v.refBacklogMs = -1;     EXPECT(!EchoAlert(v), "sentinel backlog -1");
    v.refBacklogMs = -0.02f;              EXPECT(!EchoAlert(v), "sentinel -1 sample = -0.02 ms");
    v.refBacklogMs = -500;                EXPECT(!EchoAlert(v), "sentinel -500");
    v.refTargetMs = 61;                   EXPECT(EchoAlertCause(v) == EchoCause::Target, "target 61 with no backlog");
    v.refTargetMs = 60;                   EXPECT(!EchoAlert(v), "target 60 is not above");
    v = Quiet(); v.refBacklogMs = std::nanf(""); EXPECT(!EchoAlert(v), "NaN backlog");
    v.refBacklogMs = INFINITY;            EXPECT(!EchoAlert(v), "infinite backlog (clamped like today: not finite = low end)");
    v.refBacklogMs = 5000;                EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "huge backlog (clamped to 999)");
    v = Quiet(); v.refTargetMs = std::nanf(""); v.refBacklogMs = 21; EXPECT(EchoAlert(v), "NaN target reads as 0 (today's clamp)");
    v = Quiet(); v.timingCapped = 1; v.refBacklogMs = -1; EXPECT(EchoAlertCause(v) == EchoCause::TooEarly, "capped alerts with the sentinel too");
    v.refTargetMs = 90; v.refBacklogMs = 200; EXPECT(EchoAlertCause(v) == EchoCause::TooEarly, "capped is named first");
    v.timingCapped = 0; EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "a high backlog is named before a high target");

    // The engine's own echo measurement settles it (2026-12-01: a webcam whose delay creeps, echo at +57 ms, queue 64 ms).
    v = Alerting(64); v.echoAfterRefMs = 57;   EXPECT(!EchoAlert(v), "echo measured +57 ms: a long queue is no problem");
    v = Quiet(); v.refTargetMs = 90; v.echoAfterRefMs = 20; EXPECT(!EchoAlert(v), "echo measured in place: a high target is no problem");
    v = Alerting(64); v.echoAfterRefMs = 8;    EXPECT(!EchoAlert(v), "8 ms (the engine's floor) is in place");
    v.echoAfterRefMs = 7.9f;                   EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "below the floor: the backlog rule decides");
    v.echoAfterRefMs = -6;                     EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "echo before the reference: the backlog rule decides");
    v.echoAfterRefMs = 600;                    EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "an implausible measurement is not taken");
    // Not measured (headphones: no echo picked up, or not yet this stream): nothing to line up (release review 2026-12-01).
    v.echoAfterRefMs = telemetry::Values::kNoEcho; EXPECT(!EchoAlert(v), "not measured: a long queue alone does not alert");
    v = Quiet(); v.echoAfterRefMs = telemetry::Values::kNoEcho; v.refTargetMs = 90; EXPECT(!EchoAlert(v), "not measured: a high target alone does not alert");
    v = Alerting(64); v.echoAfterRefMs = std::nanf("");  EXPECT(!EchoAlert(v), "NaN measurement counts as none");
    v.echoAfterRefMs = INFINITY;               EXPECT(!EchoAlert(v), "an infinite measurement counts as none");
    v.echoAfterRefMs = -INFINITY;              EXPECT(!EchoAlert(v), "a minus infinite measurement counts as none");
    v.echoAfterRefMs = -499;                   EXPECT(EchoAlertCause(v) == EchoCause::Backlog, "-499 is a measurement (below the floor)");
    v = Quiet(); v.timingCapped = 1; v.echoAfterRefMs = 20; EXPECT(EchoAlertCause(v) == EchoCause::TooEarly, "capped alerts whatever the measurement");
    v.echoAfterRefMs = telemetry::Values::kNoEcho; EXPECT(EchoAlertCause(v) == EchoCause::TooEarly, "capped alerts with no measurement too");
    v = Quiet(); v.echoAfterRefMs = 57; v.referenceDbfs = -80; v.refBacklogMs = 64; EXPECT(!EchoAlert(v), "nothing playing: still no alert");
}

static void TestStateTable()
{
    std::printf("[6] state table with an injected clock\n");
    {   // Working: on at once, off at once.
        Model m;
        auto tr = m.Update({In(L"{A}", 1, Quiet())}, false, 1000);
        EXPECT(m.Mics()[0].state == State::Working && tr.size() == 1 && tr[0].from == State::Idle && tr[0].to == State::Working, "Working on at once");
        EXPECT(One(m, In(L"{A}", 1, Quiet()), 1250) == State::Working, "Working holds");
        tr = m.Update({In(L"{A}", 0, std::nullopt)}, false, 1500);
        EXPECT(m.Mics()[0].state == State::Idle && tr.size() == 1 && tr[0].durationMs == 500, "Working off at once (duration %llu)",
               tr.empty() ? 0ull : static_cast<unsigned long long>(tr[0].durationMs));
        EXPECT(One(m, In(L"{A}", 0, Quiet()), 1750) == State::Working, "Working without a session (telemetry alone counts)");
    }
    {   // Bypassed: on after 2 s continuous, off at once.
        Model m;
        EXPECT(One(m, In(L"{A}", 2, std::nullopt), 0) == State::Idle, "bypass at 0 s");
        EXPECT(One(m, In(L"{A}", 2, std::nullopt), 1000) == State::Idle, "bypass at 1 s");
        EXPECT(One(m, In(L"{A}", 2, std::nullopt), 1999) == State::Idle, "bypass at 1.999 s");
        auto tr = m.Update({In(L"{A}", 2, std::nullopt)}, false, 2000);
        EXPECT(m.Mics()[0].state == State::Bypassed, "bypass at 2 s");
        EXPECT(tr.size() == 1 && tr[0].to == State::Bypassed && tr[0].activeSessions == 2 && !tr[0].processedBefore, "bypass start line");
        tr = m.Update({In(L"{A}", 2, Quiet())}, false, 5000);
        EXPECT(m.Mics()[0].state == State::Working && tr.size() == 1 && tr[0].from == State::Bypassed && tr[0].durationMs == 3000,
               "bypass off at once when processed");
        m.Update({In(L"{A}", 2, std::nullopt)}, false, 6000);
        Hold(m, In(L"{A}", 2, std::nullopt), 6250, 7750);
        EXPECT(One(m, In(L"{A}", 2, std::nullopt), 8000) == State::Bypassed, "bypassed again");
        EXPECT(One(m, In(L"{A}", 0, std::nullopt), 8100) == State::Idle, "bypass off at once when not in use");
    }
    {   // The 2 s must be continuous: one processed pass restarts it.
        Model m;
        One(m, In(L"{A}", 1, std::nullopt), 0);
        One(m, In(L"{A}", 1, std::nullopt), 1500);
        One(m, In(L"{A}", 1, Quiet()), 1750);
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 2000) == State::Idle, "bypass not continuous: still Idle at 2 s");
        Hold(m, In(L"{A}", 1, std::nullopt), 2250, 3750);
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 3999) == State::Idle, "1.999 s after the restart");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 4000) == State::Bypassed, "2 s after the restart");
    }
    {   // A stalled watcher: a gap between two passes counts as at most 1.5 s of the 2 s (reviews 2026-12-01).
        Model m;
        One(m, In(L"{A}", 1, std::nullopt), 0);   // a normal start seen before its telemetry...
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 2500) == State::Idle, "no bypass from two passes 2.5 s apart");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 2750) == State::Idle, "1.5 + 0.25 s counted");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 3000) == State::Bypassed, "1.5 + 0.5 s counted: 2 s of the condition");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 6000) == State::Bypassed, "a shown bypass survives a gap");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 20000) == State::Bypassed, "...also a long one");
        Model g;
        One(g, In(L"{A}", 1, std::nullopt), 0);
        EXPECT(One(g, In(L"{A}", 1, std::nullopt), 1500) == State::Idle, "a 1.5 s gap is no break...");
        EXPECT(One(g, In(L"{A}", 1, std::nullopt), 2000) == State::Bypassed, "...so 2 s after its start it shows");
        // Two passes, a 4 s stall, one more pass: 0.25 + 1.5 s, not yet (final review finding 4).
        Model c;
        One(c, In(L"{A}", 1, std::nullopt), 0);
        One(c, In(L"{A}", 1, std::nullopt), 250);
        EXPECT(One(c, In(L"{A}", 1, std::nullopt), 4250) == State::Idle, "two passes and a stall are not 2 s");
        EXPECT(One(c, In(L"{A}", 1, std::nullopt), 4500) == State::Bypassed, "the condition went on: 2 s counted");
        // A watcher slow on every pass (1.6 s apart) still shows a bypass.
        Model s;
        One(s, In(L"{A}", 1, std::nullopt), 0);
        EXPECT(One(s, In(L"{A}", 1, std::nullopt), 1600) == State::Idle, "slow passes: 1.5 s counted");
        EXPECT(One(s, In(L"{A}", 1, std::nullopt), 3200) == State::Bypassed, "slow passes: 3 s counted");
        One(s, In(L"{A}", 0, std::nullopt), 4800);
        One(s, In(L"{A}", 1, std::nullopt), 6400);
        EXPECT(One(s, In(L"{A}", 1, std::nullopt), 8000) == State::Idle, "after an end, the count starts over");
    }
    {   // Sleep and resume: the session stayed Active, the meters are as old as the sleep. A microphone that needs
        // a few seconds to deliver sound again is not a bypass; a real one still shows, 8 s after the wake.
        Model m;
        Hold(m, In(L"{A}", 1, Quiet()), 0, 1000);
        bool red = false;
        for (uint64_t t = 600000; t < 604000; t += 250)   // 10 min asleep, then 4 s without meters
            red |= One(m, In(L"{A}", 1, std::nullopt), t) == State::Bypassed;
        EXPECT(!red, "a slow device after a wake made a bypass");
        EXPECT(One(m, In(L"{A}", 1, Quiet()), 604000) == State::Working, "meters back: in use");
        Model r;
        Hold(r, In(L"{A}", 1, Quiet()), 0, 1000);
        One(r, In(L"{A}", 1, std::nullopt), 600000);
        Hold(r, In(L"{A}", 1, std::nullopt), 600250, 607750);
        EXPECT(r.Mics()[0].state != State::Bypassed, "held until 8 s after the wake");
        EXPECT(One(r, In(L"{A}", 1, std::nullopt), 608000) == State::Bypassed, "a real bypass shows 8 s after the wake");
    }
    {   // Echo red turning into bypass red: no plain pass in between (final review finding 5).
        Model m;
        Hold(m, In(L"{A}", 1, Alerting()), 0, 1000);
        std::vector<Transition> all;
        for (uint64_t t = 1250; t <= 4000; t += 250)
        {
            auto tr = m.Update({In(L"{A}", 1, std::nullopt)}, false, t);
            all.insert(all.end(), tr.begin(), tr.end());
        }
        EXPECT(all.size() == 1 && all[0].from == State::EchoTiming && all[0].to == State::Bypassed,
               "echo -> bypass directly (%zu transitions)", all.size());
    }
    {   // A normal start: telemetry 0.1-0.3 s after the session, any pass rate: never Bypassed.
        int bad = 0;
        for (uint64_t delay = 100; delay <= 300; delay += 50)
            for (uint64_t period : {50ull, 250ull, 1000ull})
            {
                Model m;
                State last = State::Idle;
                for (uint64_t t = 0; t <= 10000; t += period)
                {
                    last = One(m, In(L"{A}", 1, t >= delay ? std::optional<telemetry::Values>(Quiet()) : std::nullopt), 1000000 + t);
                    if (last == State::Bypassed) ++bad;
                }
                if (last != State::Working) ++bad;
            }
        EXPECT(bad == 0, "a normal start reached Bypassed (or did not end Working) %d times", bad);
    }
    {   // Stop: the session ends, the slot lingers 1.5 s: Working to the end of the linger, then Idle, never Bypassed.
        Model m;
        bool wrong = false;
        uint64_t idleAt = 0;
        for (uint64_t t = 0; t <= 9000; t += 250)
        {
            const int sessions = t < 5000 ? 1 : 0;
            const bool fresh = t < 6500;
            const State s = One(m, In(L"{A}", sessions, fresh ? std::optional<telemetry::Values>(Quiet()) : std::nullopt), t);
            if (s == State::Bypassed || (t < 6500 && s != State::Working)) wrong = true;
            if (s == State::Idle && !idleAt) idleAt = t;
        }
        EXPECT(!wrong && idleAt == 6500, "stop with a 1.5 s linger (Idle at %llu)", static_cast<unsigned long long>(idleAt));
    }
    {   // Stop the other way round: the telemetry ends first, the session lingers 1.9 s: still never Bypassed.
        Model m;
        bool everBypassed = false;
        for (uint64_t t = 0; t <= 9000; t += 100)
            everBypassed |= One(m, In(L"{A}", t < 6900 ? 1 : 0, t < 5000 ? std::optional<telemetry::Values>(Quiet()) : std::nullopt), t) == State::Bypassed;
        EXPECT(!everBypassed, "session lingering 1.9 s after the telemetry ended gave Bypassed");
    }
    {   // Echo timing: on at once, off 2 s after the last alerting pass, keeps the values that raised it.
        Model m;
        One(m, In(L"{A}", 1, Quiet()), 0);
        auto tr = m.Update({In(L"{A}", 1, Alerting(75))}, false, 250);
        EXPECT(m.Mics()[0].state == State::EchoTiming && tr.size() == 1 && tr[0].from == State::Working, "echo on at once");
        EXPECT(m.Mics()[0].echoCause == EchoCause::Backlog && m.Mics()[0].echoValues.refBacklogMs == 75, "echo values kept");
        One(m, In(L"{A}", 1, Alerting(80)), 500);
        EXPECT(One(m, In(L"{A}", 1, Quiet()), 750) == State::EchoTiming, "echo held after the condition ends");
        EXPECT(m.Mics()[0].echoValues.refBacklogMs == 80, "the red text keeps the last raising value during the hold (%.0f)", m.Mics()[0].echoValues.refBacklogMs);
        EXPECT(One(m, In(L"{A}", 1, Quiet()), 2499) == State::EchoTiming, "echo held at 1.999 s");
        tr = m.Update({In(L"{A}", 1, Quiet())}, false, 2500);
        EXPECT(m.Mics()[0].state == State::Working && tr.size() == 1 && tr[0].from == State::EchoTiming && tr[0].durationMs == 2250, "echo off 2 s after");
        EXPECT(m.Mics()[0].echoCause == EchoCause::None, "no echo cause after the hold");
        // A one-pass dip inside the alert does not end it.
        Model f;
        One(f, In(L"{A}", 1, Alerting()), 0);
        One(f, In(L"{A}", 1, Quiet()), 250);
        auto tf = f.Update({In(L"{A}", 1, Alerting())}, false, 500);
        EXPECT(f.Mics()[0].state == State::EchoTiming && tf.empty(), "a dip of one pass made a false end/start pair");
    }
    {   // Echo values that do not alert: nothing playing, or only the sentinel.
        Model m;
        telemetry::Values v = Quiet();
        v.referenceDbfs = -90;
        v.refTargetMs = 100;
        EXPECT(One(m, In(L"{A}", 1, v), 0) == State::Working, "target 100 with nothing playing is Working");
        v = Quiet();
        v.refBacklogMs = -1;
        EXPECT(One(m, In(L"{A}", 1, v), 250) == State::Working, "sentinel backlog is Working");
    }
    {   // Echo only while in use (owner, 2026-12-01): ends at once when the recording stops, even with the meters
        // still readable; never raised by meters left over after a stop; ends at once when no longer watched.
        Model m;
        One(m, In(L"{A}", 1, Alerting()), 0);
        EXPECT(One(m, In(L"{A}", 1, std::nullopt), 250) == State::EchoTiming, "hold runs on while still in use");
        EXPECT(One(m, In(L"{A}", 0, Alerting()), 500) == State::Working, "stopped: echo ends at once (meters still readable)");
        EXPECT(m.Mics()[0].echoCause == EchoCause::None, "no echo cause after a stop");
        EXPECT(One(m, In(L"{A}", 0, Alerting()), 750) == State::Working, "left-over alerting meters after a stop raise nothing");
        EXPECT(One(m, In(L"{A}", 0, std::nullopt), 1000) == State::Idle, "idle after the meters end");
        One(m, In(L"{A}", 1, Alerting()), 3000);
        EXPECT(One(m, In(L"{A}", 1, std::nullopt, L"Mic", true, false), 3250) == State::Idle, "disconnected: echo ends at once");
    }
    {   // Not watched (not connected, or the effect not selected): never a state.
        Model m;
        EXPECT(One(m, In(L"{A}", 1, std::nullopt, L"Mic", false, true), 0) == State::Idle, "effect not selected, t=0");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt, L"Mic", false, true), 5000) == State::Idle, "effect not selected: never Bypassed");
        EXPECT(One(m, In(L"{A}", 1, std::nullopt, L"Mic", true, false), 10000) == State::Idle, "not connected: never Bypassed");
        EXPECT(!m.Mics()[0].watched, "not connected is not watched");
    }
    {   // processedBefore: the slot vanished under a running stream (true) vs a raw start (false).
        Model m;
        One(m, In(L"{A}", 1, Quiet()), 0);
        One(m, In(L"{A}", 1, Quiet()), 1000);
        One(m, In(L"{A}", 1, std::nullopt), 1250);
        Hold(m, In(L"{A}", 1, std::nullopt), 1500, 3000);
        auto tr = m.Update({In(L"{A}", 1, std::nullopt)}, false, 3250);
        EXPECT(tr.size() == 1 && tr[0].to == State::Bypassed && tr[0].processedBefore && tr[0].activeSessions == 1, "processedBefore after a lost slot");
    }
}

static void TestUnknown()
{
    std::printf("[7] all 8 slots busy: a microphone without a slot is unknown, never flagged\n");
    Model m;
    for (uint64_t t = 0; t <= 5000; t += 250) EXPECT(One(m, In(L"{A}", 1, std::nullopt), t, true) == State::Idle, "unknown flagged at %llu", static_cast<unsigned long long>(t));
    EXPECT(m.Mics()[0].unknown, "unknown not reported");
    EXPECT(One(m, In(L"{A}", 1, std::nullopt), 5250) == State::Idle && !m.Mics()[0].unknown, "slots free again: the 2 s start now");
    Hold(m, In(L"{A}", 1, std::nullopt), 5500, 7000);
    EXPECT(One(m, In(L"{A}", 1, std::nullopt), 7249) == State::Idle, "not before 2 s after the slots freed");
    EXPECT(One(m, In(L"{A}", 1, std::nullopt), 7250) == State::Bypassed, "Bypassed 2 s after the slots freed");
    EXPECT(One(m, In(L"{A}", 1, std::nullopt), 7500, true) == State::Idle, "all busy again: the bypass ends at once");
    EXPECT(One(m, In(L"{A}", 1, Quiet()), 7750, true) == State::Working && !m.Mics()[0].unknown, "with its own slot it is Working, not unknown");
}

static void TestBlink()
{
    std::printf("[8] blink: first 60 s or until the flyout opens; the next bypass blinks again\n");
    Model m;
    Hold(m, In(L"{A}", 1, std::nullopt), 0, 2000);
    EXPECT(m.IconState() == State::Bypassed && m.Blinking(2000), "a new bypass blinks");
    EXPECT(m.Blinking(61999) && !m.Blinking(62000), "blinks exactly 60 s");
    // Passes every 250 ms throughout: a long jump of the clock would be a sleep and hold new bypasses back.
    Hold(m, In(L"{A}", 1, std::nullopt), 2250, 70000);
    EXPECT(m.IconState() == State::Bypassed && !m.Blinking(70000), "steady red after 60 s");
    Hold(m, In(L"{A}", 0, std::nullopt), 70250, 71000);
    EXPECT(m.IconState() == State::Idle && m.BlinkUntilMs() == 0, "bypass over: plain icon");
    Hold(m, In(L"{A}", 1, std::nullopt), 71250, 73250);
    EXPECT(m.Blinking(73250), "the next bypass blinks again");
    m.FlyoutOpened(74000);
    EXPECT(!m.Blinking(74000) && m.IconState() == State::Bypassed, "flyout opened: steady red");
    Hold(m, In(L"{A}", 1, std::nullopt), 73500, 90000);
    EXPECT(!m.Blinking(90000), "stays steady after the flyout closed");
    One(m, In(L"{A}", 1, Quiet()), 90250);
    Hold(m, In(L"{A}", 1, std::nullopt), 90500, 92500);
    EXPECT(m.Blinking(92500), "a bypass after the flyout was opened blinks again");
    // A flyout opened before a bypass begins does not silence it.
    Model n;
    n.FlyoutOpened(0);
    Hold(n, In(L"{A}", 1, std::nullopt), 100, 2100);
    EXPECT(n.Blinking(2100), "flyout opened earlier silenced a later bypass");
    // Two microphones: an old steady bypass and a new one: the new one makes the icon blink.
    Model two;
    Hold(two, {In(L"{A}", 1, std::nullopt), In(L"{B}", 0, std::nullopt)}, 0, 2000);
    two.FlyoutOpened(3000);
    Hold(two, {In(L"{A}", 1, std::nullopt), In(L"{B}", 1, std::nullopt)}, 4000, 6000);
    EXPECT(two.Blinking(6000) && two.BlinkUntilMs() == 66000, "second microphone's bypass blinks (until %llu)",
           static_cast<unsigned long long>(two.BlinkUntilMs()));
}

static void TestTwoMics()
{
    std::printf("[9] two microphones: the worst state wins; state kept per GUID across set changes\n");
    struct Case { std::optional<telemetry::Values> a; int aSessions; std::optional<telemetry::Values> b; int bSessions; State icon; } const cases[] = {
        {std::nullopt, 0, std::nullopt, 0, State::Idle},
        {Quiet(), 1, std::nullopt, 0, State::Working},
        {Quiet(), 1, Alerting(), 1, State::EchoTiming},
        {Alerting(), 1, std::nullopt, 1, State::Bypassed},
        {std::nullopt, 1, Quiet(), 1, State::Bypassed},
    };
    for (const Case& c : cases)
    {
        Model m;
        for (uint64_t t = 0; t <= 2000; t += 500)
            m.Update({In(L"{A}", c.aSessions, c.a, L"Laptop"), In(L"{B}", c.bSessions, c.b, L"Headset")}, false, t);
        EXPECT(m.IconState() == c.icon, "icon %s, expected %s", Name(m.IconState()), Name(c.icon));
    }

    // A bypass in progress survives a refresh of the microphone set (new order, a new one, other case/name).
    Model m;
    m.Update({In(L"{AAAA}", 1, std::nullopt, L"Headset"), In(L"{BBBB}", 1, Quiet(), L"Laptop")}, false, 0);
    auto tr = m.Update({In(L"{CCCC}", 0, std::nullopt, L"USB"), In(L"{bbbb}", 1, Quiet(), L"Laptop"), In(L"{aaaa}", 1, std::nullopt, L"Headset (renamed)")}, false, 1000);
    EXPECT(tr.empty(), "a set refresh made %zu false transition(s)", tr.size());
    tr = m.Update({In(L"{CCCC}", 0, std::nullopt, L"USB"), In(L"{bbbb}", 1, Quiet(), L"Laptop"), In(L"{aaaa}", 1, std::nullopt, L"Headset (renamed)")}, false, 2000);
    EXPECT(m.Mics()[2].state == State::Bypassed && tr.size() == 1 && tr[0].name == L"Headset (renamed)", "bypass kept its 2 s across the refresh");
    EXPECT(m.Mics()[1].state == State::Working && m.Mics()[1].sinceMs == 0, "Working kept its start across the refresh");
    // A microphone that disappears ends its state; when it comes back it starts from scratch.
    tr = m.Update({In(L"{bbbb}", 1, Quiet(), L"Laptop")}, false, 5000);
    EXPECT(tr.size() == 1 && tr[0].guid == L"{aaaa}" && tr[0].from == State::Bypassed && tr[0].to == State::Idle && tr[0].durationMs == 3000,
           "a vanished microphone ends its bypass");
    m.Update({In(L"{bbbb}", 1, Quiet()), In(L"{AAAA}", 1, std::nullopt)}, false, 6000);
    EXPECT(m.Mics()[1].state == State::Idle, "comes back: not Bypassed at once");
    Hold(m, {In(L"{bbbb}", 1, Quiet()), In(L"{AAAA}", 1, std::nullopt)}, 6250, 8000);
    EXPECT(m.Mics()[1].state == State::Bypassed, "comes back: Bypassed after its own 2 s");
    // Tray exit during a bypass: end lines for every state.
    tr = m.EndAll(9000);
    EXPECT(tr.size() == 2 && m.Mics().empty() && m.IconState() == State::Idle, "EndAll");
    bool sawBypass = false;
    for (const Transition& x : tr) sawBypass |= x.from == State::Bypassed && x.to == State::Idle && x.durationMs == 1000;
    EXPECT(sawBypass, "EndAll ends the bypass with its duration");
    // Duplicates and an empty GUID are tolerated.
    Model d;
    d.Update({In(L"{A}", 1, Quiet()), In(L"{a}", 0, std::nullopt), In(L"", 1, std::nullopt)}, false, 0);
    EXPECT(d.Mics().size() == 1 && d.Mics()[0].state == State::Working, "duplicate GUID or empty GUID");
}

static MicView V(const std::wstring& name, State s, const std::wstring& guid = L"")
{
    MicView v;
    v.guid = guid.empty() ? L"{" + name + L"}" : guid;
    v.name = name;
    v.state = s;
    return v;
}

static bool ValidUtf16(const std::wstring& s)
{
    for (size_t i = 0; i < s.size(); ++i)
    {
        const wchar_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF)
        {
            if (i + 1 >= s.size() || s[i + 1] < 0xDC00 || s[i + 1] > 0xDFFF) return false;
            ++i;
        }
        else if (c >= 0xDC00 && c <= 0xDFFF)
            return false;
    }
    return true;
}

static void TestHoverText()
{
    std::printf("[10] hover text: title first, worst first, at most 127 characters\n");
    Model m;
    EXPECT(m.HoverText() == L"WebRTC Audio Engine", "empty model");
    EXPECT(HoverText({V(L"Webcam", State::Idle)}) == L"WebRTC Audio Engine", "idle microphones are not listed");
    const std::wstring four = HoverText({V(L"Laptop Mic", State::Working), V(L"Headset Microphone", State::Bypassed), V(L"USB Mic", State::EchoTiming),
                                         V(L"Webcam", State::Idle)});
    EXPECT(four == L"WebRTC Audio Engine\nHeadset Microphone: recorded without the effect\nUSB Mic: echo timing\nLaptop Mic: in use", "order: %ls", four.c_str());
    EXPECT(HoverText({V(L"X", State::Working), V(L"Y", State::Working)}) == L"WebRTC Audio Engine\nX: in use\nY: in use", "ties keep list order");

    const std::wstring longName(200, L'A');
    const std::wstring one = HoverText({V(longName, State::Bypassed)});
    EXPECT(one.size() == 127 && one.rfind(L"WebRTC Audio Engine\nAAAA", 0) == 0 && one.find(L"\x2026: recorded without the effect") != std::wstring::npos,
           "one long name: %zu chars", one.size());

    std::vector<MicView> six;
    for (int i = 0; i < 6; ++i) six.push_back(V(L"Microphone number " + std::to_wstring(i) + L" with a long description", i == 5 ? State::Bypassed : State::Working));
    const std::wstring capped = HoverText(six);
    EXPECT(capped.size() <= 127, "six microphones: %zu chars", capped.size());
    EXPECT(capped.rfind(L"WebRTC Audio Engine\nMicrophone number 5", 0) == 0 && capped.find(L": recorded without the effect") < capped.find(L": in use"),
           "six: the bypassed one first: %ls", capped.c_str());
    EXPECT(capped.find(L"\n+4 more") != std::wstring::npos, "six: '+N more' missing: %ls", capped.c_str());
    // Two bypassed microphones with typical long Windows names both fit, shortened alike.
    const std::wstring pair = HoverText({V(L"Microphone (Logitech G Pro X Wireless Gaming Headset)", State::Bypassed),
                                         V(L"Microphone Array (Realtek(R) Audio)", State::Bypassed)});
    EXPECT(pair.size() <= 127 && pair.find(L"Microphone (Logitech") != std::wstring::npos && pair.find(L"Microphone Array (Rea") != std::wstring::npos &&
           pair.find(L" more") == std::wstring::npos, "two long names: %ls", pair.c_str());

    // Emoji names (surrogate pairs) cut at every offset: never half a pair.
    bool allValid = true, allFit = true;
    for (int prefix = 0; prefix < 4; ++prefix)
        for (int count = 30; count < 90; ++count)
        {
            std::wstring name(static_cast<size_t>(prefix), L'x');
            for (int i = 0; i < count; ++i) name += L"\xD83C\xDFA4";
            for (size_t max : {size_t(127), size_t(60), size_t(40), size_t(21)})
            {
                const std::wstring s = HoverText({V(name, State::Bypassed), V(name + L"2", State::EchoTiming)}, max);
                allValid &= ValidUtf16(s);
                allFit &= s.size() <= max;
            }
        }
    EXPECT(allValid, "a surrogate pair was cut");
    EXPECT(allFit, "a hover text was longer than allowed");
    EXPECT(HoverText({V(L"Mic", State::Bypassed)}, 10) == L"WebRTC Aud", "tiny limit");
    EXPECT(std::wstring(StateText(State::Bypassed)) == L"recorded without the effect" && std::wstring(StateText(State::Idle)).empty(), "state texts");
}

static std::vector<MicView> Status(std::initializer_list<std::pair<const wchar_t*, State>> s)
{
    std::vector<MicView> v;
    for (const auto& [guid, state] : s)
    {
        MicView m;
        m.guid = guid;
        m.state = state;
        v.push_back(m);
    }
    return v;
}

static void Expect(const Choice& c, const wchar_t* guid, int tier, const char* what)
{
    EXPECT(c.guid == guid && c.tier == tier, "%s: got '%ls' tier %d, expected '%ls' tier %d", what, c.guid.c_str(), c.tier, guid, tier);
}

static void TestRanking()
{
    std::printf("[11] open order: every tier and tie, both windows\n");
    const std::vector<ListMic> list = {{L"{M0}", true, true}, {L"{M1}", true, true}, {L"{M2}", true, true}, {L"{M3}", true, true}, {L"{M4}", true, true}};
    const Window F = Window::Flyout, S = Window::Settings;
    const auto all = Status({{L"{M1}", State::Working}, {L"{M2}", State::EchoTiming}, {L"{M3}", State::Bypassed}});
    for (Window w : {F, S})
    {
        Expect(OpenOn(w, list, all, L"{M0}", L"", L"{M4}"), L"{M3}", kTierBypassed, "tier 0 beats all");
        Expect(OpenOn(w, list, Status({{L"{M1}", State::Working}, {L"{M2}", State::EchoTiming}}), L"{M0}", L"", L"{M4}"), L"{M2}", kTierEchoTiming, "tier 1");
        Expect(OpenOn(w, list, Status({{L"{M1}", State::Working}}), L"{M0}", L"", L"{M4}"), L"{M1}", kTierWorking, "tier 2 beats the idle default");
        Expect(OpenOn(w, list, {}, L"{M2}", L"", L"{M4}"), L"{M2}", kTierDefault, "tier 3 beats last picked");
        Expect(OpenOn(w, list, {}, L"{X}", L"", L"{M4}"), L"{M4}", kTierLastPicked, "tier 4: default not in the list");
    }
    // Ties within a tier: default device, then communications default, then list order.
    const auto two = Status({{L"{M1}", State::Working}, {L"{M3}", State::Working}});
    Expect(OpenOn(F, list, two, L"", L"", L""), L"{M1}", kTierWorking, "tie: list order");
    Expect(OpenOn(F, list, two, L"", L"{M3}", L""), L"{M3}", kTierWorking, "tie: communications default");
    Expect(OpenOn(F, list, two, L"{M1}", L"{M3}", L""), L"{M1}", kTierWorking, "tie: default before communications default");
    Expect(OpenOn(S, list, two, L"{M3}", L"{M1}", L""), L"{M3}", kTierWorking, "tie: default (settings)");
    Expect(OpenOn(F, list, Status({{L"{M2}", State::Bypassed}, {L"{M4}", State::Bypassed}}), L"", L"{M4}", L""), L"{M4}", kTierBypassed, "tie in tier 0");
    Expect(OpenOn(F, list, Status({{L"{M2}", State::EchoTiming}, {L"{M4}", State::EchoTiming}}), L"{M4}", L"", L""), L"{M4}", kTierEchoTiming, "tie in tier 1");

    // Tier 3 needs the default to use the effect; LastMic is skipped when it no longer uses it or is gone.
    std::vector<ListMic> noFx = list;
    noFx[2].usesEffect = false;
    Expect(OpenOn(F, noFx, {}, L"{M2}", L"", L"{M4}"), L"{M4}", kTierLastPicked, "default without the effect: last picked");
    std::vector<ListMic> lastOff = list;
    lastOff[4].usesEffect = false;
    Expect(OpenOn(F, lastOff, {}, L"", L"", L"{M4}"), L"{M0}", kTierOther, "LastMic no longer uses the effect (flyout)");
    Expect(OpenOn(S, lastOff, {}, L"", L"", L"{M4}"), L"", kTierOther, "LastMic no longer uses the effect (settings)");
    lastOff = list;
    lastOff[4].connected = false;
    Expect(OpenOn(F, lastOff, {}, L"", L"", L"{M4}"), L"{M0}", kTierOther, "LastMic not connected (flyout)");
    Expect(OpenOn(S, lastOff, {}, L"", L"", L"{M4}"), L"", kTierOther, "LastMic not connected (settings)");
    Expect(OpenOn(F, list, {}, L"", L"", L"{GONE}"), L"{M0}", kTierOther, "LastMic not in the list");

    // Tier 5: the flyout takes a usable microphone (communications default first, else list order); the
    // settings window shows "Default (all microphones)".
    std::vector<ListMic> firstOff = list;
    firstOff[0].connected = false;
    Expect(OpenOn(F, firstOff, {}, L"", L"", L""), L"{M1}", kTierOther, "tier 5 flyout: first usable");
    Expect(OpenOn(F, firstOff, {}, L"", L"{M3}", L""), L"{M3}", kTierOther, "tier 5 flyout: communications default");
    Expect(OpenOn(S, firstOff, {}, L"", L"{M3}", L""), L"", kTierOther, "tier 5 settings: Default (all microphones)");
    std::vector<ListMic> none = {{L"{N0}", false, false}, {L"{N1}", true, false}};
    Expect(OpenOn(F, none, {}, L"", L"", L"{N1}"), L"{N0}", kTierUnusable, "nothing usable: flyout takes the first");
    Expect(OpenOn(S, none, {}, L"", L"", L"{N1}"), L"", kTierOther, "nothing usable: settings Default");
    Expect(OpenOn(F, {}, all, L"{M1}", L"", L""), L"", kTierUnusable, "empty list (flyout)");
    Expect(OpenOn(S, {}, all, L"{M1}", L"", L""), L"", kTierOther, "empty list (settings)");

    // A GUID in one list only; GUIDs compare case-insensitively; the watcher's state wins over a stale list.
    Expect(OpenOn(F, list, Status({{L"{X}", State::Bypassed}}), L"{M1}", L"", L""), L"{M1}", kTierDefault, "status-only GUID ignored");
    Expect(OpenOn(F, list, Status({{L"{m3}", State::Working}}), L"{m1}", L"", L""), L"{M3}", kTierWorking, "case-insensitive status");
    Expect(OpenOn(F, list, {}, L"{m2}", L"", L""), L"{M2}", kTierDefault, "case-insensitive default");
    Expect(OpenOn(F, list, {}, L"", L"", L"{m4}"), L"{M4}", kTierLastPicked, "case-insensitive LastMic");
    std::vector<ListMic> stale = list;
    stale[3].connected = false;
    Expect(OpenOn(F, stale, Status({{L"{M3}", State::Working}}), L"{M0}", L"", L""), L"{M3}", kTierWorking, "stale list: the live state wins");
}

static void TestLabels()
{
    std::printf("[12] picker labels\n");
    struct Case { State s; bool connected, custom; const wchar_t* text; Badge badge; } const cases[] = {
        {State::Idle, true, false, L"", Badge::None},
        {State::Idle, false, false, L"not connected", Badge::NotConnected},
        {State::Working, true, false, L"in use", Badge::InUse},
        {State::EchoTiming, true, false, L"echo timing", Badge::EchoTiming},
        {State::Bypassed, true, false, L"recorded without the effect", Badge::Bypassed},
        {State::Idle, true, true, L"custom", Badge::None},
        {State::Idle, false, true, L"custom \x00B7 not connected", Badge::NotConnected},
        {State::Working, true, true, L"custom \x00B7 in use", Badge::InUse},
        {State::Bypassed, true, true, L"custom \x00B7 recorded without the effect", Badge::Bypassed},
    };
    for (const Case& c : cases)
    {
        const PickerLabel l = Label(c.s, c.connected, c.custom);
        EXPECT(l.text == c.text && l.badge == c.badge, "label for %s: '%ls'", Name(c.s), l.text.c_str());
    }
    const auto st = Status({{L"{AB}", State::EchoTiming}});
    EXPECT(StateOf(st, L"{ab}") == State::EchoTiming && StateOf(st, L"{CD}") == State::Idle && StateOf(st, L"") == State::Idle, "StateOf");
}

static void TestIconAlpha()
{
    std::printf("[13] tray icon pixels: straight alpha for Windows, the dot drawn over whole bars\n");
    uint32_t px[4] = {glyph::Premul(0xFFFFFF, 0.5f), glyph::Premul(0x0078D4, 1.0f), 0u, glyph::Premul(0x202020, 0.25f)};
    glyph::ToStraightAlpha(px, 4);
    EXPECT((px[0] >> 24) == 128 && (px[0] & 0xFFFFFF) == 0xFFFFFF, "50 %% white keeps full white (0x%08X)", px[0]);
    EXPECT(px[1] == 0xFF0078D4, "opaque pixel unchanged (0x%08X)", px[1]);
    EXPECT(px[2] == 0, "transparent stays 0");
    EXPECT((px[3] >> 24) == 64 && std::abs(static_cast<int>(px[3] & 0xFF) - 0x20) <= 2, "25 %% dark grey keeps its colour (0x%08X)", px[3]);
    for (int size : {16, 20, 24, 32, 48})
    {
        std::vector<uint32_t> icon(static_cast<size_t>(size) * size);
        glyph::Render(size, icon.data(), 0xFFFFFF);
        glyph::StatusDot(size, icon.data(), 0xE84855, 0xFFFFFF);
        const glyph::Dot d = glyph::DotAt(size);
        const uint32_t centre = icon[static_cast<size_t>(d.cy) * size + static_cast<size_t>(d.cx)];
        EXPECT((centre & 0xFFFFFF) == 0xE84855 && (centre >> 24) == 255, "%d px: red dot centre (0x%08X)", size, centre);
        int gapPixels = 0, gapInked = 0, barInk = 0;   // the gap between the dot's ring and the bars stays (nearly) empty
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
            {
                const float dist = std::hypot(x + 0.5f - d.cx, y + 0.5f - d.cy);
                const uint32_t a = icon[static_cast<size_t>(y) * size + x] >> 24;
                if (std::abs(dist - (d.outer + d.cut) / 2.0f) <= 0.25f)
                {
                    ++gapPixels;
                    gapInked += a > 70;
                }
                else if (dist > d.cut + 0.5f && a == 255)
                    ++barInk;
            }
        EXPECT(gapPixels > 0 && gapInked == 0, "%d px: the gap around the dot is clear (%d of %d inked)", size, gapInked, gapPixels);
        EXPECT(barInk > 0, "%d px: bars drawn", size);
    }
}

int main()
{
    TestWcag();
    TestGuardKnownPalettes();
    TestGuardGreys();
    TestGuardInvariants();
    TestEchoAlert();
    TestStateTable();
    TestUnknown();
    TestBlink();
    TestTwoMics();
    TestHoverText();
    TestRanking();
    TestLabels();
    TestIconAlpha();
    if (g_failures == 0)
        std::printf("AppTests: %d checks, ALL PASSED\n", g_checks);
    else
        std::printf("AppTests: %d checks, %d FAILURE(S)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
