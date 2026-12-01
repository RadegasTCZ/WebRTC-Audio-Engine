// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 RadegasTCZ
#pragma once
// The app's glyph: rounded "level" bars like a voice waveform. Pure pixel math (no Windows calls), so
// the tray (drawn at runtime) and the build-time icon generator (tools/MakeIcon.cpp) share one drawing.
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace glyph
{
    // Premultiplied BGRA (0xAARRGGBB as a little-endian uint32).
    inline uint32_t Premul(uint32_t rgb, float alpha)
    {
        const uint32_t a = static_cast<uint32_t>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
        const uint32_t r = ((rgb >> 16) & 0xFF) * a / 255, g = ((rgb >> 8) & 0xFF) * a / 255, b = (rgb & 0xFF) * a / 255;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    // "src over dst", both premultiplied.
    inline uint32_t Over(uint32_t src, uint32_t dst)
    {
        const uint32_t ia = 255 - (src >> 24);
        auto ch = [&](int shift) { return (((src >> shift) & 0xFF) + ((dst >> shift) & 0xFF) * ia / 255) << shift; };
        return ch(24) | ch(16) | ch(8) | ch(0);
    }

    // Tray status dot (2026-12-01), like OBS: bottom-right, drawn over the whole bars (owner preferred it to bars
    // ending above the dot). `cut` is the dot plus its ring plus a clear gap of about 1 px around it.
    struct Dot
    {
        float cx, cy, outer, inner, cut;
    };
    inline Dot DotAt(int size)
    {
        const float s = static_cast<float>(size);
        const float unit = std::max(1.0f, s / 16.0f);   // 1 px at 16 px (100 %), 1.5 px at 24 px (150 %)
        const float outer = s * 0.25f;                  // ring's outer radius (4 px at 16 px)
        const float c = s - outer - 0.25f;              // close to the corner
        return {c, c, outer, outer - unit, outer + unit};
    }

    // Draws the bars in `ink` (0xRRGGBB). tile != 0: on a rounded square of that color (0xRRGGBB), for the
    // app icon (taskbar, Explorer, Start menu), which must read on light and dark backgrounds alike.
    // Small tiled sizes get three wider bars so they stay crisp.
    inline void Render(int size, uint32_t* px, uint32_t ink, uint32_t tile = 0)
    {
        std::fill(px, px + size * size, 0u);
        const float s = static_cast<float>(size);
        const bool narrow = tile && size <= 24;  // inside a small tile five bars would be under 2 px wide
        const int bars = narrow ? 3 : 5;
        const float five[5] = {0.38f, 0.72f, 1.0f, 0.62f, 0.32f}, three[3] = {0.55f, 1.0f, 0.7f};
        const float* heights = narrow ? three : five;
        const float area = tile ? s * 0.64f : s;  // the bars sit inside the tile's padding
        const float barW = narrow ? area / 5.0f : area / 8.0f, gap = narrow ? area / 10.0f : area / 16.0f;
        const float total = bars * barW + (bars - 1) * gap, x0 = (s - total) / 2.0f;
        const float tileR = s * 0.22f;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
            {
                const float cx = x + 0.5f, cy = y + 0.5f;
                uint32_t out = 0;
                if (tile)
                {
                    // Rounded square: distance to the inner rectangle, minus the corner radius.
                    const float qx = std::max(std::abs(cx - s / 2) - (s / 2 - tileR), 0.0f);
                    const float qy = std::max(std::abs(cy - s / 2) - (s / 2 - tileR), 0.0f);
                    const float d = std::hypot(qx, qy) - tileR;
                    out = Premul(tile, 0.5f - d);
                }
                for (int b = 0; b < bars; ++b)
                {
                    const float h = heights[b] * area * 0.85f, top = (s - h) / 2.0f;
                    const float mid = x0 + b * (barW + gap) + barW / 2;
                    const float bottom = top + h;
                    const float my = std::clamp(cy, top + barW / 2, bottom - barW / 2);
                    const float d = std::hypot(cx - mid, cy - my) - barW / 2;  // rounded bar
                    if (d < 0.5f)
                        out = Over(Premul(ink, 0.5f - d), out);
                }
                px[y * size + x] = out;
            }
    }

    inline constexpr uint32_t kTileColor = 0x2F6FED;  // app icon tile (blue); the bars are white

    // Windows icons take straight alpha, not premultiplied: convert before CreateIconIndirect, or every soft
    // edge is multiplied by its alpha twice (half-bright edges, a dimmer ring; full review 2026-12-01).
    inline void ToStraightAlpha(uint32_t* px, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            const uint32_t p = px[i], a = p >> 24;
            if (a == 255)
                continue;
            uint32_t o = a << 24;
            for (int shift = 0; shift < 24 && a; shift += 8)
                o |= std::min<uint32_t>(255, (((p >> shift) & 0xFF) * 255 + a / 2) / a) << shift;
            px[i] = o;
        }
    }

    // The status dot over bars drawn with Render: clears a gap of about 1 px around it (so it does not merge into
    // the bars), then a ring in the bars' colour (`ring`, so the dot stays visible on an accent-coloured taskbar,
    // where blue and red alone fall to 1.2-2.6:1), then the dot.
    inline void StatusDot(int size, uint32_t* px, uint32_t dot, uint32_t ring)
    {
        const Dot g = DotAt(size);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x)
            {
                const float d = std::hypot(x + 0.5f - g.cx, y + 0.5f - g.cy);
                const float keep = std::clamp(d - g.cut + 0.5f, 0.0f, 1.0f);   // the gap, with a soft edge
                if (keep >= 1.0f)
                    continue;
                uint32_t p = 0;
                for (int shift = 0; shift < 32; shift += 8)
                    p |= static_cast<uint32_t>(((px[y * size + x] >> shift) & 0xFF) * keep + 0.5f) << shift;
                if (d >= g.outer + 0.5f)
                {
                    px[y * size + x] = p;
                    continue;
                }
                p = Over(Premul(ring, g.outer + 0.5f - d), p);
                if (d < g.inner + 0.5f)
                    p = Over(Premul(dot, g.inner + 0.5f - d), p);
                px[y * size + x] = p;
            }
    }
}
