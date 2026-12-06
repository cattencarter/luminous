/**
 * @file luminousprintframes.h
 * @brief The print frames a render can be laid in (Print frame, on the
 * Render and Portraits tabs): Insta print, Slide, Film strip, Photo booth, Cabinet card and
 * Camcorder, each its own measure, shape and painter, and the one composite
 * that lays any of them round the finished picture.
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
#ifndef LUMINOUS_PRINT_FRAMES_H
#define LUMINOUS_PRINT_FRAMES_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/**
 * A render with a frame chosen (LuminousPrintFrame) is laid in it once every
 * effect is on the picture, on the CPU, before it is kept, shown or written:
 * LuminousHDRSnapshot asks layout() for the whole's size, makes a picture of
 * that size and has compose...() fill it. Each frame says
 * - its measure: the whole's size for a picture's, and where the picture lies
 *   in it (layout);
 * - the shape it gives the picture, if any (forcedAspect, turns), and how
 *   large the picture may be for the whole to stay within the GPU's largest
 *   texture (fit);
 * - a painter (painter): the colour of every pixel that is not the picture's,
 *   what it does to the picture's own (a shadow, a corner covered), and, for
 *   a shape that is not a rectangle, how much of each pixel it covers.
 * A frame may hold more than one picture (a photo booth's strip: four, one
 * above the other), and lay a picture in more than one place, all of it or
 * a part (a film strip's neighbouring frames: the picture's ends), or lie on
 * the picture itself with no border round it (a camcorder's viewfinder
 * display).
 * Colours are worked out once, in sRGB, and written as eight bits, as a
 * TIFF's values or as an EXR's light, so the frame looks the same in every
 * format. Past a shape's edge a pixel is white, and clear in a PNG
 * (clearOutside). Sizes are parts of the picture's, never finer than a pixel.
 */
namespace LuminousPrintFrames
{
    /// The frames, as LuminousPrintFrame numbers them. 5, 7 and 8, and 10
    /// and up, are no frame's: a saved one lays none (built).
    enum EFrame : uint32_t
    {
        NONE = 0,
        INSTA_PRINT = 1,
        SLIDE = 2,
        FILM_STRIP = 3,
        PHOTO_BOOTH = 4,
        CABINET_CARD = 6,
        CAMCORDER = 9,
        FRAME_COUNT = 10
    };

    /// The frame's name, as the Print frame menu lists it; "None" for a number
    /// no frame has.
    const char* name(uint32_t frame);
    /// Whether the number is a frame's; one that is not (none, 5, 7, 8, 10
    /// and up) lays nothing round the picture.
    bool built(uint32_t frame);
    /// Whether it writes the user's line of text (LuminousInstaPrintText).
    bool writesText(uint32_t frame);
    /// The shape it gives the picture, width over height, lying (at least 1):
    /// 0 where the picture keeps the user's shape.
    float forcedAspect(uint32_t frame);
    /// Whether its forced shape may stand as well as lie (a slide, a film
    /// strip, a photo booth's frames); Insta print's square does not turn.
    bool turns(uint32_t frame);
    /// How many pictures it holds: a photo booth's strip four, every other
    /// frame one.
    uint32_t pictures(uint32_t frame);

    /// One picture's place in the whole, in pixels, rows counted from the top:
    /// all of the picture shown (pic_w x pic_h), or a part of it.
    struct Place
    {
        uint32_t picture = 0;   ///< which of the pictures given (a photo booth's: 0 to 3)
        uint32_t x = 0;         ///< its top left corner
        uint32_t y = 0;
        uint32_t w = 0;         ///< its size: 0 for all of the picture shown (pic_w x pic_h)
        uint32_t h = 0;
        uint32_t from_x = 0;    ///< the part it shows: its top left corner in the picture shown
        uint32_t from_y = 0;
    };

    /// Where the pictures lie in their frame, in pixels, rows counted from the
    /// top. The picture shown is pic_w x pic_h, taken from the same place in
    /// each picture given; a place shows all of it or a part.
    struct Layout
    {
        uint32_t width = 0;     ///< the whole, frame and picture
        uint32_t height = 0;
        uint32_t x = 0;         ///< the first picture's top left corner in the whole
        uint32_t y = 0;
        uint32_t pic_w = 0;     ///< the picture shown: the one given, or its middle in the frame's shape
        uint32_t pic_h = 0;
        uint32_t crop_x = 0;    ///< where that middle starts in the picture given
        uint32_t crop_y = 0;
        uint64_t text_bytes = 0; ///< the most its text's masks take
        bool shaped = false;    ///< not a rectangle: a PNG is clear past its shape
        uint32_t pictures = 1;  ///< how many pictures it takes
        std::vector<Place> places; ///< where each lies, the first at (x, y); one at least, each its size given
    };

