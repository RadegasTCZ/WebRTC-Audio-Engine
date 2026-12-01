// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
// Offline tests for the settings app's pure logic: the accent contrast guard (app/Theme).
// No window, no audio, no registry.
#include "../app/Theme.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <random>
#include <string>
#include <vector>

static int g_failures = 0, g_checks = 0;
#define EXPECT(cond, ...) do { ++g_checks; if (!(cond)) { std::printf("  FAIL: " __VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)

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
    EXPECT(dark.bg == Hex(0x202020) && dark.card == Hex(0x2B2B2B) && dark.control == Hex(0x383838), "dark surfaces");
    EXPECT(light.bg == Hex(0xF3F3F3) && light.card == Hex(0xFFFFFF) && light.control == Hex(0xF0F0F0), "light surfaces");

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

int main()
{
    TestWcag();
    TestGuardKnownPalettes();
    TestGuardGreys();
    TestGuardInvariants();
    if (g_failures == 0)
        std::printf("AppTests: %d checks, ALL PASSED\n", g_checks);
    else
        std::printf("AppTests: %d checks, %d FAILURE(S)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
