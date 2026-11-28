/**
 * @file luminousprintframes.cpp
 * @brief The print frames a render can be laid in, and the composite that
 * lays them round the finished picture.
 *
 * $LicenseInfo:firstyear=2026&license=fsviewerlgpl$
 * Luminous Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on the Phoenix Firestorm Viewer, Copyright (C) 2026,
 * The Phoenix Firestorm Project, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * http://www.firestormviewer.org
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "luminousprintframes.h"

#include "luminousinstaprint.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <system_error>
#include <thread>
#include <vector>

namespace
{
    using namespace LuminousPrintFrames;
    using LuminousInstaPrint::TextStyle;

    // ---- shared by the frames ------------------------------------------------------------------------------------

    // A lattice point's value, 0 to 1: a hash, the same on every Mac.
    F32 latticeValue(S32 x, S32 y)
    {
        U32 h = (U32)x * 0x8da6b343u + (U32)y * 0xd8163841u + 0x9e3779b9u;
        h ^= h >> 15;
        h *= 0x2c1b3c6du;
        h ^= h >> 12;
        h *= 0x297a2d39u;
        h ^= h >> 15;
        return (F32)(h & 0xffffffu) / (F32)0xffffffu;
    }

    // Smooth noise between the lattice's points, -1 to 1.
    F32 valueNoise(F32 u, F32 v)
    {
        const F32 fu = floorf(u);
        const F32 fv = floorf(v);
        const S32 x = (S32)fu;
        const S32 y = (S32)fv;
        F32 tx = u - fu;
        F32 ty = v - fv;
        tx = tx * tx * (3.f - 2.f * tx);
        ty = ty * ty * (3.f - 2.f * ty);
        const F32 below = latticeValue(x, y) + (latticeValue(x + 1, y) - latticeValue(x, y)) * tx;
        const F32 above = latticeValue(x, y + 1) + (latticeValue(x + 1, y + 1) - latticeValue(x, y + 1)) * tx;
        return (below + (above - below) * ty) * 2.f - 1.f;
    }

    // The same, 0 to 1.
    F32 noise01(F32 u, F32 v)
    {
        return 0.5f + 0.5f * valueNoise(u, v);
    }

    F32 srgbToLinear(F32 v)
    {
        return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
    }

    F32 linearToSrgb(F32 v)
    {
        return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.f / 2.4f) - 0.055f;
    }

    // A paper's surface height at (x, y), in pixels of the whole: short fibres lying three ways, each long and thin
    // and seen only in patches (so they do not weave), over a fine grain. About -1 to 1.
    F32 paperHeight(F32 x, F32 y, F32 fibre, F32 grain)
    {
        static const F32 WAYS[3][2] = { { 0.940f, 0.342f }, { 0.259f, -0.966f }, { -0.766f, -0.643f } };
        F32 h = 0.f;
        for (S32 i = 0; i < 3; ++i)
        {
            const F32 u = (WAYS[i][0] * x + WAYS[i][1] * y) / fibre;
            const F32 v = (-WAYS[i][1] * x + WAYS[i][0] * y) / fibre * 4.f;
            const F32 patch = 0.5f + 0.5f * valueNoise(x / (fibre * 3.f) + 13.f * (F32)i, y / (fibre * 3.f) + 5.f * (F32)i);
            h += 0.22f * patch * valueNoise(u + 11.3f * (F32)i, v + 31.7f);
        }
        return h + 0.45f * valueNoise(x / grain, y / grain + 7.1f);
    }

    // A paper's or card's surface lit from the top left, and its unevenness of tone: what its colour is multiplied
    // by at the pixel centred on (fx, fy). Sizes in pixels.
    struct Surface
    {
        F32 fibre = 2.f;   // a fibre's length
        F32 grain = 1.f;
        F32 mottle = 8.f;  // the unevenness's cells
        F32 relief = 0.f;  // how much lighter or darker its slopes make it
        F32 tone = 0.f;    // how uneven its tone

        F32 shade(F32 fx, F32 fy) const
        {
            F32 s = 1.f + relief * (paperHeight(fx - 1.f, fy - 1.f, fibre, grain) - paperHeight(fx + 1.f, fy + 1.f, fibre, grain));
            return s * (1.f + tone * valueNoise(fx / mottle + 3.1f, fy / mottle + 9.7f));
        }
    };

    // A surface whose sizes are parts of a length (the picture's long side), never finer than a pixel or so.
    Surface surfaceFor(F32 length, F32 fibre_cells, F32 grain_cells, F32 mottle_cells, F32 relief, F32 tone)
    {
        Surface s;
        s.fibre = llmax(1.5f, length / fibre_cells);
        s.grain = llmax(1.f, length / grain_cells);
        s.mottle = llmax(8.f, length / mottle_cells);
        s.relief = relief;
        s.tone = tone;
        return s;
    }

    // The signed distance from (fx, fy) to a rectangle x0..x1, y0..y1 with its corners rounded by r: below 0 inside.
    // nx, ny, when asked: the way out of it from its nearest edge.
    F32 roundedDistance(F32 fx, F32 fy, F32 x0, F32 y0, F32 x1, F32 y1, F32 r, F32* nx = nullptr, F32* ny = nullptr)
    {
        r = llclamp(r, 0.f, 0.5f * llmin(x1 - x0, y1 - y0));
        const F32 dx = fx - 0.5f * (x0 + x1);
        const F32 dy = fy - 0.5f * (y0 + y1);
        const F32 qx = fabsf(dx) - (0.5f * (x1 - x0) - r);
        const F32 qy = fabsf(dy) - (0.5f * (y1 - y0) - r);
        F32 d;
        F32 ux;
        F32 uy;
        if (qx > 0.f && qy > 0.f)
        {
            const F32 len = sqrtf(qx * qx + qy * qy);
            d = len - r;
            ux = qx / len;
            uy = qy / len;
        }
        else if (qx > qy)
        {
            d = qx - r;
            ux = 1.f;
            uy = 0.f;
        }
        else
        {
            d = qy - r;
            ux = 0.f;
            uy = 1.f;
        }
        if (nx)
        {
            *nx = dx < 0.f ? -ux : ux;
        }
        if (ny)
        {
            *ny = dy < 0.f ? -uy : uy;
        }
        return d;
    }

    // How much of a pixel lies inside an edge at signed distance d from its centre (below 0 inside), 0 to 1.
    F32 inside(F32 d)
    {
        return llclamp(0.5f - d, 0.f, 1.f);
    }

    // 0 below e0, 1 above e1, smooth between.
    F32 smooth(F32 e0, F32 e1, F32 v)
    {
        const F32 t = llclamp((v - e0) / (e1 - e0), 0.f, 1.f);
        return t * t * (3.f - 2.f * t);
    }

    // Small round spots scattered over a surface, as foxing on old card or flecks in paper: how much of the pixel
    // centred on (fx, fy) one covers, 0 to 1. One spot at most in each cell of the size given (a chance of one),
    // somewhere in it, its radius between r0 and r1, its edge soft by a pixel; seed tells sets of spots apart.
    F32 spots(F32 fx, F32 fy, F32 cell, F32 r0, F32 r1, F32 chance, S32 seed)
    {
        const S32 cx = (S32)floorf(fx / cell);
        const S32 cy = (S32)floorf(fy / cell);
        F32 most = 0.f;
        for (S32 j = cy - 1; j <= cy + 1; ++j)
        {
            for (S32 i = cx - 1; i <= cx + 1; ++i)
            {
                if (latticeValue(i * 3 + seed, j * 5 - seed) > chance)
                {
                    continue;
                }
                const F32 px = ((F32)i + latticeValue(i + 101 * seed, j + 7)) * cell;
                const F32 py = ((F32)j + latticeValue(i - 13, j + 59 * seed)) * cell;
                const F32 r = r0 + (r1 - r0) * latticeValue(i + 31, j - 17 * seed);
                const F32 d = sqrtf((fx - px) * (fx - px) + (fy - py) * (fy - py));
                most = llmax(most, inside(d - r));
            }
        }
        return most;
    }


    // A face's light from the top left: the way it faces (in the picture's plane, y down) against the way to the
    // light; -1 away from it to 1 toward it.
    F32 facing(F32 nx, F32 ny)
    {
        return -0.7071f * nx - 0.7071f * ny;
    }

    // A shade a little darker toward an edge: amount at the edge, gone reach in.
    F32 edgeShade(F32 to_edge, F32 reach, F32 amount)
    {
        const F32 t = 1.f - llclamp(to_edge / llmax(reach, 1.f), 0.f, 1.f);
        return 1.f - amount * t * t;
    }

    // A thin shadow thrown onto the picture below its top edge and beside its left one by what lies above it, w
    // pixels wide: what the light at (x, y) of the picture (from its top left) is multiplied by.
    F32 edgeShadow(U32 x, U32 y, U32 w, F32 strength)
    {
        const F32 width = (F32)llmax(w, 1U);
        const F32 l = x < w ? 1.f - ((F32)x + 0.5f) / width : 0.f;
        const F32 t = y < w ? 1.f - ((F32)y + 0.5f) / width : 0.f;
        return (1.f - strength * l * l) * (1.f - strength * t * t);
    }

    void mixInto(F32* rgb, const F32* with, F32 amount)
    {
        for (S32 c = 0; c < 3; ++c)
        {
            rgb[c] = rgb[c] * (1.f - amount) + with[c] * amount;
        }
    }

    // Past a shape's edge a pixel is white (and clear in a PNG).
    const F32 FILL[3] = { 1.f, 1.f, 1.f };

    // A line of text's coverage, in a box of the whole (top left x, y; w x h), top row first.
    struct Mask
    {
        S32 x = 0;
        S32 y = 0;
        U32 w = 0;
        U32 h = 0;
        std::vector<U8> a;

        F32 at(U32 px, U32 py) const
        {
            const S32 u = (S32)px - x;
            const S32 v = (S32)py - y;
            if (a.empty() || u < 0 || v < 0 || u >= (S32)w || v >= (S32)h)
            {
                return 0.f;
            }
            return (F32)a[(size_t)v * w + u] / 255.f;
        }
    };

    // A line of text drawn into a box at (x, y), w x h; empty when there is nothing to draw. drawn: how wide the
    // line came out, in pixels.
    Mask textMask(const std::string& text, const TextStyle& style, S32 x, S32 y, U32 w, U32 h, F32* drawn = nullptr)
    {
        Mask m;
        m.x = x;
        m.y = y;
        m.w = w;
        m.h = h;
        double width = 0.0;
        if (w == 0 || h == 0 || !LuminousInstaPrint::drawText(text, style, w, h, m.a, &width))
        {
            m.a.clear();
        }
        if (drawn)
        {
            *drawn = m.a.empty() ? 0.f : (F32)width;
        }
        return m;
    }

    // A mask drawn on a frame lying down made the frame's standing up: turned a quarter clockwise, in a whole s
    // pixels wide (the lying frame's height).
    Mask turned(const Mask& m, U32 s)
    {
        Mask t;
        t.x = (S32)s - (m.y + (S32)m.h);
        t.y = m.x;
        t.w = m.h;
        t.h = m.w;
        if (m.a.empty())
        {
            return t;
        }
        t.a.assign(m.a.size(), 0);
        for (U32 v = 0; v < m.h; ++v)
        {
            for (U32 u = 0; u < m.w; ++u)
            {
                t.a[(size_t)u * t.w + (m.h - 1 - v)] = m.a[(size_t)v * m.w + u];
            }
        }
        return t;
    }

    // A mask made soft, as a line exposed onto film is: a little of it spread r pixels round it.
    void soften(Mask& m, U32 r)
    {
        if (m.a.empty() || r == 0)
        {
            return;
        }
        std::vector<F32> a(m.a.begin(), m.a.end());
        std::vector<F32> b(a.size(), 0.f);
        const S32 w = (S32)m.w;
        const S32 h = (S32)m.h;
        const S32 k = (S32)r;
        const F32 n = 1.f / (F32)(2 * k + 1);
        for (S32 pass = 0; pass < 2; ++pass) // across, then down: a box blur both ways
        {
            for (S32 y = 0; y < h; ++y)
            {
                for (S32 x = 0; x < w; ++x)
                {
                    F32 sum = 0.f;
                    for (S32 i = -k; i <= k; ++i)
                    {
                        const S32 xx = pass == 0 ? llclamp(x + i, 0, w - 1) : x;
                        const S32 yy = pass == 0 ? y : llclamp(y + i, 0, h - 1);
                        sum += (pass == 0 ? a : b)[(size_t)yy * w + xx];
                    }
                    (pass == 0 ? b : a)[(size_t)y * w + x] = sum * n;
                }
            }
        }
        for (size_t i = 0; i < m.a.size(); ++i)
        {
            m.a[i] = (U8)llclamp(ll_round(0.55f * (F32)m.a[i] + 0.65f * a[i]), 0, 255);
        }
    }

    // A frame's whole, as it may lie or stand: a pixel's centre (fx, fy) in the whole, as (a, c) in the frame lying
    // down -- a along it, c across it from its top edge. Standing, the lying frame is turned a quarter clockwise
    // (its top edge to the right), s the whole's width.
    struct Turn
    {
        bool on = false;
        F32 s = 0.f;

        void lying(F32 fx, F32 fy, F32& a, F32& c) const
        {
            if (on)
            {
                a = fy;
                c = s - fx;
            }
            else
            {
                a = fx;
                c = fy;
            }
        }
    };

    // The middle of a picture in a frame's shape (lying aspect, or standing where the picture stands); a picture
    // within 1 % of it is taken as it is.
    void cropTo(Layout& l, U32 w, U32 h, F32 aspect)
    {
        const F32 shape = h > w ? 1.f / aspect : aspect;
        const F32 own = (F32)w / (F32)llmax(h, 1U);
        l.pic_w = w;
        l.pic_h = h;
        if (fabsf(own / shape - 1.f) <= 0.01f)
        {
            return;
        }
        if (own > shape)
        {
            l.pic_w = llclamp((U32)ll_round((F32)h * shape), 1U, w);
            l.crop_x = (w - l.pic_w) / 2;
        }
        else
        {
            l.pic_h = llclamp((U32)ll_round((F32)w / shape), 1U, h);
            l.crop_y = (h - l.pic_h) / 2;
        }
    }

    // A layout with its first picture's place, where it names none: the picture at (x, y); and each place's size,
    // where it gives none: all of the picture shown. A part never reaches past the picture shown.
    Layout placed(Layout l)
    {
        if (l.places.empty())
        {
            Place p;
            p.x = l.x;
            p.y = l.y;
            l.places.push_back(p);
        }
        for (Place& p : l.places)
        {
            p.from_x = llmin(p.from_x, l.pic_w > 0 ? l.pic_w - 1 : 0);
            p.from_y = llmin(p.from_y, l.pic_h > 0 ? l.pic_h - 1 : 0);
            p.w = p.w == 0 ? l.pic_w - p.from_x : llmin(p.w, l.pic_w - p.from_x);
            p.h = p.h == 0 ? l.pic_h - p.from_y : llmin(p.h, l.pic_h - p.from_y);
        }
        return l;
    }

    // The most pictures that lie side by side on one row of the whole.
    constexpr U32 MOST_ON_ROW = 8;

    // The places of the pictures that cover row y of the whole, by x, into at; how many.
    U32 flatOnRow(const Layout& l, U32 y, U32* at)
    {
        U32 n = 0;
        for (U32 i = 0; i < (U32)l.places.size() && n < MOST_ON_ROW; ++i)
        {
            const Place& p = l.places[i];
            if (y >= p.y && y < p.y + p.h)
            {
                U32 k = n++;
                for (; k > 0 && l.places[at[k - 1]].x > p.x; --k)
                {
                    at[k] = at[k - 1];
                }
                at[k] = i;
            }
        }
        return n;
    }

    // Each pixel of row y of a layout's whole that is not a picture's, from 0 to width: at(x) for each.
    template <typename At>
    void besidePictures(const Layout& l, U32 y, At&& at)
    {
        U32 flat[MOST_ON_ROW];
        const U32 n = flatOnRow(l, y, flat);
        U32 next = 0; // the next picture along the row
        for (U32 x = 0; x < l.width; ++x)
        {
            if (next < n && x == l.places[flat[next]].x)
            {
                x = l.places[flat[next]].x + l.places[flat[next]].w - 1;
                ++next;
                continue;
            }
            at(x);
        }
    }

    // A frame's own painting: every pixel of the whole that is not a picture's, through colour(x, y, rgb).
    class FramePainter : public Painter
    {
    public:
        using Painter::Painter;

        void paintRow(U32 y, F32* rgb) const override
        {
            besidePictures(mLayout, y, [&](U32 x) { colour(x, y, rgb + (size_t)x * 3); });
        }

    protected:
        virtual void colour(U32 x, U32 y, F32* rgb) const = 0;
    };

    // ---- Insta print ---------------------------------------------------------------------------------------------
    namespace insta
    {
        // The square picture laid on an instant print's paper, and the user's line of text written on the strip
        // below it. Paper of a few years: a warm cream, a little yellower toward the print's edges (the last
        // EDGE_REACH of the picture's side).
        const F32 PAPER[3] = { 0.936f, 0.922f, 0.884f };
        const F32 PAPER_EDGE[3] = { 0.918f, 0.896f, 0.842f };
        constexpr F32 EDGE_REACH = 0.035f;
        // A touch of shade toward the print's edges, as a sheet lying on a surface has: AO darker at the very edge,
        // gone AO_REACH of the picture's side in.
        constexpr F32 AO = 0.03f;
        constexpr F32 AO_REACH = 0.05f;
        const F32 INK[3] = { 0.16f, 0.17f, 0.27f };
        constexpr F32 INK_OPACITY = 0.92f;
        // The paper's surface: fibres lying three ways and a fine grain, as a height lit from the top left, and a
        // soft unevenness of tone. Sizes in parts of the picture's side, so it looks the same at any size, but never
        // finer than a pixel or so.
        constexpr F32 FIBRE_CELLS = 380.f; // a fibre's length: the side over this
        constexpr F32 GRAIN_CELLS = 1400.f;
        constexpr F32 MOTTLE_CELLS = 9.f;
        constexpr F32 RELIEF = 0.03f; // how much lighter or darker the surface's slopes make it
        constexpr F32 MOTTLE = 0.012f;
        // The paper is thicker than the picture: its window has a narrow, sharp bevel, dark where it faces away from
        // the light (top, left) and light where it faces it (bottom, right), and it throws a thin shadow onto the
        // picture below its top edge and beside its left one.
        constexpr F32 BEVEL_SIDE = 0.0016f; // the bevel's width, of the picture's side
        constexpr F32 BEVEL_TOP = 0.80f;
        constexpr F32 BEVEL_LEFT = 0.86f;
        constexpr F32 BEVEL_BOTTOM = 1.05f;
        constexpr F32 BEVEL_RIGHT = 1.025f;
        constexpr F32 SHADOW_SIDE = 0.0045f; // the shadow's reach onto the picture, of its side
        constexpr F32 SHADOW = 0.32f;        // how much of the light it takes at the edge
        // The print's outer corners rounded, their radius this much of the picture's side; past the curve a PNG is
        // clear and every other format white.
        constexpr F32 CORNER = 0.022f;
        const F32 CORNER_FILL[3] = { 1.f, 1.f, 1.f };

        Layout layoutFor(U32 w, U32 h)
        {
            const LuminousInstaPrint::Measure m = LuminousInstaPrint::measure(llmin(w, h));
            Layout l;
            l.width = m.width;
            l.height = m.height;
            l.x = m.border;
            l.y = m.top;
            l.pic_w = m.side;
            l.pic_h = m.side;
            l.crop_x = (w - m.side) / 2; // not square: the middle square
            l.crop_y = (h - m.side) / 2;
            l.text_bytes = (U64)m.width * m.bottom;
            l.shaped = true;
            return l;
        }

        // How much of pixel (x, y) of a width x height print lies inside its rounded corners, 0 to 1 (the same with
        // rows counted from the top or the bottom).
        F32 cornerCover(F32 r, U32 width, U32 height, U32 x, U32 y)
        {
            const F32 fx = (F32)x + 0.5f;
            const F32 fy = (F32)y + 0.5f;
            const F32 w = (F32)width;
            const F32 h = (F32)height;
            const F32 cx = fx < r ? r : (fx > w - r ? w - r : fx);
            const F32 cy = fy < r ? r : (fy > h - r ? h - r : fy);
            if (cx == fx || cy == fy)
            {
                return 1.f; // not in a corner's square
            }
            const F32 d = sqrtf((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy));
            return llclamp(r - d + 0.5f, 0.f, 1.f);
        }

        class Painter : public LuminousPrintFrames::Painter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text, const std::string& font)
            :   LuminousPrintFrames::Painter(layoutFor(w, h)),
                m(LuminousInstaPrint::measure(llmin(w, h)))
            {
                const U32 side = m.side;
                bevel = llmax(2U, (U32)ll_round((F32)side * BEVEL_SIDE));
                shadow = llmax(3U, (U32)ll_round((F32)side * SHADOW_SIDE));
                corner = llmax(2.f, (F32)side * CORNER);
                LuminousInstaPrint::drawLine(text, font, m.width, m.bottom, ink);
            }

            // Row y of the print, counted from the top: the paper's colour and surface, the window's bevel and the
            // ink, in sRGB 0 to 1. The picture's own pixels are not visited.
            void paintRow(U32 y, F32* out) const override
            {
                const F32 side = (F32)llmax(m.side, 1U);
                const F32 fibre = llmax(1.5f, side / FIBRE_CELLS);
                const F32 grain = llmax(1.f, side / GRAIN_CELLS);
                const F32 mottle = llmax(8.f, side / MOTTLE_CELLS);
                const F32 reach = llmax(1.f, side * EDGE_REACH);
                const F32 ao_reach = llmax(1.f, side * AO_REACH);
                const S32 b = (S32)bevel;
                const S32 top = (S32)m.top;
                const S32 bottom = (S32)(m.top + m.side);
                const S32 left = (S32)m.border;
                const S32 right = (S32)(m.border + m.side);
                const S32 row = (S32)y;
                const bool picture_row = row >= top && row < bottom;
                const S32 dy = row < top ? top - row : (row >= bottom ? row - bottom + 1 : 0); // rows outside the window
                const U8* line = row >= bottom && !ink.empty() ? &ink[(size_t)(row - bottom) * m.width] : nullptr;
                const F32 fy = (F32)y + 0.5f;
                const F32 to_edge_y = llmin(fy, (F32)m.height - fy);
                auto paper = [&](U32 x)
                {
                    const F32 fx = (F32)x + 0.5f;
                    // the surface lit from the top left, and its tone
                    F32 shade = 1.f + RELIEF * (paperHeight(fx - 1.f, fy - 1.f, fibre, grain) - paperHeight(fx + 1.f, fy + 1.f, fibre, grain));
                    shade *= 1.f + MOTTLE * valueNoise(fx / mottle + 3.1f, fy / mottle + 9.7f);
                    // the window's bevel: the face nearest the pixel, outside the window and within the bevel's width
                    const S32 col = (S32)x;
                    const S32 dx = col < left ? left - col : (col >= right ? col - right + 1 : 0);
                    if (llmax(dx, dy) <= b && (dx > 0 || dy > 0))
                    {
                        if (dx >= dy)
                        {
                            shade *= col < left ? BEVEL_LEFT : BEVEL_RIGHT;
                        }
                        else
                        {
                            shade *= row < top ? BEVEL_TOP : BEVEL_BOTTOM;
                        }
                    }
                    // yellower toward the print's edges
                    const F32 to_edge = llmin(to_edge_y, llmin(fx, (F32)m.width - fx));
                    F32 t = 1.f - llclamp(to_edge / reach, 0.f, 1.f);
                    t = t * t;
                    F32 ao = 1.f - llclamp(to_edge / ao_reach, 0.f, 1.f);
                    shade *= 1.f - AO * ao * ao;
                    const F32 a = line ? (F32)line[x] / 255.f * INK_OPACITY : 0.f;
                    F32 rgb[3];
                    for (S32 c = 0; c < 3; ++c)
                    {
                        const F32 paper_c = PAPER[c] + (PAPER_EDGE[c] - PAPER[c]) * t;
                        rgb[c] = llclamp(paper_c * shade * (1.f - a) + INK[c] * a, 0.f, 1.f);
                    }
                    const F32 cover = cornerCover(corner, m.width, m.height, x, y);
                    if (cover < 1.f)
                    {
                        for (S32 c = 0; c < 3; ++c)
                        {
                            rgb[c] = rgb[c] * cover + CORNER_FILL[c] * (1.f - cover);
                        }
                    }
                    out[(size_t)x * 3] = rgb[0];
                    out[(size_t)x * 3 + 1] = rgb[1];
                    out[(size_t)x * 3 + 2] = rgb[2];
                };
                if (picture_row)
                {
                    for (U32 x = 0; x < m.border; ++x)
                    {
                        paper(x);
                    }
                    for (U32 x = m.border + m.side; x < m.width; ++x)
                    {
                        paper(x);
                    }
                }
                else
                {
                    for (U32 x = 0; x < m.width; ++x)
                    {
                        paper(x);
                    }
                }
            }

            // The paper's shadow on the picture, below its top edge and beside its left one.
            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                from = 0;
                to = y_in < shadow ? m.side : llmin(shadow, m.side);
                for (U32 x = 0; x < to; ++x)
                {
                    shade[x] = shadowOn(x, y_in);
                    cover[x] = 0.f;
                }
                return to > 0;
            }

            // The corners are the same counted from the top or the bottom; counted from the bottom here, as the
            // eight-bit copy's rows are.
            F32 coverage(U32 x, U32 y) const override
            {
                return cornerCover(corner, m.width, m.height, x, m.height - 1 - y);
            }

            U32 shapeReach() const override
            {
                return llmin((U32)ceilf(corner) + 1, llmin(m.width, m.height) / 2);
            }

        private:
            // The paper's shadow on the picture at (x, y) counted from the picture's top left corner, in pixels: what
            // the light there is multiplied by.
            F32 shadowOn(U32 x, U32 y) const
            {
                const F32 w = (F32)shadow;
                const F32 l = x < shadow ? 1.f - ((F32)x + 0.5f) / w : 0.f;
                const F32 t = y < shadow ? 1.f - ((F32)y + 0.5f) / w : 0.f;
                return (1.f - SHADOW * l * l) * (1.f - SHADOW * t * t);
            }

            LuminousInstaPrint::Measure m;
            U32 bevel = 2;       // the window's bevel, in pixels
            U32 shadow = 3;      // the paper's shadow's reach onto the picture, in pixels
            F32 corner = 0.f;    // the outer corners' radius, in pixels
            std::vector<U8> ink; // the text's coverage of the strip, top row first; empty without text
        };
    }

    // ---- Slide ---------------------------------------------------------------------------------------------------
    namespace slide
    {
        // A 35 mm slide's card mount, 50 mm square, round a 36 x 24 mm window with the picture in it, 3:2 lying or
        // standing (the mount turned a quarter, its printing with it). Measures in millimetres of the window's.
        constexpr F32 MOUNT = 50.f;
        constexpr F32 WINDOW = 36.f;        // the window's long side
        constexpr F32 WINDOW_CORNER = 0.6f; // the window's corners' radius
        constexpr F32 OUTER_CORNER = 2.2f;  // the mount's
        constexpr F32 BEVEL = 0.15f;        // the window's cut edge, a slight bevel down to the film
        constexpr F32 SHADOW = 0.2f;        // the card's thin shadow on the film
        constexpr F32 SHADOW_DEPTH = 0.26f;
        constexpr F32 TEXT_HEIGHT = 2.1f;   // the user's line, in a typewriter face, under the window
        constexpr F32 NUMBER_HEIGHT = 1.8f; // the frame's number, above it at the right
        constexpr F32 NUMBER_GAP = 2.4f;    // from the window to the number's middle
        // Warm grey-white card with a fine surface, printed in a slightly uneven dark ink.
        const F32 CARD[3] = { 0.905f, 0.895f, 0.868f };
        const F32 INK[3] = { 0.20f, 0.205f, 0.25f };
        constexpr F32 INK_OPACITY = 0.86f;
        const char* const NUMBER = "12";

        Layout layoutFor(U32 w, U32 h)
        {
            Layout l;
            cropTo(l, w, h, 1.5f);
            const U32 long_side = llmax(l.pic_w, l.pic_h);
            const F32 mm = (F32)long_side / WINDOW;
            const U32 side = llmax((U32)ll_round(MOUNT * mm), long_side + 4);
            l.width = side;
            l.height = side;
            l.x = (side - l.pic_w) / 2;
            l.y = (side - l.pic_h) / 2;
            l.shaped = true;
            l.text_bytes = (U64)side * (U64)((side - llmin(l.pic_w, l.pic_h)) / 2 + 1) * 2;
            return l;
        }

        class Painter : public FramePainter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text) : FramePainter(layoutFor(w, h))
            {
                const Layout& l = mLayout;
                const F32 side = (F32)l.width;
                mm = (F32)llmax(l.pic_w, l.pic_h) / WINDOW;
                window_corner = llmax(1.f, WINDOW_CORNER * mm);
                outer_corner = llmax(2.f, OUTER_CORNER * mm);
                bevel = llmax(1.5f, BEVEL * mm);
                shadow = llmax(2U, (U32)ll_round(SHADOW * mm));
                surface = surfaceFor(side, 650.f, 2300.f, 7.f, 0.022f, 0.016f);
                // the printing, on the mount lying down, then turned with it
                Turn turn;
                turn.on = l.pic_h > l.pic_w;
                turn.s = side;
                const U32 short_side = llmin(l.pic_w, l.pic_h);
                const U32 long_side = llmax(l.pic_w, l.pic_h);
                const U32 below = turn.on ? l.width - (l.x + l.pic_w) + short_side : l.y + l.pic_h; // the window's lying bottom
                const U32 above = below - short_side;
                const U32 window_right = (l.width - long_side) / 2 + long_side;
                TextStyle typed;
                typed.families = { "American Typewriter", "Courier", "Courier New" };
                typed.height = TEXT_HEIGHT * mm / (F32)llmax(l.width - below, 1U);
                typed.width = 0.8;
                typed.middle = 0.5;
                typed.tracking = 0.03;
                Mask line = textMask(text, typed, 0, (S32)below, l.width, l.width - below);
                TextStyle number = typed;
                number.height = NUMBER_HEIGHT * mm / (F32)llmax(above, 1U);
                number.across = (F32)window_right / side;
                number.align = 1.0;
                number.middle = llclamp(1.0 - (NUMBER_GAP * mm) / (F32)llmax(above, 1U), 0.3, 0.9);
                Mask numbered = textMask(NUMBER, number, 0, 0, l.width, above);
                printing[0] = turn.on ? turned(line, l.width) : line;
                printing[1] = turn.on ? turned(numbered, l.width) : numbered;
            }

            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                const Layout& l = mLayout;
                const U32 corner_rows = (U32)ceilf(window_corner) + 1;
                const bool corner_row = y_in < corner_rows || y_in + corner_rows >= l.pic_h;
                from = 0;
                to = corner_row || y_in < shadow ? l.pic_w : llmin(shadow, l.pic_w);
                for (U32 x = 0; x < to; ++x)
                {
                    shade[x] = edgeShadow(x, y_in, shadow, SHADOW_DEPTH);
                    cover[x] = 0.f;
                    if (corner_row && (x < corner_rows || x + corner_rows >= l.pic_w))
                    {
                        // the window's rounded corner: the card over the picture's
                        const F32 fx = (F32)(l.x + x) + 0.5f;
                        const F32 fy = (F32)(l.y + y_in) + 0.5f;
                        cover[x] = 1.f - inside(roundedDistance(fx, fy, (F32)l.x, (F32)l.y, (F32)(l.x + l.pic_w),
                                                                (F32)(l.y + l.pic_h), window_corner));
                        if (cover[x] > 0.f)
                        {
                            colour(l.x + x, l.y + y_in, over + (size_t)x * 3);
                        }
                    }
                }
                return to > 0;
            }

            F32 coverage(U32 x, U32 y) const override
            {
                const F32 side = (F32)mLayout.width;
                return inside(roundedDistance((F32)x + 0.5f, (F32)y + 0.5f, 0.f, 0.f, side, (F32)mLayout.height, outer_corner));
            }

            U32 shapeReach() const override
            {
                return llmin((U32)ceilf(outer_corner) + 2, llmin(mLayout.width, mLayout.height) / 2);
            }

        protected:
            void colour(U32 x, U32 y, F32* rgb) const override
            {
                const Layout& l = mLayout;
                const F32 fx = (F32)x + 0.5f;
                const F32 fy = (F32)y + 0.5f;
                const F32 w = (F32)l.width;
                const F32 h = (F32)l.height;
                F32 shade = surface.shade(fx, fy);
                // the window's cut edge, sloping down to the film: dark where it faces away from the light
                F32 nx = 0.f;
                F32 ny = 0.f;
                const F32 d = roundedDistance(fx, fy, (F32)l.x, (F32)l.y, (F32)(l.x + l.pic_w), (F32)(l.y + l.pic_h),
                                              window_corner, &nx, &ny);
                if (d < bevel)
                {
                    const F32 f = facing(-nx, -ny);
                    shade *= f < 0.f ? 1.f + 0.17f * f : 1.f + 0.06f * f;
                }
                // a touch of shade toward the mount's edges
                shade *= edgeShade(llmin(llmin(fx, w - fx), llmin(fy, h - fy)), 0.05f * w, 0.025f);
                // the printing, its ink a little uneven, as a stamp's is
                const F32 printed = llmin(printing[0].at(x, y) + printing[1].at(x, y), 1.f);
                const F32 a = printed > 0.f ? printed * INK_OPACITY * (0.84f + 0.16f * noise01(fx / (0.35f * mm), fy / (0.35f * mm))) : 0.f;
                for (S32 c = 0; c < 3; ++c)
                {
                    rgb[c] = llclamp(CARD[c] * shade * (1.f - a) + INK[c] * a, 0.f, 1.f);
                }
                // the outer corners rounded
                const F32 cover = inside(roundedDistance(fx, fy, 0.f, 0.f, w, h, outer_corner));
                if (cover < 1.f)
                {
                    mixInto(rgb, FILL, 1.f - cover);
                }
            }

        private:
            F32 mm = 1.f;
            F32 window_corner = 1.f;
            F32 outer_corner = 2.f;
            F32 bevel = 1.5f;
            U32 shadow = 2;
            Surface surface;
            Mask printing[2]; // the user's line, the frame's number
        };
    }

    // ---- Film strip ----------------------------------------------------------------------------------------------
    namespace film
    {
        // A piece of 35 mm positive film: the picture's 36 x 24 mm frame (3:2, lying or standing, the strip turned a
        // quarter with it) in the middle of 54 mm of black rebate, the ends of the frames either side of it, a row of
        // sprocket holes above and below, and edge markings in the margins. The frames either side are shots of the
        // same scene: the one before shows the picture's end, the one after its start, as far as each shows, the
        // picture's own pixels. Measures in millimetres.
        constexpr F32 FRAME = 36.f;     // the frame's long side
        constexpr F32 LENGTH = 54.f;    // the piece shown
        constexpr F32 WIDTH = 35.f;     // the film
        constexpr F32 GAP = 2.f;        // between frames
        constexpr F32 FRAME_CORNER = 0.35f;
        constexpr F32 PITCH = 4.75f;    // the holes': eight to a frame
        constexpr F32 HOLE_LONG = 2.8f; // along the film
        constexpr F32 HOLE_SHORT = 1.98f;
        constexpr F32 HOLE_CORNER = 0.5f;
        constexpr F32 HOLE_OFF = 14.5f; // a row's middle from the film's
        constexpr F32 MARK_HEIGHT = 1.1f;
        constexpr F32 MARK_IN = 1.f;    // a frame's number, in from its start
        constexpr F32 HALF = 19.f;      // to the half-frame's (12A)
        constexpr F32 ARROW = 0.65f;
        constexpr F32 MARK_SOFT = 0.04f;
        // Black rebate, the white table the strip lies on seen through the holes, markings in film-orange.
        const F32 REBATE[3] = { 0.030f, 0.027f, 0.027f };
        const F32 HOLE[3] = { 0.955f, 0.950f, 0.935f };
        const F32 MARK[3] = { 0.98f, 0.58f, 0.18f };
        constexpr F32 MARK_OPACITY = 0.92f;
        // The rebate is film base, not paint: a faint grain in its density, red and blue a touch apart where the
        // dyes' clouds differ, and a very slight unevenness in larger patches. Grain in millimetres of the film,
        // never finer than a pixel.
        constexpr F32 GRAIN = 0.016f;
        constexpr F32 GRAIN_DENSITY = 0.4f;
        constexpr F32 GRAIN_TINT = 0.1f;
        constexpr F32 GRAIN_IN_MARK = 0.25f; // how much of it shows in the markings' light
        // A hole's cut edge crisp (soft over HOLE_SOFT, about a pixel); through it the table, with the strip's shadow on
        // it along the hole's top and left edges: the strip lies a little above the table, the light from the top left
        // (the shadow HOLE_SHADOW_OFF in millimetres from the edge, its edge soft over HOLE_SHADOW_SOFT, at most
        // HOLE_SHADOW of the light taken).
        constexpr F32 HOLE_SOFT = 0.012f;
        constexpr F32 HOLE_SHADOW_OFF = 0.09f;
        constexpr F32 HOLE_SHADOW_SOFT = 0.06f;
        constexpr F32 HOLE_SHADOW = 0.22f;
        // The markings exposed onto the film: where the light was full the orange above, where it spread at their
        // edges a deeper orange.
        const F32 MARK_SPREAD[3] = { 0.86f, 0.36f, 0.09f };
        const char* const NUMBERS[3] = { "12", "12A", "13" };

        Layout layoutFor(U32 w, U32 h)
        {
            Layout l;
            cropTo(l, w, h, 1.5f);
            const U32 long_side = llmax(l.pic_w, l.pic_h);
            const U32 short_side = llmin(l.pic_w, l.pic_h);
            const F32 mm = (F32)long_side / FRAME;
            const U32 length = llmax((U32)ll_round(LENGTH * mm), long_side + 8);
            const U32 across = llmax((U32)ll_round(WIDTH * mm), short_side + 8);
            const bool standing = l.pic_h > l.pic_w;
            l.width = standing ? across : length;
            l.height = standing ? length : across;
            l.x = (l.width - l.pic_w) / 2;
            l.y = (l.height - l.pic_h) / 2;
            l.text_bytes = (U64)length * (U64)ll_round(3.f * mm) * 4;
            // the picture's frame, then the frames before and after it along the strip, the gap of rebate between, as
            // far as the piece shows them: the one before the picture's end (its right, or standing its bottom), the
            // one after its start (its left, or its top)
            Place picture;
            picture.x = l.x;
            picture.y = l.y;
            l.places.push_back(picture);
            const U32 gap = llmax((U32)ll_round(GAP * mm), 1U);
            const U32 at = standing ? l.y : l.x;     // the picture's frame along the strip
            const U32 frame = standing ? l.pic_h : l.pic_w;
            if (at > gap)
            {
                const U32 shown = llmin(at - gap, frame);
                Place before;
                before.x = l.x;
                before.y = l.y;
                (standing ? before.y : before.x) = 0;
                (standing ? before.h : before.w) = shown;
                (standing ? before.from_y : before.from_x) = frame - shown;
                l.places.push_back(before);
            }
            if (at + frame + gap < length)
            {
                Place after;
                after.x = l.x;
                after.y = l.y;
                (standing ? after.y : after.x) = at + frame + gap;
                (standing ? after.h : after.w) = llmin(length - (at + frame + gap), frame);
                l.places.push_back(after);
            }
            return l;
        }

        class Painter : public FramePainter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text) : FramePainter(layoutFor(w, h))
            {
                const Layout& l = mLayout;
                mm = (F32)llmax(l.pic_w, l.pic_h) / FRAME;
                turn.on = l.pic_h > l.pic_w;
                turn.s = (F32)l.width;
                // the picture's frame, lying
                if (turn.on)
                {
                    a0 = (F32)l.y;
                    a1 = (F32)(l.y + l.pic_h);
                    c0 = (F32)l.width - (F32)(l.x + l.pic_w);
                    c1 = (F32)l.width - (F32)l.x;
                }
                else
                {
                    a0 = (F32)l.x;
                    a1 = (F32)(l.x + l.pic_w);
                    c0 = (F32)l.y;
                    c1 = (F32)(l.y + l.pic_h);
                }
                const U32 length = turn.on ? l.height : l.width;
                const U32 across = turn.on ? l.width : l.height;
                corner = llmax(1.f, FRAME_CORNER * mm);
                grain_cell = llmax(1.f, GRAIN * mm);
                hole_soft = llmax(1.f, HOLE_SOFT * mm);
                shadow_off = llmax(2.f, HOLE_SHADOW_OFF * mm);
                shadow_soft = llmax(1.f, HOLE_SHADOW_SOFT * mm);
                // the margins between the holes and the film's edges
                const F32 middle = 0.5f * (c0 + c1);
                const S32 top_band = (S32)floorf(middle - (HOLE_OFF + 0.5f * HOLE_SHORT) * mm);
                const S32 bottom_band = (S32)ceilf(middle + (HOLE_OFF + 0.5f * HOLE_SHORT) * mm);
                soft = (U32)ll_round(MARK_SOFT * mm);
                TextStyle marking;
                marking.families = { "DIN Condensed", "Helvetica Neue", "Arial Narrow" };
                marking.across = 0.0;
                marking.align = 0.0;
                marking.middle = 0.5;
                marking.width = 1.0;
                marking.tracking = 0.02;
                std::vector<Mask> lying;
                if ((S32)across - bottom_band >= 3)
                {
                    // the frame's number, the half-frame's and the next frame's, an arrow after each
                    const U32 band = across - (U32)bottom_band;
                    marking.height = MARK_HEIGHT * mm / (F32)band;
                    for (S32 i = 0; i < 3; ++i)
                    {
                        const F32 start = a0 + (MARK_IN + HALF * (F32)i) * mm;
                        if (start + 2.f * mm > (F32)length)
                        {
                            break;
                        }
                        const U32 box = (U32)llclamp((S32)ll_round(8.f * mm), 1, (S32)length - (S32)start);
                        F32 drawn = 0.f;
                        lying.push_back(textMask(NUMBERS[i], marking, (S32)start, bottom_band, box, band, &drawn));
                        if (drawn > 0.f)
                        {
                            Arrow arrow;
                            arrow.a = start + drawn + 0.55f * mm;
                            arrow.c = (F32)bottom_band + 0.5f * (F32)band;
                            arrows.push_back(arrow);
                        }
                    }
                }
                if (top_band >= 3)
                {
                    // the user's line, along the top margin
                    marking.height = MARK_HEIGHT * mm / (F32)top_band;
                    const F32 start = a0 + MARK_IN * mm;
                    const U32 box = (U32)llmax(ll_round(a1 - start - MARK_IN * mm), 1);
                    lying.push_back(textMask(text, marking, (S32)start, 0, box, (U32)top_band));
                }
                for (Mask& m : lying)
                {
                    soften(m, soft);
                    marks.push_back(turn.on ? turned(m, l.width) : m);
                }
            }

            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                // each frame's corners a little rounded, as the camera's gate is: the picture's, and those of the
                // frames either side that the piece shows (their far ends are cut off with the film)
                const Layout& l = mLayout;
                const Place& p = l.places[llmin(place, (U32)l.places.size() - 1)];
                const U32 corner_rows = (U32)ceilf(corner) + 1;
                const U32 row = p.from_y + y_in; // in the frame, all of it
                if (row >= corner_rows && row + corner_rows < l.pic_h)
                {
                    return false;
                }
                // the frame's window, all of it, of which the place shows a part
                const F32 x0 = (F32)p.x - (F32)p.from_x;
                const F32 y0 = (F32)p.y - (F32)p.from_y;
                from = 0;
                to = p.w;
                for (U32 x = 0; x < to; ++x)
                {
                    shade[x] = 1.f;
                    cover[x] = 0.f;
                    const U32 column = p.from_x + x;
                    if (column < corner_rows || column + corner_rows >= l.pic_w)
                    {
                        const F32 fx = (F32)(p.x + x) + 0.5f;
                        const F32 fy = (F32)(p.y + y_in) + 0.5f;
                        cover[x] = 1.f - inside(roundedDistance(fx, fy, x0, y0, x0 + (F32)l.pic_w, y0 + (F32)l.pic_h, corner));
                        if (cover[x] > 0.f)
                        {
                            F32 g[3];
                            grain(fx, fy, g);
                            rebate(g, over + (size_t)x * 3);
                        }
                    }
                }
                return true;
            }

        protected:
            void colour(U32 x, U32 y, F32* rgb) const override
            {
                const F32 fx = (F32)x + 0.5f;
                const F32 fy = (F32)y + 0.5f;
                F32 a = 0.f;
                F32 c = 0.f;
                turn.lying(fx, fy, a, c);
                F32 g[3];
                grain(fx, fy, g);
                rebate(g, rgb);
                // the sprocket holes, light through them
                const F32 middle = 0.5f * (c0 + c1);
                const F32 centre = 0.5f * (a0 + a1);
                const F32 pitch = PITCH * mm;
                const F32 k = floorf((a - centre) / pitch);
                const F32 hole_a = centre + pitch * (k + 0.5f);
                const F32 hole_c = c < middle ? middle - HOLE_OFF * mm : middle + HOLE_OFF * mm;
                const F32 hole = roundedDistance(a, c, hole_a - 0.5f * HOLE_LONG * mm, hole_c - 0.5f * HOLE_SHORT * mm,
                                                 hole_a + 0.5f * HOLE_LONG * mm, hole_c + 0.5f * HOLE_SHORT * mm,
                                                 HOLE_CORNER * mm);
                const F32 open = llclamp(0.5f - hole / hole_soft, 0.f, 1.f);
                if (open > 0.f)
                {
                    // the table through the hole, in the strip's shadow where the strip, seen from the light, covers it
                    const F32 blocked = roundedDistance(a - shadow_off, c - shadow_off, hole_a - 0.5f * HOLE_LONG * mm,
                                                        hole_c - 0.5f * HOLE_SHORT * mm, hole_a + 0.5f * HOLE_LONG * mm,
                                                        hole_c + 0.5f * HOLE_SHORT * mm, HOLE_CORNER * mm);
                    const F32 shade = 1.f - HOLE_SHADOW * smooth(-shadow_soft, shadow_soft, blocked);
                    const F32 table[3] = { HOLE[0] * shade, HOLE[1] * shade, HOLE[2] * shade };
                    mixInto(rgb, table, open);
                }
                // the edge markings
                F32 mark = 0.f;
                for (const Mask& m : marks)
                {
                    mark += m.at(x, y);
                }
                for (const Arrow& arrow : arrows)
                {
                    mark += arrowCover(arrow, a, c);
                }
                if (mark > 0.f)
                {
                    // exposed onto the film: a deeper orange where the light spread, the film's grain in it
                    mark = llmin(mark, 1.f);
                    const F32 full = smooth(0.2f, 0.9f, mark);
                    F32 exposed[3];
                    for (S32 k = 0; k < 3; ++k)
                    {
                        exposed[k] = (MARK_SPREAD[k] + (MARK[k] - MARK_SPREAD[k]) * full) *
                                     (1.f + GRAIN_IN_MARK * (g[k] - 1.f));
                    }
                    mixInto(rgb, exposed, mark * MARK_OPACITY);
                }
            }

        private:
            struct Arrow
            {
                F32 a = 0.f; // its back's middle, lying
                F32 c = 0.f;
            };

            // The film's grain and its density's slight unevenness at the pixel centred on (fx, fy): what the film's
            // colour there is multiplied by, red, green and blue.
            void grain(F32 fx, F32 fy, F32* g) const
            {
                const F32 fine = 0.65f * valueNoise(fx / grain_cell + 0.7f, fy / grain_cell + 3.9f) +
                                 0.35f * valueNoise(fx / (2.7f * grain_cell) + 9.1f, fy / (2.7f * grain_cell) + 1.3f);
                const F32 tint = valueNoise(fx / (1.6f * grain_cell) + 4.4f, fy / (1.6f * grain_cell) + 12.2f);
                const F32 patches = 0.06f * valueNoise(fx / (6.f * mm) + 2.3f, fy / (6.f * mm) + 8.1f) +
                                    0.035f * valueNoise(fx / (1.7f * mm) + 6.6f, fy / (1.7f * mm) + 0.4f);
                const F32 density = (1.f + patches) * (1.f + GRAIN_DENSITY * fine);
                g[0] = density * (1.f + GRAIN_TINT * tint);
                g[1] = density;
                g[2] = density * (1.f - GRAIN_TINT * tint);
            }

            // The rebate: black film base, with the grain g.
            void rebate(const F32* g, F32* rgb) const
            {
                for (S32 c = 0; c < 3; ++c)
                {
                    rgb[c] = REBATE[c] * g[c];
                }
            }

            // How much of the pixel at (a, c), lying, an arrow covers: a small solid triangle pointing along the film,
            // its edge spread as the markings' are (soften).
            F32 arrowCover(const Arrow& arrow, F32 a, F32 c) const
            {
                const F32 len = ARROW * mm;
                const F32 half = 0.47f * len;
                const F32 u = a - arrow.a;
                const F32 v = fabsf(c - arrow.c);
                const F32 margin = 2.f + (F32)soft;
                if (u < -margin || u > len + margin || v > half + margin)
                {
                    return 0.f;
                }
                // inside the back edge and the slanted one
                const F32 slant = (v * len + half * (u - len)) / sqrtf(len * len + half * half);
                const F32 d = llmax(-u, slant);
                return llmin(1.f, 0.55f * inside(d) + 0.65f * inside(d / (F32)(2 * soft + 1)));
            }

            Turn turn;
            F32 mm = 1.f;
            F32 a0 = 0.f; // the picture's frame, lying
            F32 a1 = 0.f;
            F32 c0 = 0.f;
            F32 c1 = 0.f;
            F32 corner = 1.f;
            U32 soft = 0;          // the markings' spread, in pixels
            F32 grain_cell = 1.f;  // in pixels
            F32 hole_soft = 1.f;
            F32 shadow_off = 2.f;
            F32 shadow_soft = 1.f;
            std::vector<Mask> marks;
            std::vector<Arrow> arrows;
        };
    }

    // ---- Photo booth ---------------------------------------------------------------------------------------------
    namespace booth
    {
        // A photo booth's strip: four pictures one above the other, 4:3 lying or 3:4 standing (as the Render tab's
        // shape stands), on white glossy paper, their corners a hair rounded, the user's line printed under the last.
        // Measures in parts of a picture's width.
        constexpr U32 SHOTS = 4;
        constexpr F32 SIDE = 0.075f;
        constexpr F32 TOP = 0.075f;
        constexpr F32 GAP = 0.05f;           // between the pictures
        constexpr F32 BELOW = 0.36f;         // under the last, for the line
        constexpr F32 PICTURE_CORNER = 0.012f;
        constexpr F32 TEXT_HEIGHT = 0.07f;
        constexpr F32 TEXT_MIDDLE = 0.42f;   // a share down the space under the last picture
        const F32 PAPER[3] = { 0.957f, 0.956f, 0.948f };
        const F32 INK[3] = { 0.17f, 0.17f, 0.19f };
        constexpr F32 INK_OPACITY = 0.9f;

        Layout layoutFor(U32 w, U32 h)
        {
            Layout l;
            cropTo(l, w, h, 4.f / 3.f);
            const F32 width = (F32)l.pic_w;
            const U32 side = llmax(3U, (U32)ll_round(SIDE * width));
            const U32 top = llmax(3U, (U32)ll_round(TOP * width));
            const U32 gap = llmax(2U, (U32)ll_round(GAP * width));
            const U32 below = llmax(8U, (U32)ll_round(BELOW * width));
            l.width = l.pic_w + 2 * side;
            l.height = top + SHOTS * l.pic_h + (SHOTS - 1) * gap + below;
            l.x = side;
            l.y = top;
            l.pictures = SHOTS;
            for (U32 i = 0; i < SHOTS; ++i)
            {
                Place p;
                p.picture = i;
                p.x = side;
                p.y = top + i * (l.pic_h + gap);
                l.places.push_back(p);
            }
            l.text_bytes = (U64)l.width * below;
            return l;
        }

        class Painter : public FramePainter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text) : FramePainter(layoutFor(w, h))
            {
                const Layout& l = mLayout;
                const F32 width = (F32)l.pic_w;
                corner = llmax(1.f, PICTURE_CORNER * width);
                surface = surfaceFor(width, 900.f, 3000.f, 5.f, 0.006f, 0.006f);
                edge = llmax(2.f, 0.03f * width);
                // the line, printed under the last picture
                const U32 top = l.places.back().y + l.pic_h;
                const U32 below = l.height - top;
                TextStyle printed;
                printed.families = { "Futura", "Avenir Next", "Helvetica Neue" };
                printed.height = llmin(0.9f, TEXT_HEIGHT * width / (F32)llmax(below, 1U));
                printed.width = 0.84;
                printed.middle = TEXT_MIDDLE;
                printed.tracking = 0.08;
                line = textMask(text, printed, 0, (S32)top, l.width, below);
            }

            // Each picture's corners, a hair rounded in the paper's white.
            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                const Layout& l = mLayout;
                const U32 corner_rows = (U32)ceilf(corner) + 1;
                if (y_in >= corner_rows && y_in + corner_rows < l.pic_h)
                {
                    return false;
                }
                const Place& p = l.places[llmin(place, (U32)l.places.size() - 1)];
                from = 0;
                to = l.pic_w;
                for (U32 x = 0; x < to; ++x)
                {
                    shade[x] = 1.f;
                    cover[x] = 0.f;
                    if (x < corner_rows || x + corner_rows >= l.pic_w)
                    {
                        const F32 fx = (F32)(p.x + x) + 0.5f;
                        const F32 fy = (F32)(p.y + y_in) + 0.5f;
                        cover[x] = 1.f - inside(roundedDistance(fx, fy, (F32)p.x, (F32)p.y, (F32)(p.x + l.pic_w),
                                                                (F32)(p.y + l.pic_h), corner));
                        if (cover[x] > 0.f)
                        {
                            colour(p.x + x, p.y + y_in, over + (size_t)x * 3);
                        }
                    }
                }
                return true;
            }

        protected:
            void colour(U32 x, U32 y, F32* rgb) const override
            {
                const Layout& l = mLayout;
                const F32 fx = (F32)x + 0.5f;
                const F32 fy = (F32)y + 0.5f;
                // white glossy paper, a touch darker toward the strip's edges
                F32 shade = surface.shade(fx, fy);
                shade *= edgeShade(llmin(llmin(fx, (F32)l.width - fx), llmin(fy, (F32)l.height - fy)), edge, 0.015f);
                const F32 a = line.at(x, y) * INK_OPACITY;
                for (S32 c = 0; c < 3; ++c)
                {
                    rgb[c] = llclamp(PAPER[c] * shade * (1.f - a) + INK[c] * a, 0.f, 1.f);
                }
            }

        private:
            F32 corner = 1.f;
            F32 edge = 2.f;
            Surface surface;
            Mask line;
        };
    }

    // ---- Cabinet card --------------------------------------------------------------------------------------------
    namespace cabinet
    {
        // A Victorian cabinet card: the picture (any shape; a standing one suits it) seen through an opening in thick
        // dark card, the opening's cut edge a thin gilt bevel and a fine gilt line ruled round it, the card's corners
        // rounded, the user's line stamped in gold below in a script face, the card a little aged -- faded in broad
        // patches, flecked, rubbed lighter toward its edges. Measures in parts of the picture's long side.
        constexpr F32 SIDE = 0.052f;
        constexpr F32 TOP = 0.052f;
        constexpr F32 BELOW = 0.17f;
        constexpr F32 CORNER = 0.03f;          // the card's corners' radius
        constexpr F32 OPENING_CORNER = 0.005f; // the opening's
        constexpr F32 BEVEL = 0.0045f;         // the gilt bevel, from the picture up to the card
        constexpr F32 RULE_GAP = 0.012f;       // from the opening to the ruled line's middle
        constexpr F32 RULE = 0.0014f;          // the ruled line's width
        constexpr F32 SHADOW = 0.004f;         // the card's shadow on the picture
        constexpr F32 SHADOW_DEPTH = 0.30f;
        constexpr F32 EDGE = 0.0022f;          // the card's cut edge, catching the light
        constexpr F32 EDGE_WEAR = 0.022f;      // how far in its edges are rubbed lighter
        constexpr F32 TEXT_HEIGHT = 0.052f;
        // Dark brown card, a lighter brown where it is worn or faded, gold from its shade to its light.
        const F32 CARD[3] = { 0.155f, 0.121f, 0.092f };
        const F32 WORN[3] = { 0.330f, 0.268f, 0.205f };
        const F32 GOLD_DARK[3] = { 0.40f, 0.29f, 0.12f };
        const F32 GOLD[3] = { 0.76f, 0.60f, 0.32f };
        const F32 GOLD_LIGHT[3] = { 0.96f, 0.82f, 0.48f };

        // Gold lit by b: 0 in shade, 0.5 as it is, 1 catching the light.
        void gold(F32 b, F32* rgb)
        {
            b = llclamp(b, 0.f, 1.f);
            for (S32 c = 0; c < 3; ++c)
            {
                rgb[c] = b < 0.5f ? GOLD_DARK[c] + (GOLD[c] - GOLD_DARK[c]) * (b / 0.5f)
                                  : GOLD[c] + (GOLD_LIGHT[c] - GOLD[c]) * ((b - 0.5f) / 0.5f);
            }
        }

        Layout layoutFor(U32 w, U32 h)
        {
            Layout l;
            l.pic_w = w;
            l.pic_h = h;
            const F32 length = (F32)llmax(w, h);
            const U32 side = llmax(4U, (U32)ll_round(SIDE * length));
            const U32 top = llmax(4U, (U32)ll_round(TOP * length));
            const U32 below = llmax(8U, (U32)ll_round(BELOW * length));
            l.width = w + 2 * side;
            l.height = h + top + below;
            l.x = side;
            l.y = top;
            l.shaped = true;
            l.text_bytes = (U64)l.width * below;
            return l;
        }

        class Painter : public FramePainter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text) : FramePainter(layoutFor(w, h))
            {
                const Layout& l = mLayout;
                length = (F32)llmax(l.pic_w, l.pic_h);
                corner = llmax(2.f, CORNER * length);
                opening_corner = llmax(1.f, OPENING_CORNER * length);
                bevel = llmax(2.f, BEVEL * length);
                rule_gap = llmax(bevel + 2.f, RULE_GAP * length);
                rule = llmax(1.f, RULE * length);
                shadow = llmax(2U, (U32)ll_round(SHADOW * length));
                edge = llmax(1.f, EDGE * length);
                wear = llmax(3.f, EDGE_WEAR * length);
                emboss = (S32)llmax(1, ll_round(0.0007f * length));
                surface = surfaceFor(length, 600.f, 2200.f, 6.f, 0.07f, 0.045f);
                // the line, stamped under the ruled line
                const U32 top = (U32)llclamp((S32)ceilf((F32)(l.y + l.pic_h) + rule_gap + rule), 0, (S32)l.height - 1);
                const U32 below = l.height - top;
                TextStyle stamped;
                stamped.families = { "Snell Roundhand", "Apple Chancery", "Didot", "Baskerville" };
                stamped.height = llmin(0.9f, TEXT_HEIGHT * length / (F32)llmax(below, 1U));
                stamped.width = 0.78;
                stamped.middle = 0.5;
                line = textMask(text, stamped, 0, (S32)top, l.width, below);
            }

            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                const Layout& l = mLayout;
                const U32 corner_rows = (U32)ceilf(opening_corner) + 1;
                const bool corner_row = y_in < corner_rows || y_in + corner_rows >= l.pic_h;
                from = 0;
                to = corner_row || y_in < shadow ? l.pic_w : llmin(shadow, l.pic_w);
                for (U32 x = 0; x < to; ++x)
                {
                    shade[x] = edgeShadow(x, y_in, shadow, SHADOW_DEPTH);
                    cover[x] = 0.f;
                    if (corner_row && (x < corner_rows || x + corner_rows >= l.pic_w))
                    {
                        // the opening's rounded corner: the gilt over the picture's
                        cover[x] = 1.f - inside(opening((F32)(l.x + x) + 0.5f, (F32)(l.y + y_in) + 0.5f));
                        if (cover[x] > 0.f)
                        {
                            colour(l.x + x, l.y + y_in, over + (size_t)x * 3);
                        }
                    }
                }
                return to > 0;
            }

            F32 coverage(U32 x, U32 y) const override
            {
                return inside(roundedDistance((F32)x + 0.5f, (F32)y + 0.5f, 0.f, 0.f, (F32)mLayout.width, (F32)mLayout.height, corner));
            }

            U32 shapeReach() const override
            {
                return llmin((U32)ceilf(corner) + 2, llmin(mLayout.width, mLayout.height) / 2);
            }

        protected:
            void colour(U32 x, U32 y, F32* rgb) const override
            {
                const Layout& l = mLayout;
                const F32 fx = (F32)x + 0.5f;
                const F32 fy = (F32)y + 0.5f;
                // the card, aged: faded in broad patches, flecked, rubbed lighter toward its edges
                F32 nx = 0.f;
                F32 ny = 0.f;
                const F32 outer = roundedDistance(fx, fy, 0.f, 0.f, (F32)l.width, (F32)l.height, corner, &nx, &ny);
                const F32 fade = 0.10f * noise01(fx / (0.22f * length) + 4.7f, fy / (0.22f * length) + 1.9f);
                const F32 fleck = 0.32f * spots(fx, fy, llmax(6.f, 0.02f * length), llmax(0.6f, 0.0008f * length),
                                                llmax(1.f, 0.0028f * length), 0.3f, 3)
                                * (0.6f + 0.4f * noise01(fx / llmax(1.f, 0.002f * length), fy / llmax(1.f, 0.002f * length) + 5.5f));
                F32 rubbed = 1.f - llclamp(-outer / wear, 0.f, 1.f);
                rubbed = 0.5f * rubbed * rubbed * (0.4f + 0.6f * noise01(fx / (0.012f * length) + 2.6f, fy / (0.012f * length) + 7.4f));
                const F32 worn = llclamp(fade + fleck + rubbed, 0.f, 0.8f);
                const F32 shade = surface.shade(fx, fy);
                for (S32 c = 0; c < 3; ++c)
                {
                    rgb[c] = (CARD[c] + (WORN[c] - CARD[c]) * worn) * shade;
                }
                // the card's thickness: its cut edge catching the light at the top and left, in shade at the bottom
                // and right
                if (-outer < edge)
                {
                    const F32 f = facing(nx, ny);
                    const F32 k = 1.f - llclamp(-outer / edge, 0.f, 1.f);
                    if (f > 0.f)
                    {
                        mixInto(rgb, WORN, 0.85f * f * k);
                    }
                    else
                    {
                        for (S32 c = 0; c < 3; ++c)
                        {
                            rgb[c] *= 1.f + 0.6f * f * k;
                        }
                    }
                }
                // the opening's gilt bevel, sloping down to the picture, lit from the top left; the gilt rubbed
                // through in places
                F32 ox = 0.f;
                F32 oy = 0.f;
                const F32 d = opening(fx, fy, &ox, &oy);
                const F32 rubbed_gilt = 1.f - 0.35f * smooth(0.62f, 0.85f, noise01(fx / (0.018f * length) + 5.1f, fy / (0.018f * length) + 3.3f));
                const F32 sparkle = 0.07f * valueNoise(fx / llmax(1.f, length / 2500.f) + 9.9f, fy / llmax(1.f, length / 2500.f));
                if (d < bevel + 0.5f)
                {
                    const F32 t = llclamp(d / bevel, 0.f, 1.f); // 0 at the picture, 1 at the card
                    const F32 f = facing(-ox, -oy);
                    const F32 bead = 0.16f * sinf(F_PI * t) * (f > 0.f ? 1.f : 0.45f);
                    F32 g[3];
                    gold((0.5f + 0.5f * f + bead) * rubbed_gilt + sparkle, g);
                    mixInto(rgb, g, inside(d - bevel));
                }
                // the line ruled round it
                const F32 ruled = llclamp(0.5f * rule - fabsf(d - rule_gap) + 0.5f, 0.f, 1.f);
                if (ruled > 0.f)
                {
                    F32 g[3];
                    gold(0.56f * rubbed_gilt + sparkle, g);
                    mixInto(rgb, g, 0.92f * ruled);
                }
                // the line of text, stamped in gold: a little pressed into the card, its lower right edges lit
                const F32 m = line.at(x, y);
                if (m > 0.f)
                {
                    const F32 pressed = line.at((U32)llmax((S32)x - emboss, 0), (U32)llmax((S32)y - emboss, 0)) - line.at(x + emboss, y + emboss);
                    F32 g[3];
                    gold((0.56f - 0.3f * pressed) * rubbed_gilt + sparkle, g);
                    mixInto(rgb, g, 0.95f * m);
                }
                for (S32 c = 0; c < 3; ++c)
                {
                    rgb[c] = llclamp(rgb[c], 0.f, 1.f);
                }
                // the card's rounded corners
                const F32 cover = inside(outer);
                if (cover < 1.f)
                {
                    mixInto(rgb, FILL, 1.f - cover);
                }
            }

        private:
            // The signed distance from (fx, fy) to the opening, its corners a little rounded: below 0 inside it. ox,
            // oy, when asked: the way out of it.
            F32 opening(F32 fx, F32 fy, F32* ox = nullptr, F32* oy = nullptr) const
            {
                const Layout& l = mLayout;
                return roundedDistance(fx, fy, (F32)l.x, (F32)l.y, (F32)(l.x + l.pic_w), (F32)(l.y + l.pic_h), opening_corner, ox, oy);
            }

            F32 length = 1.f;
            F32 corner = 2.f;
            F32 opening_corner = 1.f;
            F32 bevel = 2.f;
            F32 rule_gap = 4.f;
            F32 rule = 1.f;
            U32 shadow = 2;
            F32 edge = 1.f;
            F32 wear = 3.f;
            S32 emboss = 1;
            Surface surface;
            Mask line;
        };
    }

    // ---- Camcorder -----------------------------------------------------------------------------------------------
    namespace camcorder
    {
        // A home camcorder's viewfinder of the late 1980s and the 1990s, its display drawn on the picture itself: no
        // border, the whole the picture's own size and shape. In the display's white, each element with a thin dark
        // edge and a soft dark shadow so that it reads on any picture: a red dot and REC at the top left, the
        // battery under them, the tape's counter at the top right, thin corner marks inset from the four corners and
        // a small cross in the middle, the date above the time of day at the bottom right, and the user's line as
        // the camcorder's title at the bottom left. Nothing else of the picture changes (the VHS look gives the
        // tape's lines and softness). Measures in parts of the picture's height -- its width where it stands, as a
        // camcorder's display is laid out for a picture lying down -- never finer than a pixel.
        constexpr F32 INSET = 0.06f;      // the corner marks' corners, in from the picture's edges
        constexpr F32 ARM = 0.075f;       // a corner mark's arms
        constexpr F32 LINE = 0.0035f;     // the corner marks', the cross's and the battery's lines
        constexpr F32 CROSS = 0.024f;     // the cross's arms, from its middle
        constexpr F32 TEXT = 0.05f;       // a line of text's height, ascent and descent
        constexpr F32 IN_X = 0.035f;      // the text in from the corner marks' corners, across
        constexpr F32 IN_Y = 0.045f;      // the top line's middle down from them, the bottom line's up
        constexpr F32 LINE_STEP = 0.064f; // from one line's middle to the next
        constexpr F32 TITLE_GAP = 0.05f;  // the title kept this far from the date and time
        constexpr F32 TRACKING = 0.06f;   // space after each letter, of the face's size
        // In parts of the letters' height: the red dot's width and its gap to REC, the battery's width
        constexpr F32 DOT_GAP = 0.55f;
        constexpr F32 BATTERY_W = 2.2f;
        // The shadow: a thin dark edge close round each element, and a soft one spread wider, fallen a little to
        // the lower right; each its reach, how quickly it is full and how much of the picture's light it takes
        constexpr F32 EDGE = 0.0016f;
        constexpr F32 EDGE_GAIN = 4.f;
        constexpr F32 EDGE_DEPTH = 0.8f;
        constexpr F32 SOFT = 0.0045f;
        constexpr F32 SOFT_GAIN = 1.5f;
        constexpr F32 SOFT_DEPTH = 0.5f;
        constexpr F32 DROP = 0.0016f;
        constexpr F32 INK_OPACITY = 0.96f;
        const F32 WHITE[3] = { 0.97f, 0.97f, 0.96f };
        const F32 RED[3] = { 0.90f, 0.10f, 0.08f };
        const char* const MONTHS[12] = { "JAN", "FEB", "MAR", "APR", "MAY", "JUN", "JUL", "AUG", "SEP", "OCT", "NOV", "DEC" };
        // The tape's counter runs from 0:00:00 to 1:29:59, as on a 90-minute tape
        constexpr S32 TAPE = 90 * 60;

        // The display's sizes in pixels, for a picture of w x h.
        struct Measure
        {
            F32 unit = 1.f; // the picture's height, or its width where it stands
            U32 line = 1;   // the marks' lines
            U32 text = 4;   // a line of text's height
            U32 edge = 1;   // the shadow's reaches and its fall
            U32 soft = 1;
            U32 drop = 1;
            U32 pad = 1;    // room round an element for its shadow
            U32 box = 1;    // a line of text's box, with that room
        };

        Measure measureFor(U32 w, U32 h)
        {
            Measure m;
            m.unit = (F32)llmax(llmin(w, h), 1U);
            m.line = llmax(1U, (U32)ll_round(LINE * m.unit));
            m.text = llmax(4U, (U32)ll_round(TEXT * m.unit));
            m.edge = llmax(1U, (U32)ll_round(EDGE * m.unit));
            m.soft = llmax(1U, (U32)ll_round(SOFT * m.unit));
            m.drop = llmax(1U, (U32)ll_round(DROP * m.unit));
            m.pad = 2 * m.edge + 2 * m.soft + m.drop + 2;
            m.box = m.text + 2 * m.pad;
            return m;
        }

        Layout layoutFor(U32 w, U32 h)
        {
            Layout l;
            l.width = l.pic_w = w;
            l.height = l.pic_h = h;
            // the display's masks, kept: its lines of text and their shadows, two bytes a pixel; while they are made,
            // a line drawn in a box as wide as the picture and blurred in floats; and its marks
            const Measure m = measureFor(w, h);
            const U64 lines = (U64)w + 2 * (U64)m.unit + 16 * (U64)m.pad;
            const U64 mark = (U64)(ARM * m.unit) + 2 * (U64)m.pad + m.line;
            l.text_bytes = (U64)m.box * (lines * 2 + ((U64)w + 2 * (U64)m.pad) * 5) + 16 * mark * mark;
            return l;
        }

        // One element of the display: its box in the picture (its top left x, y, rows from the top; w x h), how much
        // of its colour covers each pixel, and how much of the picture's light its shadow takes there.
        struct Mark
        {
            S32 x = 0;
            S32 y = 0;
            U32 w = 0;
            U32 h = 0;
            const F32* rgb = WHITE;
            std::vector<U8> ink;
            std::vector<U8> dark;
        };

        // n values a step apart, each made the mean of the 2r + 1 round it (nothing past the ends), twice: spread
        // softly. line: room for n.
        void spread(F32* a, U32 n, size_t step, U32 r, std::vector<F32>& line)
        {
            const F64 each = 1.0 / (2.0 * (F64)r + 1.0);
            for (S32 pass = 0; pass < 2; ++pass)
            {
                for (U32 i = 0; i < n; ++i)
                {
                    line[i] = a[i * step];
                }
                F64 sum = 0.0;
                for (U32 i = 0; i < llmin(r, n); ++i)
                {
                    sum += line[i];
                }
                for (U32 i = 0; i < n; ++i)
                {
                    if (i + r < n)
                    {
                        sum += line[i + r];
                    }
                    a[i * step] = (F32)(sum * each);
                    if (i >= r)
                    {
                        sum -= line[i - r];
                    }
                }
            }
        }

        // A mask, w x h, blurred r pixels round, in place.
        void blur(std::vector<F32>& a, U32 w, U32 h, U32 r)
        {
            std::vector<F32> line(llmax(w, h));
            for (U32 y = 0; y < h; ++y)
            {
                spread(&a[(size_t)y * w], w, 1, r, line);
            }
            for (U32 x = 0; x < w; ++x)
            {
                spread(&a[x], h, w, r, line);
            }
        }

        // A mark's shadow, from its ink: a thin dark edge close round it, and a soft shadow spread wider and fallen a
        // little to the lower right, as a camcorder's display keeps its white legible on a bright picture.
        void shadowOf(Mark& k, const Measure& m)
        {
            const size_t n = (size_t)k.w * k.h;
            k.dark.assign(n, 0);
            std::vector<F32> a(k.ink.begin(), k.ink.end());
            blur(a, k.w, k.h, m.edge);
            for (size_t i = 0; i < n; ++i)
            {
                const F32 edge = EDGE_DEPTH * llmin(1.f, a[i] / 255.f * EDGE_GAIN);
                k.dark[i] = (U8)llclamp(ll_round(edge * 255.f), 0, 255);
            }
            a.assign(k.ink.begin(), k.ink.end());
            blur(a, k.w, k.h, m.soft);
            for (U32 y = m.drop; y < k.h; ++y)
            {
                for (U32 x = m.drop; x < k.w; ++x)
                {
                    const F32 soft = SOFT_DEPTH * llmin(1.f, a[(size_t)(y - m.drop) * k.w + (x - m.drop)] / 255.f * SOFT_GAIN);
                    U8& dark = k.dark[(size_t)y * k.w + x];
                    dark = llmax(dark, (U8)llclamp(ll_round(soft * 255.f), 0, 255));
                }
            }
        }

        // A mark drawn by cover(fx, fy), how much of the pixel centred there (in the picture) it covers, within
        // x0..x1, y0..y1 (pixels of the picture), with room round it for its shadow.
        template <typename Cover>
        Mark drawnMark(S32 x0, S32 y0, S32 x1, S32 y1, const F32* rgb, const Measure& m, Cover&& cover)
        {
            Mark k;
            k.x = x0 - (S32)m.pad;
            k.y = y0 - (S32)m.pad;
            k.w = (U32)llmax(x1 - x0, 1) + 2 * m.pad;
            k.h = (U32)llmax(y1 - y0, 1) + 2 * m.pad;
            k.rgb = rgb;
            k.ink.assign((size_t)k.w * k.h, 0);
            for (U32 v = 0; v < k.h; ++v)
            {
                for (U32 u = 0; u < k.w; ++u)
                {
                    const F32 c = cover((F32)(k.x + (S32)u) + 0.5f, (F32)(k.y + (S32)v) + 0.5f);
                    k.ink[(size_t)v * k.w + u] = (U8)llclamp(ll_round(c * 255.f), 0, 255);
                }
            }
            shadowOf(k, m);
            return k;
        }

        // Whether the pixel centred on (fx, fy) lies in the rectangle x0..x1, y0..y1 of whole pixels: 1 or 0.
        F32 inRect(F32 fx, F32 fy, S32 x0, S32 y0, S32 x1, S32 y1)
        {
            return fx > (F32)x0 && fx < (F32)x1 && fy > (F32)y0 && fy < (F32)y1 ? 1.f : 0.f;
        }

        // A line of text as a mark, in the display's face: its start (align 0) or its end (align 1) at x, its middle
        // at row y, no wider than most (smaller to fit), its box cut to its ink and the room round it. Empty without
        // text. drawn: how wide it came out.
        Mark textLine(const std::string& text, const Measure& m, F32 x, F32 y, F32 align, F32 most, F32* drawn = nullptr)
        {
            Mark k;
            most = llmax(most, 1.f);
            const S32 left = (S32)floorf(x - align * most) - (S32)m.pad;
            const U32 w = (U32)ceilf(most) + 2 * m.pad + 1;
            TextStyle face;
            face.families = { "Monaco", "Menlo" }; // a clear V (Silom's reads as a U)
            face.height = (F64)m.text / (F64)m.box;
            face.width = (F64)most / (F64)w;
            face.across = ((F64)x - (F64)left) / (F64)w;
            face.middle = 0.5;
            face.align = align;
            face.tracking = TRACKING;
            const Mask line = textMask(text, face, left, (S32)ll_round(y - 0.5f * (F32)m.box), w, m.box, drawn);
            U32 first = line.w;
            U32 last = 0;
            for (U32 v = 0; v < line.h && !line.a.empty(); ++v)
            {
                for (U32 u = 0; u < line.w; ++u)
                {
                    if (line.a[(size_t)v * line.w + u] != 0)
                    {
                        first = llmin(first, u);
                        last = llmax(last, u);
                    }
                }
            }
            if (first > last)
            {
                return k;
            }
            const U32 from = first > m.pad ? first - m.pad : 0;
            const U32 to = llmin(line.w, last + 1 + m.pad);
            k.x = line.x + (S32)from;
            k.y = line.y;
            k.w = to - from;
            k.h = line.h;
            k.ink.resize((size_t)k.w * k.h);
            for (U32 v = 0; v < k.h; ++v)
            {
                memcpy(&k.ink[(size_t)v * k.w], &line.a[(size_t)v * line.w + from], k.w);
            }
            shadowOf(k, m);
            return k;
        }

        // The rows a mark's ink reaches, in the picture; false without ink.
        bool inkRows(const Mark& k, S32& first, S32& last)
        {
            first = 0;
            last = -1;
            for (U32 v = 0; v < k.h; ++v)
            {
                for (U32 u = 0; u < k.w; ++u)
                {
                    if (k.ink[(size_t)v * k.w + u] >= 128)
                    {
                        if (last < first)
                        {
                            first = k.y + (S32)v;
                        }
                        last = k.y + (S32)v;
                        break;
                    }
                }
            }
            return last >= first;
        }

        class Painter : public LuminousPrintFrames::Painter
        {
        public:
            Painter(U32 w, U32 h, const std::string& text, int64_t when) : LuminousPrintFrames::Painter(layoutFor(w, h))
            {
                const Measure m = measureFor(w, h);
                const F32 unit = m.unit;
                const S32 line = (S32)m.line;
                // what it shows: the moment the picture is made, in the Mac's own time zone, its date and time of day
                // as the Mac's clock has it (12 or 24 hours), and the tape's counter going on with it
                const std::time_t moment = when != 0 ? (std::time_t)when : std::time(nullptr);
                std::tm local = {};
                localtime_r(&moment, &local);
                char date[32];
                char clock[32];
                char counter[32];
                snprintf(date, sizeof(date), "%s %d %d", MONTHS[llclamp(local.tm_mon, 0, 11)], local.tm_mday, local.tm_year + 1900);
                if (LuminousInstaPrint::twelveHourClock())
                {
                    snprintf(clock, sizeof(clock), "%d:%02d:%02d %s", (local.tm_hour + 11) % 12 + 1, local.tm_min, local.tm_sec,
                             local.tm_hour < 12 ? "AM" : "PM");
                }
                else
                {
                    snprintf(clock, sizeof(clock), "%d:%02d:%02d", local.tm_hour, local.tm_min, local.tm_sec);
                }
                const S32 of_day = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
                const S32 on_tape = (of_day + 1234 + 977 * local.tm_yday) % TAPE;
                snprintf(counter, sizeof(counter), "%d:%02d:%02d", on_tape / 3600, on_tape / 60 % 60, on_tape % 60);

                // where it lies: the corner marks' corners inset from the picture's, the text inside them
                const S32 inset = (S32)ll_round(INSET * unit);
                const S32 arm = llmax((S32)ll_round(ARM * unit), 2 * line);
                const F32 left = (F32)inset + IN_X * unit;           // the left-hand lines' start
                const F32 right = (F32)w - (F32)inset - IN_X * unit; // the right-hand lines' end
                const F32 top = (F32)inset + IN_Y * unit;            // the top line's middle
                const F32 bottom = (F32)h - (F32)inset - IN_Y * unit; // the bottom line's
                const F32 step = LINE_STEP * unit;
                const F32 roomy = 16.f * (F32)m.text;                // wider than any of the display's own lines

                // the counter at the top right; its figures' height sets the dot's and the battery's
                Mark count = textLine(counter, m, right, top, 1.f, roomy);
                S32 cap_top = 0;
                S32 cap_bottom = -1;
                F32 caps = 0.7f * (F32)m.text;
                F32 caps_middle = top;
                if (inkRows(count, cap_top, cap_bottom))
                {
                    caps = (F32)(cap_bottom - cap_top + 1);
                    caps_middle = 0.5f * (F32)(cap_top + cap_bottom + 1);
                }
                keep(std::move(count));

                // the red dot and REC at the top left
                const F32 r = llmax(1.5f, 0.5f * caps);
                const F32 dot_x = left + r;
                keep(drawnMark((S32)floorf(dot_x - r), (S32)floorf(caps_middle - r), (S32)ceilf(dot_x + r), (S32)ceilf(caps_middle + r), RED, m,
                               [&](F32 fx, F32 fy)
                               { return inside(sqrtf((fx - dot_x) * (fx - dot_x) + (fy - caps_middle) * (fy - caps_middle)) - r); }));
                keep(textLine("REC", m, left + 2.f * r + DOT_GAP * caps, top, 0.f, roomy));

                // the battery under them: an outline, its terminal to the right, three bars in it -- full
                {
                    const S32 bh = llmax((S32)ll_round(caps), 3 * line + 2);
                    const S32 bw = llmax((S32)ll_round(BATTERY_W * caps), 2 * bh);
                    const S32 bx = (S32)ll_round(left);
                    const S32 by = (S32)ll_round(caps_middle + step - 0.5f * (F32)bh);
                    const S32 nub_w = llmax(line, (S32)ll_round(0.16f * (F32)bh));
                    const S32 nub_h = llmax(line, (S32)ll_round(0.46f * (F32)bh));
                    const S32 nub_y = by + (bh - nub_h) / 2;
                    const S32 gap = llmax(1, line);
                    const S32 in_x0 = bx + line + gap;
                    const S32 in_x1 = bx + bw - line - gap;
                    const S32 in_y0 = by + line + gap;
                    const S32 in_y1 = by + bh - line - gap;
                    const S32 bar = llmax(1, (in_x1 - in_x0 - 2 * gap) / 3);
                    const S32 bars_x = in_x0 + (in_x1 - in_x0 - (3 * bar + 2 * gap)) / 2;
                    keep(drawnMark(bx, by, bx + bw + nub_w, by + bh, WHITE, m, [&](F32 fx, F32 fy)
                    {
                        F32 c = inRect(fx, fy, bx, by, bx + bw, by + bh) * (1.f - inRect(fx, fy, bx + line, by + line, bx + bw - line, by + bh - line));
                        c = llmax(c, inRect(fx, fy, bx + bw, nub_y, bx + bw + nub_w, nub_y + nub_h));
                        for (S32 i = 0; i < 3 && in_y1 > in_y0; ++i)
                        {
                            const S32 x0 = bars_x + i * (bar + gap);
                            c = llmax(c, inRect(fx, fy, x0, in_y0, x0 + bar, in_y1));
                        }
                        return c;
                    }));
                }

                // thin corner marks inset from the four corners, and a small cross in the middle
                for (S32 corner = 0; corner < 4; ++corner)
                {
                    const bool at_right = corner & 1;
                    const bool at_bottom = corner & 2;
                    const S32 x0 = at_right ? (S32)w - inset - arm : inset;
                    const S32 y0 = at_bottom ? (S32)h - inset - arm : inset;
                    const S32 x1 = x0 + arm;
                    const S32 y1 = y0 + arm;
                    // the arm along the picture's edge, and the one down (or up) its side, meeting at the corner
                    const S32 across_y0 = at_bottom ? y1 - line : y0;
                    const S32 side_x0 = at_right ? x1 - line : x0;
                    keep(drawnMark(x0, y0, x1, y1, WHITE, m, [&](F32 fx, F32 fy)
                    {
                        return llmax(inRect(fx, fy, x0, across_y0, x1, across_y0 + line), inRect(fx, fy, side_x0, y0, side_x0 + line, y1));
                    }));
                }
                {
                    const S32 cx = ((S32)w - line) / 2;
                    const S32 cy = ((S32)h - line) / 2;
                    const S32 reach = llmax(line, (S32)ll_round(CROSS * unit - 0.5f * (F32)line));
                    keep(drawnMark(cx - reach, cy - reach, cx + line + reach, cy + line + reach, WHITE, m, [&](F32 fx, F32 fy)
                    {
                        return llmax(inRect(fx, fy, cx - reach, cy, cx + line + reach, cy + line), inRect(fx, fy, cx, cy - reach, cx + line, cy + line + reach));
                    }));
                }

                // the date above the time at the bottom right, and the title at the bottom left, kept clear of them
                F32 date_w = 0.f;
                F32 clock_w = 0.f;
                keep(textLine(date, m, right, bottom - step, 1.f, roomy, &date_w));
                keep(textLine(clock, m, right, bottom, 1.f, roomy, &clock_w));
                const F32 title_room = right - llmax(date_w, clock_w) - TITLE_GAP * unit - left;
                if (title_room >= 2.f * (F32)m.text)
                {
                    keep(textLine(text, m, left, bottom, 0.f, title_room));
                }
            }

            // Nothing lies beside the picture: the display is on it.
            void paintRow(U32 y, F32* rgb) const override
            {
            }

            // The display on row y of the picture: each element's shadow taking the picture's light, its white (or
            // the dot's red) over that.
            bool pictureRow(U32 place, U32 y_in, U32& from, U32& to, F32* shade, F32* cover, F32* over) const override
            {
                const S32 y = (S32)y_in;
                const S32 width = (S32)mLayout.pic_w;
                S32 lo = width;
                S32 hi = 0;
                for (const Mark& k : marks)
                {
                    if (y >= k.y && y < k.y + (S32)k.h)
                    {
                        lo = llmin(lo, llmax(k.x, 0));
                        hi = llmax(hi, llmin(k.x + (S32)k.w, width));
                    }
                }
                if (lo >= hi)
                {
                    return false;
                }
                from = (U32)lo;
                to = (U32)hi;
                for (U32 x = from; x < to; ++x)
                {
                    shade[x] = 1.f;
                    cover[x] = 0.f;
                    over[(size_t)x * 3] = WHITE[0];
                    over[(size_t)x * 3 + 1] = WHITE[1];
                    over[(size_t)x * 3 + 2] = WHITE[2];
                }
                for (const Mark& k : marks)
                {
                    if (y < k.y || y >= k.y + (S32)k.h)
                    {
                        continue;
                    }
                    const S32 x0 = llmax(k.x, 0);
                    const S32 x1 = llmin(k.x + (S32)k.w, width);
                    const size_t row = (size_t)(y - k.y) * k.w;
                    for (S32 x = x0; x < x1; ++x)
                    {
                        const size_t i = row + (size_t)(x - k.x);
                        if (k.dark[i] != 0)
                        {
                            shade[x] *= 1.f - (F32)k.dark[i] / 255.f;
                        }
                        const F32 c = (F32)k.ink[i] / 255.f * INK_OPACITY;
                        if (c > 0.f)
                        {
                            const F32 was = cover[x];
                            const F32 now = was + c * (1.f - was);
                            for (S32 ch = 0; ch < 3; ++ch)
                            {
                                F32& o = over[(size_t)x * 3 + ch];
                                o = (o * was * (1.f - c) + k.rgb[ch] * c) / now;
                            }
                            cover[x] = now;
                        }
                    }
                }
                return true;
            }

        private:
            void keep(Mark&& k)
            {
                if (!k.ink.empty())
                {
                    marks.push_back(std::move(k));
                }
            }

            std::vector<Mark> marks; // the display's elements, each in its own box
        };
    }

    // Rows 0 to rows - 1, shared out among the Mac's cores, band(from, to, buffers) on each band of them: a band's
    // buffers are made before any thread starts. A thread that cannot start leaves its band to this one.
    template <typename Buffers, typename Band>
    bool inBands(U32 rows, Buffers&& make, Band&& band)
    {
        U32 n = llclamp(std::thread::hardware_concurrency(), 1U, 8U);
        n = llmax(llmin(n, rows / 64), 1U);
        using Kept = decltype(make());
        std::vector<Kept> buffers;
        try
        {
            for (U32 i = 0; i < n; ++i)
            {
                buffers.push_back(make());
            }
        }
        catch (const std::bad_alloc&)
        {
            if (buffers.empty())
            {
                return false;
            }
            n = (U32)buffers.size();
        }
        const U32 each = (rows + n - 1) / n;
        std::vector<std::thread> threads;
        std::vector<U32> here; // bands run on this thread
        for (U32 i = 0; i < n; ++i)
        {
            const U32 from = i * each;
            const U32 to = llmin(rows, from + each);
            if (from >= to)
            {
                break;
            }
            if (i > 0)
            {
                try
                {
                    Kept* kept = &buffers[i];
                    threads.emplace_back([&band, from, to, kept] { band(from, to, *kept); });
                    continue;
                }
                catch (const std::system_error&)
                {
                }
            }
            here.push_back(i);
        }
        for (U32 i : here)
        {
            band(i * each, llmin(rows, i * each + each), buffers[i]);
        }
        for (std::thread& thread : threads)
        {
            thread.join();
        }
        return true;
    }

    struct RowBuffers
    {
        std::vector<F32> paint;
        std::vector<F32> shade;      // pictureRow's, along a picture's row
        std::vector<F32> cover;
        std::vector<F32> over;
    };

    RowBuffers rowBuffers(const Layout& l)
    {
        U32 widest = 1; // the widest place's row
        for (const Place& p : l.places)
        {
            widest = llmax(widest, p.w);
        }
        RowBuffers b;
        b.paint.resize((size_t)l.width * 3);
        b.shade.resize(widest);
        b.cover.resize(widest);
        b.over.resize((size_t)widest * 3);
        return b;
    }

    // A composed eight-bit whole's copy, RGBA, clear past the frame's shape: where the edge crosses a pixel its
    // own colour, the white mixed in there taken back out (clearOutside), and premultiplied, that colour times
    // its alpha (clearShown).
    void clearPast(const Painter& painter, const U8* src, S32 c, U8* dst, bool premultiplied)
    {
        const Layout& l = painter.layout();
        const U32 w = l.width;
        const U32 h = l.height;
        const size_t count = (size_t)w * h;
        for (size_t i = 0; i < count; ++i)
        {
            dst[i * 4] = src[i * c];
            dst[i * 4 + 1] = src[i * c + 1];
            dst[i * 4 + 2] = src[i * c + 2];
            dst[i * 4 + 3] = 255;
        }
        const U32 reach = llmin(painter.shapeReach(), llmin(w, h) / 2);
        if (reach == 0)
        {
            return;
        }
        auto clear = [&](U32 x, U32 y)
        {
            const F32 cover = painter.coverage(x, h - 1 - y); // the copy's rows from the bottom
            if (cover >= 1.f)
            {
                return;
            }
            U8* px = dst + ((size_t)y * w + x) * 4;
            px[3] = (U8)llclamp(ll_round(cover * 255.f), 0, 255);
            for (S32 k = 0; k < 3; ++k)
            {
                const F32 mixed = (F32)px[k] / 255.f;
                const F32 own = cover > 0.f ? (mixed - FILL[k] * (1.f - cover)) / cover : 0.f;
                px[k] = (U8)llclamp(ll_round(own * 255.f), 0, 255);
                if (premultiplied)
                {
                    px[k] = (U8)ll_round((F32)px[k] * (F32)px[3] / 255.f);
                }
            }
        };
        for (U32 y = 0; y < h; ++y)
        {
            if (y < reach || y >= h - reach)
            {
                for (U32 x = 0; x < w; ++x)
                {
                    clear(x, y);
                }
                continue;
            }
            for (U32 x = 0; x < reach; ++x)
            {
                clear(x, y);
            }
            for (U32 x = w - reach; x < w; ++x)
            {
                clear(x, y);
            }
        }
    }
}

namespace LuminousPrintFrames
{
    Painter::Painter(const Layout& layout) : mLayout(placed(layout))
    {
    }

    const char* name(uint32_t frame)
    {
        switch (built(frame) ? frame : (uint32_t)NONE)
        {
            case INSTA_PRINT:
                return "Insta print";
            case SLIDE:
                return "Slide";
            case FILM_STRIP:
                return "Film strip";
            case PHOTO_BOOTH:
                return "Photo booth";
            case CABINET_CARD:
                return "Cabinet card";
            case CAMCORDER:
                return "Camcorder";
            default:
                return "None";
        }
    }

    bool built(uint32_t frame)
    {
        switch (frame)
        {
            case INSTA_PRINT:
            case SLIDE:
            case FILM_STRIP:
            case PHOTO_BOOTH:
            case CABINET_CARD:
            case CAMCORDER:
                return true;
            default:
                return false; // none, and the numbers no frame has (5, 7, 8, 10 and up)
        }
    }

    bool writesText(uint32_t frame)
    {
        return built(frame);
    }

    float forcedAspect(uint32_t frame)
    {
        switch (frame)
        {
            case INSTA_PRINT:
                return 1.f;
            case SLIDE:
            case FILM_STRIP:
                return 1.5f;
            case PHOTO_BOOTH:
                return 4.f / 3.f;
            default:
                return 0.f;
        }
    }

    bool turns(uint32_t frame)
    {
        return frame == SLIDE || frame == FILM_STRIP || frame == PHOTO_BOOTH;
    }

    uint32_t pictures(uint32_t frame)
    {
        return frame == PHOTO_BOOTH ? booth::SHOTS : 1;
    }

    Layout layout(uint32_t frame, uint32_t w, uint32_t h)
    {
        w = llmax(w, 1U);
        h = llmax(h, 1U);
        switch (built(frame) ? frame : (uint32_t)NONE)
        {
            case INSTA_PRINT:
                return placed(insta::layoutFor(w, h));
            case SLIDE:
                return placed(slide::layoutFor(w, h));
            case FILM_STRIP:
                return placed(film::layoutFor(w, h));
            case PHOTO_BOOTH:
                return placed(booth::layoutFor(w, h));
            case CABINET_CARD:
                return placed(cabinet::layoutFor(w, h));
            case CAMCORDER:
                return placed(camcorder::layoutFor(w, h));
            default:
            {
                Layout l;
                l.width = l.pic_w = w;
                l.height = l.pic_h = h;
                return placed(l);
            }
        }
    }

    void fit(uint32_t frame, uint32_t& w, uint32_t& h, uint32_t most)
    {
        if (frame == INSTA_PRINT)
        {
            // the square picture no larger than its print allows
            const U32 side = llmax(llmin(llmin(w, h), LuminousInstaPrint::largestPicture(most)), 16U);
            w = side;
            h = side;
            return;
        }
        if (!built(frame))
        {
            return;
        }
        for (S32 i = 0; i < 64; ++i)
        {
            const Layout l = layout(frame, w, h);
            const U32 whole = llmax(l.width, l.height);
            if (whole <= most || (w <= 16 && h <= 16))
            {
                return;
            }
            const F64 scale = (F64)most / (F64)whole;
            w = llmax((U32)floor((F64)w * scale), 16U);
            h = llmax((U32)floor((F64)h * scale), 16U);
        }
    }

    std::unique_ptr<Painter> painter(uint32_t frame, uint32_t w, uint32_t h, const std::string& text,
                                     const std::string& hand_font, int64_t when)
    {
        if (w == 0 || h == 0)
        {
            return nullptr;
        }
        switch (built(frame) ? frame : (uint32_t)NONE)
        {
            case INSTA_PRINT:
                return std::make_unique<insta::Painter>(w, h, text, hand_font);
            case SLIDE:
                return std::make_unique<slide::Painter>(w, h, text);
            case FILM_STRIP:
                return std::make_unique<film::Painter>(w, h, text);
            case PHOTO_BOOTH:
                return std::make_unique<booth::Painter>(w, h, text);
            case CABINET_CARD:
                return std::make_unique<cabinet::Painter>(w, h, text);
            case CAMCORDER:
                return std::make_unique<camcorder::Painter>(w, h, text, when);
            default:
                return nullptr;
        }
    }

    bool composeEightBit(const Painter& painter, const uint8_t* const* pictures, uint32_t src_w, int c, uint8_t* dst)
    {
        const Layout& l = painter.layout();
        return inBands(l.height, [&] { return rowBuffers(l); }, [&](U32 first, U32 last, RowBuffers& b)
        {
            for (U32 y = first; y < last; ++y)
            {
                U8* row = dst + (size_t)(l.height - 1 - y) * l.width * c;
                // the pictures, copied, and what the frame does to them
                U32 flat[MOST_ON_ROW];
                const U32 n = flatOnRow(l, y, flat);
                for (U32 i = 0; i < n; ++i)
                {
                    const Place& p = l.places[flat[i]];
                    const U32 y_in = y - p.y;
                    const size_t from = (size_t)(l.crop_y + l.pic_h - 1 - (p.from_y + y_in)) * src_w + l.crop_x + p.from_x;
                    U8* at = row + (size_t)p.x * c;
                    memcpy(at, pictures[p.picture] + from * c, (size_t)p.w * c);
                    U32 begin = 0;
                    U32 end = 0;
                    if (painter.pictureRow(flat[i], y_in, begin, end, b.shade.data(), b.cover.data(), b.over.data()))
                    {
                        for (U32 x = begin; x < llmin(end, p.w); ++x)
                        {
                            const F32 f = b.shade[x];
                            const F32 o = b.cover[x];
                            if (f == 1.f && o <= 0.f)
                            {
                                continue;
                            }
                            U8* px = at + (size_t)x * c;
                            for (S32 k = 0; k < 3; ++k)
                            {
                                if (o <= 0.f)
                                {
                                    px[k] = (U8)llclamp(ll_round(linearToSrgb(srgbToLinear((F32)px[k] / 255.f) * f) * 255.f), 0, 255);
                                }
                                else
                                {
                                    const F32 light = srgbToLinear((F32)px[k] / 255.f) * f * (1.f - o) + srgbToLinear(b.over[(size_t)x * 3 + k]) * o;
                                    px[k] = (U8)llclamp(ll_round(linearToSrgb(light) * 255.f), 0, 255);
                                }
                            }
                        }
                    }
                }
                // the frame round them
                painter.paintRow(y, b.paint.data());
                besidePictures(l, y, [&](U32 x)
                {
                    U8* px = row + (size_t)x * c;
                    const F32* rgb = &b.paint[(size_t)x * 3];
                    px[0] = (U8)llclamp(ll_round(rgb[0] * 255.f), 0, 255);
                    px[1] = (U8)llclamp(ll_round(rgb[1] * 255.f), 0, 255);
                    px[2] = (U8)llclamp(ll_round(rgb[2] * 255.f), 0, 255);
                    if (c > 3)
                    {
                        px[3] = 255;
                    }
                });
            }
        });
    }

    bool composeEightBit(const Painter& painter, const uint8_t* src, uint32_t src_w, int c, uint8_t* dst)
    {
        const std::vector<const uint8_t*> each(llmax(painter.layout().pictures, 1U), src);
        return composeEightBit(painter, each.data(), src_w, c, dst);
    }

    bool composeFloat(const Painter& painter, const float* const* pictures, uint32_t src_w, float light_scale, float* dst)
    {
        const Layout& l = painter.layout();
        const bool exr = light_scale > 0.f;
        return inBands(l.height, [&] { return rowBuffers(l); }, [&](U32 first, U32 last, RowBuffers& b)
        {
            for (U32 y = first; y < last; ++y)
            {
                F32* row = dst + (size_t)y * l.width * 3;
                // the pictures, copied, and what the frame does to them
                U32 flat[MOST_ON_ROW];
                const U32 n = flatOnRow(l, y, flat);
                for (U32 i = 0; i < n; ++i)
                {
                    const Place& p = l.places[flat[i]];
                    const U32 y_in = y - p.y;
                    const size_t from = (size_t)(l.crop_y + p.from_y + y_in) * src_w + l.crop_x + p.from_x;
                    F32* at = row + (size_t)p.x * 3;
                    memcpy(at, pictures[p.picture] + from * 3, (size_t)p.w * 3 * sizeof(F32));
                    U32 begin = 0;
                    U32 end = 0;
                    if (painter.pictureRow(flat[i], y_in, begin, end, b.shade.data(), b.cover.data(), b.over.data()))
                    {
                        for (U32 x = begin; x < llmin(end, p.w); ++x)
                        {
                            const F32 f = b.shade[x];
                            const F32 o = b.cover[x];
                            if (f == 1.f && o <= 0.f)
                            {
                                continue;
                            }
                            F32* px = at + (size_t)x * 3;
                            for (S32 k = 0; k < 3; ++k)
                            {
                                if (o <= 0.f)
                                {
                                    px[k] = exr ? px[k] * f : linearToSrgb(srgbToLinear(llclamp(px[k], 0.f, 1.f)) * f);
                                }
                                else
                                {
                                    const F32 frame_light = srgbToLinear(b.over[(size_t)x * 3 + k]);
                                    px[k] = exr
                                        ? px[k] * f * (1.f - o) + frame_light / light_scale * o
                                        : linearToSrgb(srgbToLinear(llclamp(px[k], 0.f, 1.f)) * f * (1.f - o) + frame_light * o);
                                }
                            }
                        }
                    }
                }
                // the frame round them
                painter.paintRow(y, b.paint.data());
                besidePictures(l, y, [&](U32 x)
                {
                    F32* px = row + (size_t)x * 3;
                    for (S32 k = 0; k < 3; ++k)
                    {
                        const F32 v = b.paint[(size_t)x * 3 + k];
                        px[k] = exr ? srgbToLinear(v) / light_scale : v;
                    }
                });
            }
        });
    }

    bool composeFloat(const Painter& painter, const float* src, uint32_t src_w, float light_scale, float* dst)
    {
        const std::vector<const float*> each(llmax(painter.layout().pictures, 1U), src);
        return composeFloat(painter, each.data(), src_w, light_scale, dst);
    }

    void clearOutside(const Painter& painter, const uint8_t* src, int c, uint8_t* dst)
    {
        clearPast(painter, src, c, dst, false);
    }

    void clearShown(const Painter& painter, const uint8_t* src, int c, uint8_t* dst)
    {
        clearPast(painter, src, c, dst, true);
    }
}