    /// The frame round a picture of w x h. Without a frame (none, or a
    /// number no frame has), the picture alone.
    Layout layout(uint32_t frame, uint32_t w, uint32_t h);

    /// w x h made no larger than it is, in its own shape, for each side of
    /// the frame round it to be within most pixels.
    void fit(uint32_t frame, uint32_t& w, uint32_t& h, uint32_t most);

    /// A frame laid round one picture: made once a render (it draws the text),
    /// asked for each row of the whole. Its answers are the same from any
    /// thread.
    class Painter
    {
    public:
        explicit Painter(const Layout& layout);
        virtual ~Painter() = default;
        const Layout& layout() const { return mLayout; }
        /// Row y of the whole (from the top): the colour of each pixel that is
        /// not the picture's, sRGB 0 to 1, three to a pixel, into rgb (the
        /// whole's width; the pictures' pixels need not be filled). Where the
        /// frame's shape covers a pixel only in part (coverage), its colour is
        /// mixed with white in that proportion.
        virtual void paintRow(uint32_t y, float* rgb) const = 0;
        /// Row y of the picture at place (from the place's top): what the
        /// frame does to its own pixels from to to (at most the place's
        /// width, x from the place's left): shade[x] multiplies
        /// the pixel's light (1 not at all), then cover[x] of it (0 none) is
        /// the frame's colour over[3 x] (sRGB), mixed in light. False:
        /// nothing in the row.
        virtual bool pictureRow(uint32_t place, uint32_t y, uint32_t& from, uint32_t& to, float* shade, float* cover,
                                float* over) const
        {
            return false;
        }
        /// How much of pixel (x, y) of the whole (y from the top) lies inside
        /// its shape, 0 to 1; asked only within shapeReach() of the whole's
        /// edges.
        virtual float coverage(uint32_t x, uint32_t y) const { return 1.f; }
        /// How far in from the whole's edges its shape can leave a pixel less
        /// than covered: 0 for a rectangle.
        virtual uint32_t shapeReach() const { return 0; }

    protected:
        Layout mLayout;
    };

    /// The frame's painter for a picture of w x h, with the user's line of
    /// text and the handwriting face asked for (LuminousInstaPrintFont); null
    /// without a frame. when: the moment a camcorder's display shows (its
    /// date, time and counter), seconds since 1970, read in the Mac's own
    /// time zone; 0 for now, as the picture is made.
    std::unique_ptr<Painter> painter(uint32_t frame, uint32_t w, uint32_t h, const std::string& text,
                                     const std::string& hand_font, int64_t when = 0);

    /// The whole round eight-bit pictures (the layout's pictures of them, each
    /// src_w wide, c components, 3 or 4, bottom row first as images are) into
    /// dst, the layout's width x height with c components, bottom row first.
    /// False when there is no memory for its rows.
    bool composeEightBit(const Painter& painter, const uint8_t* const* pictures, uint32_t src_w, int c, uint8_t* dst);
    /// The same round one picture: a frame of several takes it for each.
    bool composeEightBit(const Painter& painter, const uint8_t* src, uint32_t src_w, int c, uint8_t* dst);
    /// The whole round TIFF's or EXR's pictures (RGB floats, src_w wide, top
    /// row first) into dst, the layout's width x height, RGB, top row first.
    /// light_scale: an EXR's, what its light is multiplied by when written,
    /// the frame then light divided by it; 0 for a TIFF's finished values.
    /// False when there is no memory for its rows.
    bool composeFloat(const Painter& painter, const float* const* pictures, uint32_t src_w, float light_scale, float* dst);
    /// The same round one picture.
    bool composeFloat(const Painter& painter, const float* src, uint32_t src_w, float light_scale, float* dst);
    /// A PNG's copy of a composed eight-bit whole (c components, bottom row
    /// first) into dst, RGBA: clear past the frame's shape, its own colour
    /// where the edge crosses a pixel (the white mixed in there taken back
    /// out).
    void clearOutside(const Painter& painter, const uint8_t* src, int c, uint8_t* dst);
    /// The same copy for the picture panel, whose texture is drawn blended
    /// over what is behind it: each colour multiplied by its alpha
    /// (premultiplied), so that the texture's filtering and smaller mip
    /// levels mix the shape's edge with what is behind it, not with the black
    /// of the clear pixels. Its alpha is clearOutside's, its colour the PNG's
    /// times it.
    void clearShown(const Painter& painter, const uint8_t* src, int c, uint8_t* dst);
}

#endif // LUMINOUS_PRINT_FRAMES_H
