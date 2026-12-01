// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
// Accent colours that stay readable (spec F5). Windows gives an accent palette (the accent and three lighter
// and three darker shades); the switch and the links use the shade Windows' own controls use (WinUI), checked
// against the surfaces they sit on with WCAG contrast. Pure: nothing here reads Windows; the caller passes the
// palette (UISettings, or the default blue when that fails) and the surface colours.
#include <windows.h>

namespace theme
{
    // WCAG 2.x relative luminance (0 black .. 1 white) and contrast ratio (1 .. 21).
    double Luminance(COLORREF c);
    double Contrast(COLORREF a, COLORREF b);

    // Windows' accent palette (UISettings::GetColorValue: Accent, AccentLight1..3, AccentDark1..3).
    struct AccentPalette
    {
        COLORREF accent, light1, light2, light3, dark1, dark2, dark3;
    };
    // Windows 11 default blue (#0078D4) with the shades Windows makes for it. The guard's last resort, and what
    // the app uses when the palette cannot be read.
    inline constexpr AccentPalette kDefaultBlue{RGB(0x00, 0x78, 0xD4), RGB(0x00, 0x91, 0xF8), RGB(0x4C, 0xC2, 0xFF), RGB(0x99, 0xEB, 0xFF),
                                                RGB(0x00, 0x67, 0xC0), RGB(0x00, 0x3E, 0x92), RGB(0x00, 0x1A, 0x68)};

    // The surfaces an accent is drawn on: window background, card, and the control track (segmented choice,
    // list rows).
    struct Surfaces
    {
        COLORREF bg, card, control;
    };
    // The values ui::CurrentTheme() checks against for that mode (bg, card, controlHover).
    Surfaces DefaultSurfaces(bool dark);

    inline constexpr double kSwitchContrast = 3.0;   // WCAG 1.4.11, non-text (switch fill, selected segment, list pill)
    inline constexpr double kLinkContrast = 4.5;     // WCAG 1.4.3, text (links)

    // Switch "on" fill / selected segment / list pill, >= 3:1 against bg, card and control:
    // dark mode AccentLight2, else AccentLight3, else the default blue's Light2;
    // light mode AccentDark1, else AccentDark2, else the default blue's Dark1.
    // Grey accents go through the same steps (owner decision 1: a readable grey, like Windows' own switches).
    COLORREF SwitchAccent(const AccentPalette& p, bool dark, const Surfaces& s);
    // Link text, >= 4.5:1 against bg and card (links are drawn on those, never on a control):
    // dark mode AccentLight3, else the default blue's Light3 (there is no lighter shade);
    // light mode AccentDark2, else AccentDark3, else the default blue's Dark2.
    COLORREF LinkAccent(const AccentPalette& p, bool dark, const Surfaces& s);
    // Knob and text on an accent fill: black or white, whichever contrasts more (always >= 4.58:1).
    COLORREF OnAccent(COLORREF accent);

    // Fixed status colours (spec F2, F4): not the accent, so a red or green accent cannot look like an alert.
    inline constexpr COLORREF kStatusBlue = RGB(0x00, 0x78, 0xD4);       // working (tray dot, picker dot)
    inline constexpr COLORREF kStatusBlueLight = RGB(0x4C, 0xC2, 0xFF);  // the picker dot on a selected/hovered row, dark mode
    inline constexpr COLORREF kStatusRed = RGB(0xE8, 0x48, 0x55);        // bypassed, echo timing
}
