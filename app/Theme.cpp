// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#include "Theme.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace theme
{
    namespace
    {
        double Channel(BYTE v)  // sRGB -> linear
        {
            const double c = v / 255.0;
            return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
        }

        bool Reaches(COLORREF c, std::initializer_list<COLORREF> surfaces, double ratio)
        {
            for (COLORREF s : surfaces)
                if (Contrast(c, s) < ratio) return false;
            return true;
        }

        // Windows' shade, then Windows' next shade the same way, then the default blue's shade.
        COLORREF Guard(std::initializer_list<COLORREF> tries, COLORREF fallback, std::initializer_list<COLORREF> surfaces, double ratio)
        {
            for (COLORREF c : tries)
                if (Reaches(c, surfaces, ratio)) return c;
            return fallback;
        }
    }

    double Luminance(COLORREF c)
    {
        return 0.2126 * Channel(GetRValue(c)) + 0.7152 * Channel(GetGValue(c)) + 0.0722 * Channel(GetBValue(c));
    }

    double Contrast(COLORREF a, COLORREF b)
    {
        const double la = Luminance(a), lb = Luminance(b);
        return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
    }

    Surfaces DefaultSurfaces(bool dark)
    {
        // `control` is the hovered control colour (ui::Theme::controlHover): the list pill also sits on a hovered
        // row, and that is the surface closer to the accent in both modes, so the app checks against it.
        return dark ? Surfaces{RGB(32, 32, 32), RGB(43, 43, 43), RGB(64, 64, 64)} : Surfaces{RGB(243, 243, 243), RGB(255, 255, 255), RGB(232, 232, 232)};
    }

    COLORREF SwitchAccent(const AccentPalette& p, bool dark, const Surfaces& s)
    {
        if (dark) return Guard({p.light2, p.light3}, kDefaultBlue.light2, {s.bg, s.card, s.control}, kSwitchContrast);
        return Guard({p.dark1, p.dark2}, kDefaultBlue.dark1, {s.bg, s.card, s.control}, kSwitchContrast);
    }

    COLORREF LinkAccent(const AccentPalette& p, bool dark, const Surfaces& s)
    {
        if (dark) return Guard({p.light3}, kDefaultBlue.light3, {s.bg, s.card}, kLinkContrast);
        return Guard({p.dark2, p.dark3}, kDefaultBlue.dark2, {s.bg, s.card}, kLinkContrast);
    }

    COLORREF OnAccent(COLORREF accent)
    {
        const COLORREF black = RGB(0, 0, 0), white = RGB(255, 255, 255);
        return Contrast(accent, black) >= Contrast(accent, white) ? black : white;
    }
}
