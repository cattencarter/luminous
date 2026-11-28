/**
 * @file luminousinstaprint-objc.mm
 * @brief Insta print's line of handwriting, and the print frames' lines of
 * text, drawn with CoreText into a coverage mask.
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

#include "luminousinstaprint.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <algorithm>
#include <cmath>

namespace
{
    // Insta print's line: its height, a share of the strip's; the most of
    // the print's width it may take; where its middle sits, a share down the
    // strip; how far it is turned, in degrees, rising to the right.
    constexpr double LINE_HEIGHT = 0.36;
    constexpr double LINE_WIDTH = 0.84;
    constexpr double LINE_MIDDLE = 0.46;
    constexpr double LINE_TURN = 1.2;

    // A Core Foundation object, released when it goes.
    template <typename T>
    struct Held
    {
        T ref;
        explicit Held(T r = nullptr) : ref(r) {}
        ~Held()
        {
            if (ref)
            {
                CFRelease(ref);
            }
        }
        Held(const Held&) = delete;
        Held& operator=(const Held&) = delete;
        operator T() const { return ref; }
    };

    CFStringRef stringOf(const std::string& utf8)
    {
        return CFStringCreateWithBytes(nullptr, (const UInt8*)utf8.data(), (CFIndex)utf8.size(), kCFStringEncodingUTF8, false);
    }

    // The font family named, at a size; null when this Mac has none of that
    // name (no other family stands in for it).
    CTFontRef familyFont(const std::string& family, CGFloat size)
    {
        if (family.empty())
        {
            return nullptr;
        }
        Held<CFStringRef> name(stringOf(family));
        if (!name)
        {
            return nullptr;
        }
        const void* keys[] = { kCTFontFamilyNameAttribute };
        const void* values[] = { name.ref };
        Held<CFDictionaryRef> attributes(
            CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        Held<CTFontDescriptorRef> asked(CTFontDescriptorCreateWithAttributes(attributes));
        Held<CFSetRef> mandatory(CFSetCreate(nullptr, keys, 1, &kCFTypeSetCallBacks));
        Held<CTFontDescriptorRef> found(asked ? CTFontDescriptorCreateMatchingFontDescriptor(asked, mandatory) : nullptr);
        return found ? CTFontCreateWithFontDescriptor(found, size, nullptr) : nullptr;
    }

    // The first of the faces asked for that this Mac has, else the system
    // font.
    CTFontRef firstFont(const std::vector<std::string>& families, CGFloat size)
    {
        for (const std::string& name : families)
        {
            if (CTFontRef font = familyFont(name, size))
            {
                return font;
            }
        }
        return CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, size, nullptr);
    }

    // The text set in a font, in the colour the context fills with; spaced
    // out by tracking points after each letter when that is not 0.
    CTLineRef lineIn(CFStringRef text, CTFontRef font, double tracking = 0.0)
    {
        if (!text || !font)
        {
            return nullptr;
        }
        Held<CFNumberRef> kern(tracking != 0.0 ? CFNumberCreate(nullptr, kCFNumberDoubleType, &tracking) : nullptr);
        const void* keys[] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTKernAttributeName };
        const void* values[] = { font, kCFBooleanTrue, kern.ref };
        Held<CFDictionaryRef> attributes(CFDictionaryCreate(nullptr, keys, values, kern ? 3 : 2, &kCFTypeDictionaryKeyCallBacks,
                                                            &kCFTypeDictionaryValueCallBacks));
        Held<CFAttributedStringRef> set(attributes ? CFAttributedStringCreate(nullptr, text, attributes) : nullptr);
        return set ? CTLineCreateWithAttributedString(set) : nullptr;
    }
}

namespace LuminousInstaPrint
{
    bool drawLine(const std::string& text, const std::string& family, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& mask)
    {
        // the face asked for, else the handwriting faces every Mac has
        TextStyle style;
        style.families = { family, std::string("Noteworthy"), std::string("Marker Felt") };
        style.height = LINE_HEIGHT;
        style.width = LINE_WIDTH;
        style.across = 0.5;
        style.middle = LINE_MIDDLE;
        style.align = 0.5;
        style.turn = LINE_TURN;
        return drawText(text, style, width, height, mask);
    }

    bool drawText(const std::string& text, const TextStyle& style, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& mask, double* drawn)
    {
        mask.clear();
        if (width == 0 || height == 0 || text.empty())
        {
            return false;
        }
        Held<CFStringRef> given(stringOf(text));
        Held<CFMutableStringRef> one_line(given ? CFStringCreateMutableCopy(nullptr, 0, given) : nullptr);
        if (!one_line)
        {
            return false;
        }
        for (CFStringRef breaks : { CFSTR("\r\n"), CFSTR("\n"), CFSTR("\r"), CFSTR("\t") })
        {
            CFStringFindAndReplace(one_line, breaks, CFSTR(" "), CFRangeMake(0, CFStringGetLength(one_line)), 0);
        }
        CFStringTrimWhitespace(one_line);
        if (CFStringGetLength(one_line) == 0)
        {
            return false;
        }

        // Measured at 100 points first: a font's measures grow with its size.
        CGFloat ascent = 0.0;
        CGFloat descent = 0.0;
        CGFloat leading = 0.0;
        double size = 100.0;
        {
            Held<CTFontRef> font(firstFont(style.families, size));
            Held<CTLineRef> line(lineIn(one_line, font, style.tracking * size));
            if (!line)
            {
                return false;
            }
            const double line_width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);
            if (line_width <= 0.0 || ascent + descent <= 0.0)
            {
                return false;
            }
            size = std::min(size * style.height * height / (ascent + descent), size * style.width * width / line_width);
        }
        Held<CTFontRef> font(firstFont(style.families, size));
        Held<CTLineRef> line(lineIn(one_line, font, style.tracking * size));
        if (!line)
        {
            return false;
        }
        const double line_width = CTLineGetTypographicBounds(line, &ascent, &descent, &leading);

        mask.assign((size_t)width * height, 0);
        Held<CGColorSpaceRef> grey(CGColorSpaceCreateDeviceGray());
        Held<CGContextRef> context(CGBitmapContextCreate(mask.data(), width, height, 8, width, grey, kCGImageAlphaNone));
        if (!context)
        {
            mask.clear();
            return false;
        }
        CGContextSetAllowsAntialiasing(context, true);
        CGContextSetShouldAntialias(context, true);
        CGContextSetAllowsFontSmoothing(context, false);
        CGContextSetShouldSmoothFonts(context, false);
        CGContextSetAllowsFontSubpixelPositioning(context, true);
        CGContextSetShouldSubpixelPositionFonts(context, true);
        CGContextSetGrayFillColor(context, 1.0, 1.0);
        // y runs up in the context, and its first row in memory is the top:
        // the anchor style.middle down, the line turned about it
        CGContextTranslateCTM(context, width * style.across, height * (1.0 - style.middle));
        CGContextRotateCTM(context, style.turn * M_PI / 180.0);
        CGContextSetTextMatrix(context, CGAffineTransformIdentity);
        CGContextSetTextPosition(context, -line_width * style.align, -(ascent - descent) * 0.5);
        CTLineDraw(line, context);
        CGContextFlush(context);
        if (drawn)
        {
            *drawn = line_width;
        }
        return true;
    }

    bool twelveHourClock()
    {
        // the hour as the Mac's own clock writes it: "h a" on a 12-hour clock, "HH" on a 24-hour one
        Held<CFLocaleRef> locale(CFLocaleCopyCurrent());
        Held<CFStringRef> hour(locale ? CFDateFormatterCreateDateFormatFromTemplate(nullptr, CFSTR("j"), 0, locale) : nullptr);
        return hour && CFStringFind(hour, CFSTR("a"), 0).location != kCFNotFound;
    }
}
