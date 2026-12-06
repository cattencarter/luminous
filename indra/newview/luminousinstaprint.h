/**
 * @file luminousinstaprint.h
 * @brief Insta print: the paper round a square picture, and the line of
 * handwriting on it, drawn with CoreText; the lines of text of the other
 * print frames (luminousprintframes.h) too.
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
#ifndef LUMINOUS_INSTA_PRINT_H
#define LUMINOUS_INSTA_PRINT_H

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

/**
 * A render with Insta print on (Print frame, the Render and Portraits tabs) is
 * square, and saved as an instant print: the picture on off-white paper,
 * narrow on three sides and wide below, with the user's line of text
 * (LuminousInstaPrintText) written on the wide strip. LuminousHDRSnapshot
 * lays the paper and the ink; the text is drawn here, in plain C++ and
 * CoreText, without the viewer's headers.
 */
namespace LuminousInstaPrint
{
    /// The paper round a square picture, in pixels, as on a classic instant
    /// print (88 x 107 mm round a 79 mm picture): 0.057 of the picture's side
    /// left and right, 0.076 above, 0.278 below for the line of text.
    struct Measure
    {
        uint32_t side = 0;   ///< the picture's
        uint32_t border = 0; ///< left and right
        uint32_t top = 0;
        uint32_t bottom = 0; ///< the strip below the picture
        uint32_t width = 0;  ///< the whole print
        uint32_t height = 0;
    };

    inline Measure measure(uint32_t side)
    {
        Measure m;
        m.side = side;
        m.border = (uint32_t)std::lround(0.057 * side);
        m.top = (uint32_t)std::lround(0.076 * side);
        m.bottom = (uint32_t)std::lround(0.278 * side);
        m.width = side + 2 * m.border;
        m.height = side + m.top + m.bottom;
        return m;
    }

    /// The largest picture side whose print is no more than most pixels a
    /// side (12100 for 16384); the print is taller than it is wide.
    inline uint32_t largestPicture(uint32_t most)
    {
        uint32_t side = (uint32_t)(most / 1.354) + 2;
        while (side > 1 && measure(side).height > most)
        {
            --side;
        }
        return side;
    }

    /// One line of text (UTF-8) as handwriting, in a coverage mask the size
    /// of the print's strip (width x height, top row first, 0 paper to 255
    /// ink): in the font family named, else Noteworthy, Marker Felt or the
    /// system font; its height 0.36 of the strip's, smaller where it would
    /// take more than 0.84 of the width; centred, its middle 46 % down the
    /// strip, turned 1.2 degrees to rise to the right. Line breaks count as
    /// spaces. False, with no mask, when there is nothing to draw.
    bool drawLine(const std::string& text, const std::string& family, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& mask);

    /// How a line of text sits in its box, for drawText: every measure a
    /// share of the box's, so it looks the same at any size.
    struct TextStyle
    {
        std::vector<std::string> families; ///< tried in turn; the system font when the Mac has none of them
        double height = 0.36;              ///< the line's height, ascent and descent, of the box's
        double width = 0.84;               ///< the most of the box's width it takes; smaller to fit
        double across = 0.5;               ///< where its anchor lies, a share across the box
        double middle = 0.46;              ///< where its middle lies, a share down the box
        double align = 0.5;                ///< the line's own point at the anchor: 0 its start, 0.5 its middle, 1 its end
        double turn = 0.0;                 ///< degrees, rising to the right, about the anchor
        double tracking = 0.0;             ///< space after each letter, a share of the font's size
    };

    /// One line of text (UTF-8) in a coverage mask the size of its box
    /// (width x height, top row first, 0 none to 255 ink), set as the style
    /// says. Line breaks count as spaces. False, with no mask, when there is
    /// nothing to draw. drawn, when asked: how wide the line came out, in
    /// pixels.
    bool drawText(const std::string& text, const TextStyle& style, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& mask, double* drawn = nullptr);

    /// Whether the Mac shows the time of day on a 12-hour clock (5:42 PM),
    /// as its region and its own 24-hour setting say; false for 24 hours.
    bool twelveHourClock();
}

#endif // LUMINOUS_INSTA_PRINT_H
