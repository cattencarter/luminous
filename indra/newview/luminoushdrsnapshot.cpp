/**
 * @file luminoushdrsnapshot.cpp
 * @brief Snapshots with more than eight bits: the light as OpenEXR, the
 * finished picture as 16-bit TIFF.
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

#include "luminoushdrsnapshot.h"

#include "llagent.h"
#include "llappviewer.h"
#include "llcallbacklist.h"
#include "lltexturefetch.h"
#include "lldir.h"
#include "llfile.h"
#include "llfilepicker.h"
#include "llimage.h"
#include "llimagegl.h"
#include "llimagebmp.h"
#include "llimagejpeg.h"
#include "llimagepng.h"
#include "llnotificationsutil.h"
#include "llrendertarget.h"
#include "llrhimetal.h"
#include "lluictrl.h"
#include "llviewercontrol.h"
#include "llviewermenufile.h"
#include "llviewercamera.h"
#include "llviewerdisplay.h"
#include "llviewershadermgr.h"
#include "llviewerwindow.h"
#include "luminousprintframes.h"
#include "luminousphotomode.h"
#include "luminousmetal.h"
#include "luminousmetalrender.h"
#include "luminousmetalrt.h"
#include "luminousrtlife.h"
#include "luminousfloater.h"
#include "llmotioncontroller.h"
#include "llcharacter.h"
#include "llheadrotmotion.h"
#include "llwindow.h"
#include "pipeline.h"
#include "rlvactions.h"
#include "fsfloaterprimfeed.h"
#include "llfloaterflickr.h"
#include "llfloaterreg.h"
#include "llfloatersnapshot.h"
#include "llsidetraypanelcontainer.h"
#include "llsnapshotlivepreview.h"
#include "llmeshrepository.h"
#include "llvoavatar.h"
#include "llvovolume.h"
#include "llstartup.h"
#include "llviewertexture.h"
#include "llviewertexturelist.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <functional>
#include <glm/gtc/type_ptr.hpp>
#include <new>
#include <system_error>
#if LL_DARWIN
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

extern bool gHiDPISupport;

extern bool gSnapshot; // llviewerdisplay.cpp: a snapshot's frame

namespace
{
    /// A piece of a traced render for LuminousRT::Life: its frame's origin in the whole frame (its core at x0, y0 less
    /// the overlap ov; render pixels counted from the bottom left, as the frame's own) and the whole render's ray core
    /// cut to the piece's core and overlap, in the piece's frame pixels (empty when they do not meet).
    LuminousRT::Life::Piece rayPiece(U32 index, U32 count, U32 x0, U32 y0, U32 cw, U32 ch, U32 ov, U32 whole_w, U32 whole_h,
                                     const LuminousRT::Life::Core& whole_core)
    {
        LuminousRT::Life::Piece piece;
        piece.index = index;
        piece.count = count;
        piece.originX = (S32)x0 - (S32)ov;
        piece.originY = (S32)y0 - (S32)ov;
        piece.wholeW = whole_w;
        piece.wholeH = whole_h;
        const S64 left = llmax((S64)whole_core.x0, (S64)piece.originX);
        const S64 right = llmin((S64)whole_core.x0 + whole_core.w, (S64)x0 + cw + ov);
        const S64 bottom = llmax((S64)whole_core.y0, (S64)piece.originY);
        const S64 top = llmin((S64)whole_core.y0 + whole_core.h, (S64)y0 + ch + ov);
        if (right > left && top > bottom)
        {
            piece.core = { (U32)(left - piece.originX), (U32)(bottom - piece.originY), (U32)(right - left),
                           (U32)(top - bottom) };
        }
        return piece;
    }

    /// Traced reflections switched on (LuminousRTReflections): only then do a render's note and log carry their parts.
    bool rtOption()
    {
        static LLCachedControl<bool> option(gSavedSettings, "LuminousRTReflections", false);
        return option;
    }

    /// With traced reflections on, the render's note gains the sizing's paragraphs after what it shows already (the
    /// traced reflections' own, said while the scene was prepared), unless it shows them already; with them off the
    /// sizing's note replaces it.
    void addNote(const std::string& text)
    {
        const std::string shown = rtOption() ? LuminousPictureView::note() : std::string();
        const bool held = !shown.empty() && shown.find(text) != std::string::npos;
        LuminousPictureView::setNote(shown.empty() ? text : (held ? shown : shown + "\n" + text));
    }
}

namespace LuminousHDRSnapshot
{
    namespace
    {
        // A frame read back from the GPU: RGB floats, bottom row first, as
        // OpenGL gives them.
        struct Frame
        {
            U32 width = 0;
            U32 height = 0;
            std::vector<F32> rgb;
        };

        // Set while rawSnapshot renders; capture() reads each frame as it is
        // drawn and adds it to the sum.
        bool sArmed = false;
        EFormat sFormat = EXR;
        Frame sFrame;          // the sum of the frames captured so far
        S32 sFrameCount = 0;

        // Frames averaged as light: each frame, just before tonemapping, is
        // added at 1 / frames into a float target, and the last frame's is
        // replaced by the sum, so the picture is tonemapped (and read) once,
        // from the average, as a camera would. In a sum of finished pictures
        // a light brighter than white is already cut to white, and an
        // average of frames seen through different points of the lens loses
        // the brightness that opens highlights into discs.
        bool sAverage = false;
        S32 sAverageFrame = 0;
        S32 sAverageFrames = 0;
        LLRenderTarget sAverageTarget;

        // False if it could not: then the frames are captured and summed one
        // by one.
        bool averageFrame(LLRenderTarget* hdr_screen)
        {
            if (LuminousMetal::metal())
            {
                // The render group's native pass adds the frame into the same
                // float target, of the same format as below, and writes the
                // sum back into the frame in the last.
                const U32 w = hdr_screen->getWidth();
                const U32 h = hdr_screen->getHeight();
                if (sAverageTarget.getWidth() != w || sAverageTarget.getHeight() != h)
                {
                    sAverageTarget.release();
                    static LLCachedControl<bool> float32(gSavedSettings, "LuminousSnapshotAverageFloat32", false);
                    const U32 format = eightBit(sFormat) && !float32() ? GL_RGBA16F : GL_RGBA32F;
                    if (!sAverageTarget.allocate(w, h, format))
                    {
                        sAverageTarget.release();
                        return false;
                    }
                }
                LuminousMetal::PassTargets targets;
                targets.frame = hdr_screen;
                targets.other = &sAverageTarget;
                return LuminousMetal::drawNative(LuminousMetal::Pass::AverageFrames, targets);
            }
            LLGLSLShader& shader = gLuminousAverageProgram;
            if (!shader.isComplete())
            {
                return false;
            }
            const U32 w = hdr_screen->getWidth();
            const U32 h = hdr_screen->getHeight();
            if (sAverageTarget.getWidth() != w || sAverageTarget.getHeight() != h)
            {
                sAverageTarget.release();
                // 32-bit float: a sixteen-bit TIFF needs more than half
                // float's eleven bits, summed over up to 64 frames, and an
                // EXR keeps the light for grading. An eight-bit picture is
                // summed in half float, 8 bytes a pixel less (150 MB at twice
                // a 2560-wide window): 16 frames' rounding stays under half
                // an 8-bit step (LuminousSnapshotAverageFloat32 to compare).
                static LLCachedControl<bool> float32(gSavedSettings, "LuminousSnapshotAverageFloat32", false);
                const U32 format = eightBit(sFormat) && !float32() ? GL_RGBA16F : GL_RGBA32F;
                if (!sAverageTarget.allocate(w, h, format))
                {
                    sAverageTarget.release();
                    return false;
                }
            }
            static LLStaticHashedString s_scale("luminous_scale");
            LLGLDisable depth(GL_DEPTH_TEST);
            sAverageTarget.bindTarget();
            if (sAverageFrame == 0)
            {
                GLfloat was[4];
                glGetFloatv(GL_COLOR_CLEAR_VALUE, was);
                glClearColor(0.f, 0.f, 0.f, 0.f);
                sAverageTarget.clear();
                glClearColor(was[0], was[1], was[2], was[3]);
            }
            {
                LLGLEnable blend(GL_BLEND);
                gGL.blendFunc(LLRender::BF_ONE, LLRender::BF_ONE);
                shader.bind();
                shader.bindTexture(LLShaderMgr::DEFERRED_DIFFUSE, hdr_screen, false, LLTexUnit::TFO_POINT);
                shader.uniform1f(s_scale, 1.f / (F32)llmax(sAverageFrames, 1));
                gPipeline.mScreenTriangleVB->setBuffer();
                gPipeline.mScreenTriangleVB->drawArrays(LLRender::TRIANGLES, 0, 3);
                shader.unbind();
            }
            sAverageTarget.flush();
            if (sAverageFrame >= sAverageFrames - 1)
            {
                LLGLDisable blend(GL_BLEND);
                hdr_screen->bindTarget();
                // Colour only: the frame's alpha is read further on, and
                // written as 1 it makes the picture many times too bright.
                gGL.setColorMask(true, false);
                shader.bind();
                shader.bindTexture(LLShaderMgr::DEFERRED_DIFFUSE, &sAverageTarget, false, LLTexUnit::TFO_POINT);
                shader.uniform1f(s_scale, 1.f);
                gPipeline.mScreenTriangleVB->setBuffer();
                gPipeline.mScreenTriangleVB->drawArrays(LLRender::TRIANGLES, 0, 3);
                shader.unbind();
                gGL.setColorMask(true, true);
                hdr_screen->flush();
            }
            gGL.setSceneBlendType(LLRender::BT_ALPHA);
            return true;
        }

        // Adds one frame to the sum.
        void accumulate(Frame& one)
        {
            if (sFrame.rgb.empty() || sFrame.width != one.width || sFrame.height != one.height)
            {
                sFrame = std::move(one);
                sFrameCount = 1;
                return;
            }
            for (size_t i = 0; i < sFrame.rgb.size(); ++i)
            {
                sFrame.rgb[i] += one.rgb[i];
            }
            ++sFrameCount;
        }
        std::string sCaptureError;

        bool readFrame(LLRenderTarget* target, Frame& frame)
        {
            frame.width = target->getWidth();
            frame.height = target->getHeight();
            try
            {
                frame.rgb.assign((size_t)frame.width * frame.height * 3, 0.f);
            }
            catch (const std::bad_alloc&)
            {
                frame.rgb.clear();
                return false;
            }
            // Rows of RGB floats are whole multiples of any pack alignment, so
            // the viewer's own (1, from LLRender::init) is left as it is.
            target->bindTarget();
            glReadPixels(0, 0, frame.width, frame.height, GL_RGB, GL_FLOAT, frame.rgb.data());
            target->flush();
            return true;
        }

        // Round-to-nearest-even float to IEEE half, clamped to half's finite
        // range: a highlight brighter than 65504 stays the brightest white
        // rather than becoming infinity.
        U16 toHalf(F32 value)
        {
            if (!(value >= 0.f))
            {
                value = 0.f; // negative and NaN
            }
            value = llmin(value, 65504.f);
            U32 bits;
            memcpy(&bits, &value, sizeof(bits));
            S32 exponent = (S32)((bits >> 23) & 0xff) - 127 + 15;
            U32 mantissa = bits & 0x7fffff;
            if (exponent <= 0)
            {
                if (exponent < -10)
                {
                    return 0;
                }
                mantissa |= 0x800000;
                const U32 shift = (U32)(14 - exponent);
                U32 half = mantissa >> shift;
                const U32 rest = mantissa & ((1u << shift) - 1);
                const U32 midpoint = 1u << (shift - 1);
                if (rest > midpoint || (rest == midpoint && (half & 1)))
                {
                    ++half;
                }
                return (U16)half;
            }
            U32 half = ((U32)exponent << 10) | (mantissa >> 13);
            const U32 rest = mantissa & 0x1fff;
            if (rest > 0x1000 || (rest == 0x1000 && (half & 1)))
            {
                ++half; // a carry into the exponent is still the right value
            }
            return (U16)llmin(half, 0x7bffu);
        }

        // The output, top row first: each pixel the average of the frame's
        // pixels under it, after cropping the frame's centre to the output's
        // shape -- which is what rawSnapshot does when it reads back.
        void reduce(const Frame& frame, U32 render_width, U32 render_height, U32 out_width, U32 out_height,
                    std::vector<F32>& out)
        {
            const F32 ratio = llmin((F32)frame.width / render_width, (F32)frame.height / render_height);
            const F32 crop_w = ratio * render_width;
            const F32 crop_h = ratio * render_height;
            const F32 x0 = ((F32)frame.width - crop_w) * 0.5f;
            const F32 y0 = ((F32)frame.height - crop_h) * 0.5f;
            const F32 sx = crop_w / out_width;
            const F32 sy = crop_h / out_height;

            out.assign((size_t)out_width * out_height * 3, 0.f);
            for (U32 y = 0; y < out_height; ++y)
            {
                const F32 top = y0 + crop_h - y * sy;
                const F32 bottom = top - sy;
                S32 j0 = (S32)ceilf(bottom - 0.5f);
                S32 j1 = (S32)ceilf(top - 0.5f) - 1;
                if (j1 < j0)
                {
                    j0 = j1 = (S32)floorf((top + bottom) * 0.5f);
                }
                j0 = llclamp(j0, 0, (S32)frame.height - 1);
                j1 = llclamp(j1, 0, (S32)frame.height - 1);
                for (U32 x = 0; x < out_width; ++x)
                {
                    const F32 left = x0 + x * sx;
                    const F32 right = left + sx;
                    S32 i0 = (S32)ceilf(left - 0.5f);
                    S32 i1 = (S32)ceilf(right - 0.5f) - 1;
                    if (i1 < i0)
                    {
                        i0 = i1 = (S32)floorf((left + right) * 0.5f);
                    }
                    i0 = llclamp(i0, 0, (S32)frame.width - 1);
                    i1 = llclamp(i1, 0, (S32)frame.width - 1);

                    F32 sum[3] = { 0.f, 0.f, 0.f };
                    for (S32 j = j0; j <= j1; ++j)
                    {
                        const F32* row = &frame.rgb[((size_t)j * frame.width) * 3];
                        for (S32 i = i0; i <= i1; ++i)
                        {
                            for (S32 c = 0; c < 3; ++c)
                            {
                                const F32 v = row[i * 3 + c];
                                sum[c] += std::isfinite(v) ? v : 0.f;
                            }
                        }
                    }
                    const F32 n = (F32)((j1 - j0 + 1) * (i1 - i0 + 1));
                    F32* px = &out[((size_t)y * out_width + x) * 3];
                    for (S32 c = 0; c < 3; ++c)
                    {
                        px[c] = sum[c] / n;
                    }
                }
            }
        }

        template <typename T>
        void put(std::string& buffer, T value)
        {
            buffer.append(reinterpret_cast<const char*>(&value), sizeof(T)); // little-endian, as both formats here are
        }

        void putAttribute(std::string& header, const char* name, const char* type, const std::string& value)
        {
            header.append(name).push_back('\0');
            header.append(type).push_back('\0');
            put<S32>(header, (S32)value.size());
            header.append(value);
        }

        // OpenEXR, single part, scan lines, no compression, half-float B, G, R
        // (channels in alphabetical order, as the format wants). With no
        // chromaticities attribute the primaries are Rec. 709 with a D65 white
        // -- the viewer's linear sRGB.
        bool writeEXR(const std::string& path, U32 width, U32 height, const std::vector<F32>& rgb, F32 scale)
        {
            std::string header;
            put<S32>(header, 20000630);
            put<S32>(header, 2);

            std::string channels;
            for (const char* name : { "B", "G", "R" })
            {
                channels.append(name).push_back('\0');
                put<S32>(channels, 1); // HALF
                put<U8>(channels, 0);  // pLinear
                put<U8>(channels, 0);
                put<U8>(channels, 0);
                put<U8>(channels, 0);
                put<S32>(channels, 1); // x sampling
                put<S32>(channels, 1); // y sampling
            }
            channels.push_back('\0');
            putAttribute(header, "channels", "chlist", channels);
            putAttribute(header, "compression", "compression", std::string(1, '\0'));
            std::string box;
            put<S32>(box, 0);
            put<S32>(box, 0);
            put<S32>(box, (S32)width - 1);
            put<S32>(box, (S32)height - 1);
            putAttribute(header, "dataWindow", "box2i", box);
            putAttribute(header, "displayWindow", "box2i", box);
            putAttribute(header, "lineOrder", "lineOrder", std::string(1, '\0'));
            std::string one;
            put<F32>(one, 1.f);
            putAttribute(header, "pixelAspectRatio", "float", one);
            std::string centre;
            put<F32>(centre, 0.f);
            put<F32>(centre, 0.f);
            putAttribute(header, "screenWindowCenter", "v2f", centre);
            putAttribute(header, "screenWindowWidth", "float", one);
            header.push_back('\0');

            const U64 line_bytes = (U64)width * 3 * sizeof(U16);
            const U64 first_line = header.size() + (U64)height * sizeof(U64);
            for (U32 y = 0; y < height; ++y)
            {
                put<U64>(header, first_line + y * (8 + line_bytes));
            }

            LLFILE* file = LLFile::fopen(path, "wb");
            if (!file)
            {
                return false;
            }
            bool ok = fwrite(header.data(), 1, header.size(), file) == header.size();
            std::vector<U16> line((size_t)width * 3);
            for (U32 y = 0; ok && y < height; ++y)
            {
                const F32* row = &rgb[(size_t)y * width * 3];
                for (U32 x = 0; x < width; ++x)
                {
                    line[x] = toHalf(row[x * 3 + 2] * scale);             // B
                    line[width + x] = toHalf(row[x * 3 + 1] * scale);     // G
                    line[2 * width + x] = toHalf(row[x * 3 + 0] * scale); // R
                }
                std::string block;
                put<S32>(block, (S32)y);
                put<S32>(block, (S32)line_bytes);
                ok = fwrite(block.data(), 1, block.size(), file) == block.size()
                  && fwrite(line.data(), 1, line_bytes, file) == line_bytes;
            }
            ok = (fclose(file) == 0) && ok;
            return ok;
        }

        // Baseline TIFF, one strip, uncompressed RGB at sixteen bits a sample.
        bool writeTIFF16(const std::string& path, U32 width, U32 height, const std::vector<F32>& rgb)
        {
            const U32 image_bytes = width * height * 3 * 2;
            const U16 entries = 12;
            const U32 ifd = 8;
            const U32 bits_at = ifd + 2 + entries * 12 + 4;
            const U32 xres_at = bits_at + 6;
            const U32 yres_at = xres_at + 8;
            const U32 image_at = yres_at + 8;

            std::string head;
            head.append("II");
            put<U16>(head, 42);
            put<U32>(head, ifd);
            put<U16>(head, entries);
            auto entry = [&head](U16 tag, U16 type, U32 count, U32 value)
            {
                put<U16>(head, tag);
                put<U16>(head, type);
                put<U32>(head, count);
                if (type == 3 && count == 1)
                {
                    put<U16>(head, (U16)value);
                    put<U16>(head, 0);
                }
                else
                {
                    put<U32>(head, value);
                }
            };
            entry(256, 4, 1, width);          // ImageWidth
            entry(257, 4, 1, height);         // ImageLength
            entry(258, 3, 3, bits_at);        // BitsPerSample 16, 16, 16
            entry(259, 3, 1, 1);              // no compression
            entry(262, 3, 1, 2);              // RGB
            entry(273, 4, 1, image_at);       // StripOffsets
            entry(277, 3, 1, 3);              // SamplesPerPixel
            entry(278, 4, 1, height);         // RowsPerStrip
            entry(279, 4, 1, image_bytes);    // StripByteCounts
            entry(282, 5, 1, xres_at);        // XResolution
            entry(283, 5, 1, yres_at);        // YResolution
            entry(296, 3, 1, 2);              // inches
            put<U32>(head, 0);                // no next directory
            put<U16>(head, 16);
            put<U16>(head, 16);
            put<U16>(head, 16);
            put<U32>(head, 72);
            put<U32>(head, 1);
            put<U32>(head, 72);
            put<U32>(head, 1);

            LLFILE* file = LLFile::fopen(path, "wb");
            if (!file)
            {
                return false;
            }
            bool ok = fwrite(head.data(), 1, head.size(), file) == head.size();
            std::vector<U16> line((size_t)width * 3);
            for (U32 y = 0; ok && y < height; ++y)
            {
                const F32* row = &rgb[(size_t)y * width * 3];
                for (U32 i = 0; i < width * 3; ++i)
                {
                    line[i] = (U16)ll_round(llclamp(row[i], 0.f, 1.f) * 65535.f);
                }
                ok = fwrite(line.data(), 1, line.size() * 2, file) == line.size() * 2;
            }
            ok = (fclose(file) == 0) && ok;
            return ok;
        }

        F32 sExposure = 1.f;

        // Metal: while a render's frames are drawn (frameReadSkipped), and the
        // sizes its frames are read into the picture at (captureMetal).
        bool sRendering = false;
        struct PictureSizes
        {
            U32 render_w = 0;
            U32 render_h = 0;
            U32 picture_w = 0;
            U32 picture_h = 0;
            U32 out_w = 0;
            U32 out_h = 0;
            U32 margin_y = 0;
        };
        PictureSizes sPictureSizes;
        // A render in pieces: the piece being drawn, and the whole frame's
        // culling frustum noted for it (piece(), pieceFrustum()).
        Piece sPiece;
        LLVector3 sPieceFrustum[8];
        bool sPieceFrustumNoted = false;
        // The whole frame's projection and modelview, without jitter or lens
        // shift, as setPerspective noted them in the pieces (column-major).
        F32 sWholeProjection[16] = {};
        F32 sWholeModelview[16] = {};
        bool sWholeViewNoted = false;
        // The whole frame's light and depth, each piece's core stored at its
        // place (takePiece), and where the piece being drawn stores its core:
        // from (from_x, from_y) in the piece, rows bottom first, to (to_x,
        // to_y) in the whole frame.
        // screen: the light, with the depth of deferredScreen (R8, its colour
        // unused) shared; deferredLight: the lens's second target, made only
        // for the finish.
        LLPipeline::RenderTargetPack sWhole;
        bool sFinishing = false;
        // The exposure frame's scene map, which the pieces' screen-space reflections read (wholeSceneMap).
        LLRenderTarget sWholeSceneMap;
        bool sKeepWholeSceneMap = false; // while the exposure's frame is drawn
        bool sWholeSceneMapHeld = false; // a copy of it was drawn into sWholeSceneMap
        // The network's share of a render whose frames hold the main thread (keepCircuits). Every second, or at
        // once, the packets that have come in are read: pings answered, ping answers and acks taken, reliable
        // packets acknowledged, the rest held back until the main loop reads again. Every five seconds, or at once,
        // each circuit sends its own ping. sCircuitsKept: this render did either.
        LLTimer sCircuitPing;
        LLTimer sCircuitService;
        LLTimer sCircuitRender; // since the render began: nothing is done in its first five seconds
        bool sCircuitsKept = false;
        void keepCircuits(bool at_once)
        {
            if (!at_once && sCircuitRender.getElapsedTimeF32() < 5.f)
            {
                return;
            }
            if (gMessageSystem && (at_once || sCircuitService.getElapsedTimeF32() >= 1.f))
            {
                sCircuitService.reset();
                sCircuitsKept = true;
                gMessageSystem->servicePingsAndAcks();
            }
            if (gMessageSystem && (at_once || sCircuitPing.getElapsedTimeF32() >= 5.f))
            {
                sCircuitPing.reset();
                sCircuitsKept = true;
                gMessageSystem->mCircuitInfo.pingAllNow(gMessageSystem);
            }
        }
        // From the exposure's metering to the finish: rawSnapshot reads no frame (frameReadSkipped).
        bool sPiecesDrawing = false;
        struct PieceStore
        {
            U32 piece_w = 0; // the piece's frame
            U32 piece_h = 0;
            U32 from_x = 0;
            U32 from_y = 0;
            U32 to_x = 0;
            U32 to_y = 0;
            U32 width = 0;
            U32 height = 0;
        };
        PieceStore sPieceStore;
        S32 sPiecesStored = 0;
        // Metal: the exposure's part the CPU knows -- RenderExposure and the
        // Look's -- which the metered exposure, read with the frame, multiplies.
        F32 sExposureScale = 1.f;

        // Set while a render from the Render image button is saved into a
        // temporary file: an eight-bit copy of it to show over the viewer,
        // made as the file is written.
        LLPointer<LLImageRaw>* sShow = nullptr;
        // With it, for a frame whose shape is not a rectangle, the frame's
        // painter, kept once the file is written: the picture is shown clear
        // past the shape as its PNG is (shownClear).
        std::unique_ptr<LuminousPrintFrames::Painter>* sShowFrame = nullptr;
        LLPointer<LLImageRaw> shownClear(const LLPointer<LLImageRaw>& shown, const LuminousPrintFrames::Painter& painter);
        // Set while a render from the Render image button runs: its frames
        // report how far it is to the overlay, which draws it at once.
        bool sProgress = false;

        // A photo booth's strip (LuminousPrintFrames::PHOTO_BOOTH): four
        // renders in a row, each picture before the last kept here
        // (takeAndSave), the scene let go on for a moment between them so the
        // pose changes a little (whenSharp), then the strip laid round the
        // four and saved as one picture. A preview, and takePicture, lay the
        // strip round one render four times.
        struct Booth
        {
            bool on = false;                          // four renders being taken
            U32 shot = 0;                             // the one rendering now, from 0
            std::vector<LLPointer<LLImageRaw>> eight; // the pictures before it, eight-bit...
            std::vector<std::vector<F32>> light;      // ...or a TIFF's or EXR's (RGB floats, top row first)
            std::vector<U32> sizes;                   // the floats' width and height, two to a picture
            std::vector<F32> scales;                  // an EXR's: what each one's light is multiplied by when written
        };
        Booth sBooth;
        // How long the scene goes on between a photo booth's pictures, in seconds.
        constexpr F32 BOOTH_BREATH = 1.5f;

        U32 boothShots()
        {
            return LuminousPrintFrames::pictures(LuminousPrintFrames::PHOTO_BOOTH);
        }

        // A photo booth's picture kept and the next still to come.
        bool boothWaiting()
        {
            return sBooth.on && sBooth.shot > 0 && sBooth.shot < boothShots();
        }

        // How far a render is, on the overlay: during a photo booth's strip, how far the four are.
        void showProgress(F32 fraction, const std::string& text, bool draw_now)
        {
            if (sBooth.on && fraction >= 0.f)
            {
                LuminousPictureView::setProgress(((F32)sBooth.shot + fraction) / (F32)boothShots(),
                                                 llformat("Picture %u of %u: ", sBooth.shot + 1, boothShots()) + text, draw_now);
                return;
            }
            LuminousPictureView::setProgress(fraction, text, draw_now);
        }
        // A preview renders (renderPreview), and its moment held after it
        // while its overlay shows: the playback speed to give back.
        bool sPreview = false;
        bool sShapedRender = false; // a render in a shape other than the window's (shapedRender)
        // A render past the limit larger than the window, stopped for memory
        // (takeAndSave), and the render again at the window's size (saveTo).
        bool sSwapStoppedLarge = false;
        bool sWindowSizeOnly = false;
        bool sPreviewHold = false;
        F32 sPreviewHeldFactor = 1.f;

        // How a render is shown: only saved (asked for with a path: LEAP,
        // Phototools' buttons); saved to disk with the overlay's progress
        // (Render to disk); or kept in a temporary file and shown when done,
        // to download or send on.
        enum EShow { SAVE_ONLY, TO_DISK, TEMPORARY };

        const char* extensionOf(EFormat format)
        {
            return format == EXR ? "exr" : format == TIFF16 ? "tif" : format == JPEG8 ? "jpg" : format == BMP8 ? "bmp" : "png";
        }

        std::string defaultName(EFormat format)
        {
            char stamp[32];
            time_t now = time(nullptr);
            strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", localtime(&now));
            return std::string("Luminous_") + stamp + "." + extensionOf(format);
        }

        void report(const std::string& message)
        {
            LL_INFOS("LuminousHDRSnapshot") << message << LL_ENDL;
            LLNotificationsUtil::add("SystemMessageTip", LLSD().with("MESSAGE", message));
        }

        bool saveTo(EFormat format, const std::string& path, EShow show)
        {
            std::string error;
            LLPointer<LLImageRaw> shown;
            std::unique_ptr<LuminousPrintFrames::Painter> shown_frame;
            sShow = show == TEMPORARY ? &shown : nullptr;
            sShowFrame = show == TEMPORARY ? &shown_frame : nullptr;
            sProgress = show != SAVE_ONLY;
            sSwapStoppedLarge = false;
            // a photo booth's picture is kept (its count goes up) or is the last, made into the strip (it does not)
            const U32 booth_shot = sBooth.shot;
            // a Render image with traced reflections asked for (never with the option off)
            const bool rt_wanted = LuminousRT::Life::wanted();
            bool saved = takeAndSave(format, path, error);
            if (!saved && sSwapStoppedLarge)
            {
                // Too large for what macOS could give after all: once more
                // at the window's size.
                LL_INFOS("LuminousHDRSnapshot") << "Rendering again at the window's size" << LL_ENDL;
                sSwapStoppedLarge = false;
                sWindowSizeOnly = true;
                error.clear();
                // drawn untraced, and said so as for any render without them
                if (rt_wanted)
                {
                    LuminousRT::Life::retryUntraced("it is rendered again at the window's size");
                }
                saved = takeAndSave(format, path, error);
                sWindowSizeOnly = false;
            }
            if (sProgress)
            {
                LuminousPictureView::pollStop(); // clicks made while it saved: dropped
            }
            sShow = nullptr;
            sShowFrame = nullptr;
            sProgress = false;
            if (saved && boothWaiting() && sBooth.shot != booth_shot)
            {
                // a photo booth's picture, kept for its strip: the next follows after a moment (whenSharp)
                return true;
            }
            sBooth = Booth(); // the strip saved, or not: the pictures kept for it go
            if (!saved)
            {
                const bool stopped = show != SAVE_ONLY && LuminousPictureView::stopAsked();
                if (show != SAVE_ONLY)
                {
                    LuminousPictureView::endRender();
                }
                if (show == TEMPORARY && LLFile::isfile(path)) // a stop leaves none
                {
                    LLFile::remove(path);
                }
                if (!stopped && show != SAVE_ONLY) // stopped: the overlay going is answer enough
                {
                    // A window over the viewer: a line in nearby chat would
                    // be hidden behind the overlay as it closes
                    LL_INFOS("LuminousHDRSnapshot") << "Could not save the render: " << error << LL_ENDL;
                    LLNotificationsUtil::add("GenericAlert", LLSD().with("MESSAGE", "Could not finish the render: " + error));
                }
                else if (!stopped)
                {
                    report("Could not save the snapshot: " + error);
                }
                return false;
            }
            if (show == TEMPORARY)
            {
                // Shown over the viewer, to download or send on; the file is
                // removed when the overlay closes. A frame whose shape is not
                // a rectangle (rounded corners) shows clear past it, as its
                // PNG is, the overlay behind its corners; what is sent on from
                // there is the picture itself, white past the shape.
                const LLPointer<LLImageRaw> clear = shown_frame ? shownClear(shown, *shown_frame) : LLPointer<LLImageRaw>();
                shown_frame.reset();
                LuminousPictureView::showResult(shown, path, true, format == EXR, clear);
                return true;
            }
            if (show == TO_DISK)
            {
                LuminousPictureView::endRender();
            }
            report("Saved " + path);
            // In its default app as well, if asked for.
            static LLCachedControl<bool> open(gSavedSettings, "LuminousSnapshotOpen", false);
            if (open && gViewerWindow && gViewerWindow->getWindow())
            {
                gViewerWindow->getWindow()->openFile(path);
            }
            return true;
        }

        bool sWaiting = false;
        bool sFullTextures = false;
        bool sMakingRoom = false; // a render lets textures out of view go before it begins (whenSharp)

        // Every snapshot says first that it will take a while, and waits a
        // moment so that the notice is drawn before the viewer pauses to
        // render. With LuminousSnapshotFullTextures -- "Full detail" -- the
        // textures on screen load as finely as the picture needs
        // (fullDetailAreaScale; every texture at full size would run out of
        // memory in a busy region), objects and avatars are drawn at their
        // highest detail however far off (the LOD factors at their maxima,
        // for the shot only), and the shot waits -- three seconds at least,
        // thirty at most -- until neither textures nor meshes have been
        // loading for one, or until what loads would leave the render no
        // room at its size: then the loading ends, the detail factors go
        // back, textures are weighed again as for making room, and the
        // render takes what has loaded. A render already short of room at
        // its start leaves Full detail out.
        // Meanwhile the reflection probes, which update one at a time every
        // frame, take in the new detail.
        void whenSharp(std::function<void()> act, bool overlay, std::function<void()> on_stop = nullptr);

        // The viewer's memory as macOS counts it, what macOS could still
        // give it, and its memory pressure (below).
        U64 footprintBytes();
        U64 availableBytes();
        S32 memoryPressure();
        // What a render may let the viewer reach, and the least a render at
        // the Render tab's size (or at a scale given) takes above the scene
        // (below).
        U64 memoryLimitFor(U64 footprint, U64 available);
        U64 roomNeededBytes(U32 scale = 0, bool pieces = false);
        // A render in pieces (below): whether it can be, and the most it takes.
        bool piecesPossible(EFormat format, S32 frames);
        U64 piecesNeedBytes(U32 render_w, U32 render_h, U32 picture_h, U32 out_w, U32 out_h, U32 tiles, F64 bytes_a_pixel,
                            S64 shadow_bytes, EFormat format, U64 rt_pixel_bytes = 0, U64 rt_fixed_bytes = 0,
                            U64* rt_bytes = nullptr);
        // What Insta print adds to a picture of that size (below).
        U64 printBytes(U32 out_w, U32 out_h, EFormat format);
        bool lacksRoom(U64 footprint);
        // What a memory message suggests besides the Render tab.
        const char* const QUIT_OTHER_APPS =
            " Quitting apps you are not using frees memory for it: right-click each in the Dock and choose Quit"
            " (Preview with large pictures open can hold a lot).";
        U64 footprintMB()
        {
            return footprintBytes() / (1024 * 1024);
        }

        // Meshes being fetched or decoded: headers, levels of detail, the
        // queue not yet sent.
        bool meshesLoading()
        {
            if (LLMeshRepoThread::sActiveHeaderRequests > 0 || LLMeshRepoThread::sActiveLODRequests > 0
                || LLMeshRepository::sLODProcessing > 0)
            {
                return true;
            }
            LLMutexLock lock(gMeshRepo.mMeshMutex);
            if (!gMeshRepo.mPendingRequests.empty())
            {
                return true;
            }
            for (const auto& loading : gMeshRepo.mLoadingMeshes)
            {
                if (!loading.empty())
                {
                    return true;
                }
            }
            return false;
        }

        // Animations held still or let go again: avatars' and the motion
        // controller's time, as the Playback speed setting sets it.
        void setAnimationTime(F32 factor)
        {
            LLMotionController::setCurrentTimeFactor(factor);
            for (LLCharacter* character : LLCharacter::sInstances)
            {
                character->setAnimTimeFactor(factor);
            }
        }

        void saveWhenSharp(EFormat format, const std::string& path, EShow show)
        {
            if (show == SAVE_ONLY)
            {
                whenSharp([format, path, show]() { saveTo(format, path, show); }, false);
                return;
            }
            if (sWaiting)
            {
                report("A snapshot is already being taken.");
                return;
            }
            // The moment of the click is the one rendered, as a camera's: every
            // animation held from now until the render is done, so the still
            // shown meanwhile and the picture show the same pose. A render
            // from a preview's overlay takes over the preview's hold: the
            // same moment, and the playback speed it found.
            const bool preview = sPreview;
            const F32 time_factor = sPreviewHold ? sPreviewHeldFactor : LLMotionController::getCurrentTimeFactor();
            sPreviewHold = false;
            setAnimationTime(0.f);
            LuminousPictureView::beginRender(); // the world frozen, how far it is
            whenSharp([format, path, show, time_factor, preview]()
            {
                struct LetGo
                {
                    F32 factor;
                    bool keep;
                    ~LetGo() { if (!keep) setAnimationTime(factor); }
                } let_go{ time_factor, false };
                struct EndPreview
                {
                    bool on;
                    ~EndPreview() { if (on) sPreview = false; }
                } end_preview{ preview };
                if (saveTo(format, path, show) && preview)
                {
                    // held while the preview shows, for its Render
                    let_go.keep = true;
                    sPreviewHold = true;
                    sPreviewHeldFactor = time_factor;
                }
            }, true,
            [time_factor, preview]() // stopped before it rendered
            {
                setAnimationTime(time_factor);
                if (preview)
                {
                    sPreview = false;
                }
            });
        }

        void whenSharp(std::function<void()> act, bool overlay, std::function<void()> on_stop)
        {
            static LLCachedControl<bool> full(gSavedSettings, "LuminousSnapshotFullTextures", false);
            static LLCachedControl<U32> frames(gSavedSettings, "LuminousSnapshotFrames", 16);
            if (sWaiting)
            {
                report("A snapshot is already being taken.");
                return;
            }
            sWaiting = true;
            // Traced reflections' wait: a wide cull round the camera, textures near it loaded as if on screen (a
            // Render image only; nothing with the option off)
            if (overlay && !sPreview)
            {
                LuminousRT::Life::beginWait();
            }
            // A photo booth's strip takes four renders, a moment apart (below)
            sBooth = Booth();
            sBooth.on = printFrame() == LuminousPrintFrames::PHOTO_BOOTH && !sPreview;
            // A render short of room at its size lets textures out of view go
            // first: the discard bias at ROOM_BIAS -- which leaves what is on
            // screen as it is -- and every texture weighed again at once, then
            // a few seconds while the memory falls, before the size is chosen
            // (takeAndSave). A preview renders at the window's size as it is.
            const U64 footprint_asked = footprintBytes();
            bool making_room = !sPreview && lacksRoom(footprint_asked);
            if (making_room)
            {
                sMakingRoom = true;
                LLViewerTexture::sDesiredDiscardBias = llmax(LLViewerTexture::sDesiredDiscardBias, ROOM_BIAS);
                for (auto& image : gTextureList)
                {
                    gTextureList.updateImageDecodePriority(image, false);
                }
                LL_INFOS("LuminousHDRSnapshot") << "Making room for the render: the viewer at " << footprint_asked / (1024 * 1024)
                    << " MB of " << memoryLimitFor(footprint_asked, availableBytes()) / (1024 * 1024) << " MB allowed, the render needs about "
                    << roomNeededBytes() / (1024 * 1024) << " MB" << LL_ENDL;
                if (overlay)
                {
                    LuminousPictureView::setProgress(-1.f, "Making room: letting go of what the picture does not show...", false);
                }
            }
            U64 lowest = footprint_asked;
            U64 room_from = footprint_asked;
            LLTimer room_time;
            LLTimer falling;
            LLTimer room_check;
            bool full_cut = false; // Full detail ended early to keep the render's room
            // A preview takes the textures as they are, and so does a render
            // already short of room: Full detail would load more into memory
            // the render needs.
            const bool use_full = full && !sPreview && !making_room;
            if (full && !sPreview && making_room)
            {
                report("Full detail is left out of this render: there is no room for it here, so the render takes the scene as it is.");
            }
            sFullTextures = use_full;
            // Every avatar's gaze held from now to the end: Second Life's own
            // glances aside and blinks would otherwise be in one picture in a
            // few.
            LLEyeMotion::sHoldGaze = true;
            // Highest detail for the shot: the LOD factors as their settings'
            // handlers set them, put back after (LLViewerControl's handlers
            // for RenderVolumeLODFactor and RenderAvatarLODFactor).
            const F32 volume_lod = LLVOVolume::sLODFactor;
            const F32 volume_distance = LLVOVolume::sDistanceFactor;
            const F32 avatar_lod = LLVOAvatar::sLODFactor;
            if (use_full)
            {
                LLVOVolume::sLODFactor = MAX_LOD_FACTOR;
                LLVOVolume::sDistanceFactor = 1.f - LLVOVolume::sLODFactor * 0.1f;
                LLVOAvatar::sLODFactor = MAX_AVATAR_LOD_FACTOR;
            }
            if (!overlay) // the overlay says how far it is instead
            {
                report(use_full ? "Taking the snapshot: loading everything in full detail first. This takes several seconds, and the viewer pauses while it renders."
                            : (frames() > 1 ? "Taking the snapshot. This takes a few seconds, and the viewer pauses while it renders."
                                            : "Taking the snapshot..."));
            }
            else if (use_full && !making_room)
            {
                LuminousPictureView::setProgress(-1.f, "Loading everything in full detail...", false);
            }
            const bool wait_for_textures = use_full;
            const U64 start_mb = footprintMB();
            LLTimer started;
            LLTimer quiet;
            // A photo booth's strip: between its pictures the scene goes on
            // for BOOTH_BREATH seconds -- a paused scene let go for the moment
            // (LuminousPhotoMode::letSceneGo), the overlay's renders' held
            // animations at their speed again -- so the pose changes a little;
            // then all is held again and the next is rendered.
            bool breathing = false;
            LLTimer breath;
            bool rt_note = false; // the overlay said the traced scene is loading
            doOnIdleRepeating([=]() mutable
            {
                // Not begun at all after a quit or a teleport during the wait:
                // it would draw the teleport screen, or hold up the logout.
                const bool quitting = LLApp::isExiting() || LLAppViewer::instance()->logoutRequestSent();
                const bool moving = gAgent.getTeleportState() != LLAgent::TELEPORT_NONE || !gAgent.getRegion();
                if ((overlay && LuminousPictureView::stopAsked()) || quitting || moving)
                {
                    if (moving && !quitting)
                    {
                        report("The render was stopped: a teleport began while it waited.");
                    }
                    // Stopped between a photo booth's pictures: the scene held as it was, the pictures kept let go
                    if (sBooth.on)
                    {
                        LL_INFOS("LuminousHDRSnapshot") << "Photo booth stopped after " << sBooth.shot << " of " << boothShots()
                                                        << " pictures" << LL_ENDL;
                    }
                    if (breathing)
                    {
                        LuminousPhotoMode::letSceneGo(false);
                    }
                    sBooth = Booth();
                    // Stop while it waited for full detail: nothing rendered
                    if (wait_for_textures)
                    {
                        LLVOVolume::sLODFactor = volume_lod;
                        LLVOVolume::sDistanceFactor = volume_distance;
                        LLVOAvatar::sLODFactor = avatar_lod;
                    }
                    sFullTextures = false;
                    sWaiting = false;
                    sMakingRoom = false;
                    LLEyeMotion::sHoldGaze = false;
                    LuminousRT::Life::cancelPair();
                    LuminousRT::Life::endRender();
                    LuminousPictureView::endRender();
                    if (on_stop)
                    {
                        on_stop();
                    }
                    return true;
                }
                LuminousRT::Life::tickWait();
                if (breathing)
                {
                    if (breath.getElapsedTimeF32() < BOOTH_BREATH)
                    {
                        return false; // call again
                    }
                    // the moment taken: everything held again, drawn once so, then the next picture
                    breathing = false;
                    LuminousPhotoMode::letSceneGo(false);
                    if (overlay)
                    {
                        setAnimationTime(0.f); // as saveWhenSharp holds the overlay's renders
                    }
                    // Each picture of the strip is a render of its own: traced reflections' wait begins again, so
                    // each picture is traced, or drawn without them with its own line and note (nothing with the
                    // option off)
                    if (overlay && !sPreview)
                    {
                        LuminousRT::Life::beginWait();
                    }
                    return false; // call again
                }
                if (making_room)
                {
                    // Until the render fits at its size, or the memory has not
                    // fallen for a second and a half; eight seconds at most.
                    const U64 footprint = footprintBytes();
                    if (footprint + (64ULL << 20) < lowest)
                    {
                        lowest = footprint;
                        falling.reset();
                    }
                    const F32 waited = room_time.getElapsedTimeF32();
                    const bool fits = !lacksRoom(footprint);
                    if (!fits && waited < 8.f && (waited < 1.5f || falling.getElapsedTimeF32() < 1.5f))
                    {
                        return false; // call again
                    }
                    LL_INFOS("LuminousHDRSnapshot") << "Room made in " << waited << " s: the viewer from " << room_from / (1024 * 1024)
                        << " to " << footprint / (1024 * 1024) << " MB, " << (fits ? "the render fits at its size" : "still short; the render's size is chosen to fit") << LL_ENDL;
                    making_room = false;
                    sMakingRoom = false;
                    // the usual wait from here
                    started.reset();
                    quiet.reset();
                    if (overlay && use_full && !full_cut)
                    {
                        LuminousPictureView::setProgress(-1.f, "Loading everything in full detail...", false);
                    }
                    return false;
                }
                const F32 elapsed = started.getElapsedTimeF32();
                if (!wait_for_textures)
                {
                    if (elapsed < 0.3f)
                    {
                        return false; // let the notice be drawn
                    }
                }
                else if (!full_cut)
                {
                    // Four times a second: the render must still fit at its
                    // size. If not, the loading ends here, textures are weighed
                    // again without Full detail as for making room (above), and
                    // the render takes what has loaded.
                    if (room_check.getElapsedTimeF32() >= 0.25f)
                    {
                        room_check.reset();
                        const U64 footprint = footprintBytes();
                        if (lacksRoom(footprint))
                        {
                            sFullTextures = false;
                            full_cut = true;
                            // the objects' and avatars' detail as it was, so
                            // no finer meshes are asked for meanwhile
                            LLVOVolume::sLODFactor = volume_lod;
                            LLVOVolume::sDistanceFactor = volume_distance;
                            LLVOAvatar::sLODFactor = avatar_lod;
                            LL_INFOS("LuminousHDRSnapshot") << "Full detail ended after " << elapsed << " s to keep room for the render: the viewer at "
                                << start_mb << " MB when asked, " << footprint / (1024 * 1024) << " MB of "
                                << memoryLimitFor(footprint, availableBytes()) / (1024 * 1024) << " MB allowed now, the render needs about "
                                << roomNeededBytes() / (1024 * 1024) << " MB" << LL_ENDL;
                            report("Full detail loaded what fits in memory here; the rest of the picture keeps its usual detail.");
                            making_room = true;
                            sMakingRoom = true;
                            room_from = footprint;
                            lowest = footprint;
                            room_time.reset();
                            falling.reset();
                            LLViewerTexture::sDesiredDiscardBias = llmax(LLViewerTexture::sDesiredDiscardBias, ROOM_BIAS);
                            for (auto& image : gTextureList)
                            {
                                gTextureList.updateImageDecodePriority(image, false);
                            }
                            if (overlay)
                            {
                                LuminousPictureView::setProgress(-1.f, "Keeping room for the render...", false);
                            }
                            return false; // call again
                        }
                    }
                    if (LLAppViewer::getTextureFetch()->getNumRequests() > 0 || meshesLoading())
                    {
                        quiet.reset();
                    }
                    // Three seconds at least: the objects' detail is weighed
                    // again only every few frames, and only then are the
                    // finer meshes asked for.
                    if (elapsed < 3.f || (quiet.getElapsedTimeF32() < 1.f && elapsed < 30.f))
                    {
                        return false; // call again
                    }
                    // with the memory it took: what Full detail costs in a busy region
                    LL_INFOS("LuminousHDRSnapshot") << "Full detail after " << elapsed << " s, the viewer at "
                                                    << start_mb << " MB when asked, " << footprintMB() << " MB now" << LL_ENDL;
                }
                // Traced reflections: the render waits on while the traced scene still settles (capped; never
                // with the option off, nor for a pair's untraced half)
                if (LuminousRT::Life::waitHolds())
                {
                    if (overlay && !rt_note)
                    {
                        rt_note = true;
                        LuminousPictureView::setProgress(-1.f, "Loading the scene round the camera for its reflections...", false);
                    }
                    return false; // call again
                }
                if (overlay)
                {
                    showProgress(0.f, sPreview ? "Rendering a preview..." : "Rendering...", true);
                }
                try
                {
                    act();
                }
                catch (const std::bad_alloc&)
                {
                    LuminousPhotoMode::setAccumulationFrame(-1);
                    LuminousPhotoMode::setSnapshotShadows(false);
                    sArmed = false;
                    sShow = nullptr;
                    sProgress = false;
                    sBooth = Booth();
                    if (overlay)
                    {
                        LuminousPictureView::endRender();
                    }
                    report("Could not save the snapshot: not enough memory.");
                }
                catch (...)
                {
                    // A std::bad_alloc or std::bad_array_new_length (the types the typed catch above takes) that the
                    // typed catch missed (read by name: a second copy of a standard type's identity in the binary)
                    // ends the render as the one above; any other error, a std::length_error too, is thrown on,
                    // the traced render's changes put back first
                    const std::string type = LL::RHI::RayTrace::currentError().type;
                    if (type != "std::bad_alloc" && type != "std::bad_array_new_length")
                    {
                        LuminousRT::Life::endRender();
                        throw;
                    }
                    LuminousPhotoMode::setAccumulationFrame(-1);
                    LuminousPhotoMode::setSnapshotShadows(false);
                    sArmed = false;
                    sShow = nullptr;
                    sProgress = false;
                    sBooth = Booth();
                    if (overlay)
                    {
                        LuminousPictureView::endRender();
                    }
                    report("Could not save the snapshot: not enough memory.");
                }
                LuminousRT::Life::endRender(); // however the render ended
                if (boothWaiting())
                {
                    // a photo booth's picture kept: the scene goes on for a moment before the next
                    LL_INFOS("LuminousHDRSnapshot") << "Photo booth: picture " << sBooth.shot << " of " << boothShots()
                                                    << " kept; the scene goes on for " << BOOTH_BREATH << " s" << LL_ENDL;
                    LuminousPhotoMode::letSceneGo(true);
                    breathing = true;
                    breath.reset();
                    if (overlay)
                    {
                        LuminousPictureView::setProgress((F32)sBooth.shot / (F32)boothShots(),
                                                         llformat("Picture %u of %u in a moment...", sBooth.shot + 1, boothShots()), false);
                    }
                    return false; // call again
                }
                if (wait_for_textures)
                {
                    LLVOVolume::sLODFactor = volume_lod;
                    LLVOVolume::sDistanceFactor = volume_distance;
                    LLVOAvatar::sLODFactor = avatar_lod;
                }
                sFullTextures = false;
                sWaiting = false;
                LLEyeMotion::sHoldGaze = sPreviewHold; // a preview's moment held, gaze too
                return true;
            });
        }

        void save(EFormat format, const LLSD& param, EShow show = SAVE_ONLY)
        {
            if (!LuminousPhotoMode::rendersAvailableOrSay())
            {
                return;
            }
            std::string path = param.asString();
            if (!path.empty())
            {
                saveWhenSharp(format, path, show);
                return;
            }
            // Next to Firestorm's own snapshots, once a folder has been chosen
            // for them: under the name chosen for renders and Download,
            // numbered, else the date and time. Else ask.
            const std::string dir = gSavedPerAccountSettings.getString("SnapshotBaseDir");
            const std::string name = chosenName();
            const std::string extension = extensionOf(format);
            if (!dir.empty() && LLFile::isdir(dir))
            {
                saveWhenSharp(format, name.empty() ? gDirUtilp->add(dir, defaultName(format)) : nextNumbered(dir, name, extension), show);
                return;
            }
            // the dialog offers the format's own type, so the name keeps its extension
            const std::string proposed = name.empty() ? defaultName(format) : name + "." + extension;
            const bool named = !name.empty();
            LLFilePickerReplyThread::startPicker(
                [format, show, named, extension](const std::vector<std::string>& files, LLFilePicker::ELoadFilter, LLFilePicker::ESaveFilter)
                {
                    if (files.empty())
                    {
                        return;
                    }
                    if (named)
                    {
                        // a new folder for the chosen name, and the name as
                        // the panel had it: numbered there
                        saveWhenSharp(format, chooseNameAndFolder(files[0], extension), show);
                        return;
                    }
                    // The folder is remembered, so the next render does
                    // not ask again; it is Firestorm's own snapshot
                    // folder, changed on the Render tab.
                    gSavedPerAccountSettings.setString("SnapshotBaseDir", gDirUtilp->getDirName(files[0]));
                    saveWhenSharp(format, files[0], show);
                },
                LLFilePicker::saveFilterFor(proposed), proposed);
        }
    }

    namespace
    {
        // capture() on Metal: the same steps, the frame read by the render
        // group's native pass (HDRCapture) into the picture's size and read
        // back asynchronously; takeAndSave waits for the reads after the
        // frames (LuminousMetalRender::takePicture).
        void captureMetal(LLRenderTarget* hdr_screen)
        {
            if (sAverage && !LuminousPhotoMode::warmingUp())
            {
                if (!averageFrame(hdr_screen))
                {
                    LL_WARNS("LuminousHDRSnapshot") << "Frames not averaged as light from frame " << sAverageFrame
                                                    << ": no " << hdr_screen->getWidth() << "x" << hdr_screen->getHeight()
                                                    << " float target" << LL_ENDL;
                    sAverage = false;
                }
                else if (sAverageFrame < sAverageFrames - 1)
                {
                    return; // only the last frame, the average, is the picture
                }
            }
            if (!sArmed || LuminousPhotoMode::warmingUp())
            {
                return;
            }
            sCaptureError.clear();

            // The exposure's part the CPU knows; the metered value multiplies
            // it on the GPU for the light, and comes back with the frame.
            static LLCachedControl<F32> exposure(gSavedSettings, "RenderExposure", 1.f);
            sExposureScale = llclamp(exposure(), 0.5f, 4.f);
            if (LuminousPhotoMode::look())
            {
                static LLCachedControl<F32> look_ev(gSavedSettings, "LuminousPhotoExposure", 0.f);
                sExposureScale *= powf(2.f, llclamp(look_ev(), -5.f, 5.f));
            }

            // The finished picture for TIFF: Firestorm's tonemap into a 32-bit
            // float target, the averaging target itself when frames were
            // averaged, as on OpenGL.
            LLRenderTarget finished;
            LLRenderTarget* source = hdr_screen;
            if (sFormat != EXR)
            {
                source = &finished;
                if (sAverage && sAverageTarget.getWidth() == hdr_screen->getWidth() && sAverageTarget.getHeight() == hdr_screen->getHeight())
                {
                    source = &sAverageTarget;
                }
                else if (!finished.allocate(hdr_screen->getWidth(), hdr_screen->getHeight(), GL_RGBA32F))
                {
                    sCaptureError = "could not make a 16-bit target";
                    return;
                }
                gPipeline.tonemap(hdr_screen, source, true);
            }

            // The frame as takeAndSave checks it after the frames; one of
            // another size is not read.
            const PictureSizes& z = sPictureSizes;
            const U32 frame_w = source->getWidth();
            const U32 frame_h = source->getHeight();
            sFrame.width = frame_w;
            sFrame.height = frame_h;
            if (z.margin_y > 0 ? (frame_w < z.picture_w || frame_h < z.picture_h || frame_w > z.render_w + 64)
                               : (frame_w != z.render_w || frame_h != z.render_h))
            {
                finished.release();
                return;
            }
            LuminousMetalRender::Read read;
            if (z.margin_y > 0)
            {
                // the picture from the frame's middle, then as it is or reduced
                read.cutX = (frame_w - z.picture_w) / 2;
                read.cutY = (frame_h - z.picture_h) / 2;
                read.cutWidth = z.picture_w;
                read.cutHeight = z.picture_h;
                read.renderWidth = (F32)z.picture_w;
                read.renderHeight = (F32)z.picture_h;
            }
            else
            {
                read.cutWidth = frame_w;
                read.cutHeight = frame_h;
                read.renderWidth = (F32)z.render_w;
                read.renderHeight = (F32)z.render_h;
            }
            read.width = z.out_w;
            read.height = z.out_h;
            read.light = sFormat == EXR;
            read.scale = sExposureScale;
            LuminousMetalRender::setRead(read);
            LuminousMetal::PassTargets targets;
            targets.frame = source;
            if (LuminousMetal::drawNative(LuminousMetal::Pass::HDRCapture, targets))
            {
                ++sFrameCount;
            }
            else
            {
                sCaptureError = "could not read the frame";
            }
            finished.release();
        }
    }

    void capture(LLRenderTarget* hdr_screen, LLRenderTarget* exposure_map)
    {
        if (!LuminousPhotoMode::isOn())
        {
            return; // no render to capture for: photo mode is off
        }
        // On Metal the render group's native passes average and read back the
        // frames; the reads below are OpenGL's own calls.
        if (LuminousMetal::metal())
        {
            captureMetal(hdr_screen);
            return;
        }
        if (sAverage && !LuminousPhotoMode::warmingUp())
        {
            if (!averageFrame(hdr_screen))
            {
                // No float target at this size: each frame is captured on
                // its own from here (the frames already summed, if any, are
                // lost).
                LL_WARNS("LuminousHDRSnapshot") << "Frames not averaged as light from frame " << sAverageFrame
                                                << ": no " << hdr_screen->getWidth() << "x" << hdr_screen->getHeight()
                                                << " float target" << LL_ENDL;
                sAverage = false;
            }
            else if (sAverageFrame < sAverageFrames - 1)
            {
                return; // only the last frame, the average, is the picture
            }
        }
        if (!sArmed || LuminousPhotoMode::warmingUp())
        {
            return;
        }
        sCaptureError.clear();

        // The exposure Firestorm's toneMap applies: RenderExposure times the
        // metered exposure, and the Look's own on top.
        F32 metered = 1.f;
        exposure_map->bindTarget();
        glReadPixels(0, 0, 1, 1, GL_RED, GL_FLOAT, &metered);
        exposure_map->flush();
        static LLCachedControl<F32> exposure(gSavedSettings, "RenderExposure", 1.f);
        sExposure = llclamp(exposure(), 0.5f, 4.f) * metered;
        if (LuminousPhotoMode::look())
        {
            static LLCachedControl<F32> look_ev(gSavedSettings, "LuminousPhotoExposure", 0.f);
            sExposure *= powf(2.f, llclamp(look_ev(), -5.f, 5.f));
        }

        Frame one;
        if (sFormat == EXR)
        {
            if (!readFrame(hdr_screen, one))
            {
                sCaptureError = "not enough memory to read the frame";
                return;
            }
            accumulate(one);
            return;
        }

        // The finished picture: Firestorm's own tonemap pass, Look and all,
        // into a 32-bit float target -- half float holds only eleven bits near
        // white, too few for a sixteen-bit file. Averaged frames tonemap into
        // the averaging target itself: its sum is back in the frame, and a
        // second float target at the picture's size would be 16 bytes a
        // pixel more (1.2 GB at twice a 5K window).
        LLRenderTarget finished;
        LLRenderTarget* target = &finished;
        if (sAverage && sAverageTarget.getWidth() == hdr_screen->getWidth() && sAverageTarget.getHeight() == hdr_screen->getHeight())
        {
            target = &sAverageTarget;
        }
        else if (!finished.allocate(hdr_screen->getWidth(), hdr_screen->getHeight(), GL_RGBA32F))
        {
            sCaptureError = "could not make a 16-bit target";
            return;
        }
        gPipeline.tonemap(hdr_screen, target, true);
        if (!readFrame(target, one))
        {
            sCaptureError = "not enough memory to read the frame";
        }
        else
        {
            accumulate(one);
        }
        finished.release();
    }

    namespace
    {
        // Set while takePicture renders: the PNG path keeps its image here
        // instead of writing a file.
        LLPointer<LLImageRaw>* sKeep = nullptr;
    }

    namespace
    {
        // The viewer's whole footprint as macOS counts it, compressed and
        // swapped memory included (LLMemory counts only what is resident);
        // 0 where unknown.
        U64 footprintBytes()
        {
#if LL_DARWIN
            task_vm_info_data_t info;
            mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
            if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS)
            {
                return info.phys_footprint;
            }
#endif
            return 0;
        }

        // What macOS could give the viewer without taking it from other
        // apps: free memory, and what it keeps but can drop -- inactive,
        // speculative and purgeable pages; 0 where unknown. So quitting
        // other apps (Preview with large pictures open holds a lot) leaves
        // a render more room.
        U64 availableBytes()
        {
#if LL_DARWIN
            vm_statistics64_data_t vm;
            mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
            if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS)
            {
                const U64 bytes = ((U64)vm.free_count + vm.inactive_count + vm.speculative_count + vm.purgeable_count) * (U64)vm_kernel_page_size;
                // Test tool: as if other apps had taken this much more (LuminousTestMemoryTakenMB, not saved)
                static LLCachedControl<U32> test_taken_mb(gSavedSettings, "LuminousTestMemoryTakenMB", 0);
                const U64 taken = (U64)test_taken_mb() << 20;
                // at least 1 MB: memoryLimitFor reads 0 as unknown and would allow the whole share
                return bytes > taken + (1ull << 20) ? bytes - taken : (1ull << 20);
            }
#endif
            return 0;
        }

        // macOS's memory pressure: 1 normal, 2 warning, 4 critical; 0
        // where unknown.
        S32 memoryPressure()
        {
#if LL_DARWIN
            int level = 0;
            size_t size = sizeof(level);
            if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, nullptr, 0) == 0)
            {
                return level;
            }
#endif
            return 0;
        }

        // What a render may let the viewer reach: what it has now and macOS
        // could still give it, less a margin for macOS and the other apps
        // (LuminousSnapshotMemoryMargin, MB), and no more than a share of the
        // Mac (LuminousSnapshotMemoryShare). So other apps' memory counts, and
        // quitting them leaves more room.
        U64 memoryLimitFor(U64 footprint, U64 available)
        {
            static LLCachedControl<F32> memory_share(gSavedSettings, "LuminousSnapshotMemoryShare", 0.9f);
            static LLCachedControl<U32> margin_mb(gSavedSettings, "LuminousSnapshotMemoryMargin", 1024);
            U64 limit = (U64)((F64)gSysMemory.getPhysicalMemoryKB().value() * 1024.0 * llclamp((F64)memory_share(), 0.05, 0.95));
            const U64 reserve = (U64)margin_mb() << 20;
            if (footprint > 0 && available > 0)
            {
                limit = llmin(limit, footprint + (available > reserve ? available - reserve : 0));
            }
            return limit;
        }

        // The least a render at the Render tab's size (scale 0) or at the
        // scale given takes above the scene: as takeAndSave reckons it,
        // without the margin and with the smaller shadow maps -- the last way
        // it tries before a smaller size, so what must stay free for the
        // picture to keep its size.
        U64 roomNeededBytes(U32 scale, bool pieces)
        {
            static LLCachedControl<F32> bytes_setting(gSavedSettings, "LuminousRenderBytesPerPixel", 140.f);
            static LLCachedControl<U32> format_setting(gSavedSettings, "LuminousSnapshotFormat", 0);
            static LLCachedControl<U32> shadow_setting(gSavedSettings, "LuminousPhotoShadowMapSize", 8192);
            static LLCachedControl<S32> shadow_detail(gSavedSettings, "RenderShadowDetail", 2);
            U32 w = 0;
            U32 h = 0;
            if (scale > 0)
            {
                pictureSize((F32)llclamp(scale, 1U, 2U), w, h);
            }
            else
            {
                chosenSize(w, h);
            }
            const bool eight_bit = format_setting() != 1 && format_setting() != 2; // not TIFF or EXR
            // TIFF and EXR: on OpenGL 20 bytes a pixel for the floats read
            // back; on Metal the render group's reads, counted (readBytes).
            const F64 bytes_a_pixel = llclamp((F64)bytes_setting(), 60.0, 300.0) + (eight_bit || LuminousMetal::metal() ? 0.0 : 20.0);
            const EFormat format = format_setting() == 1 ? TIFF16 : format_setting() == 2 ? EXR : PNG8;
            S64 need = (S64)((F64)w * h * bytes_a_pixel) + (256LL << 20)
                     + (S64)LuminousMetalRender::readBytes(w, h, eight_bit, format_setting() == 2) + (S64)printBytes(w, h, format);
            S64 shadow_need = 0;
            if (shadow_detail() > 0 && LuminousPhotoMode::isOn()) // the sun's four, less the live view's they replace
            {
                const S64 shadow = llmin((S64)shadow_setting(), 4096LL);
                const LLRenderTarget& live = gPipeline.mRT->shadow[0];
                shadow_need = llmax(4LL * shadow * shadow * 4 - 4LL * live.getWidth() * live.getHeight() * 4, 0LL);
                need += shadow_need;
            }
            // With pieces: drawn in 4 x 4 pieces, when a render can be, if that takes less (LuminousRenderPieces 0 or
            // above 1). The room kept and made for a render is one piece's; whether the size fits counts pieces.
            static LLCachedControl<U32> frames_setting(gSavedSettings, "LuminousSnapshotFrames", 16);
            static LLCachedControl<U32> pieces_setting(gSavedSettings, "LuminousRenderPieces", 0);
            if (pieces && pieces_setting() != 1 && piecesPossible(format, (S32)llclamp((U32)frames_setting(), 1U, 256U)))
            {
                const U32 n = pieces_setting() >= 2 ? llmin((U32)pieces_setting(), 8U) : 4U;
                need = llmin(need, (S64)piecesNeedBytes(w, h, h, w, h, n, bytes_a_pixel, shadow_need, format));
            }
            return (U64)llmax(need, (S64)(256LL << 20));
        }

        // Whether the viewer lacks that room now.
        bool lacksRoom(U64 footprint)
        {
            return footprint > 0 && footprint + roomNeededBytes() > memoryLimitFor(footprint, availableBytes());
        }
    }

    bool chosenSizeFits(U64& need, U64& room)
    {
        const U64 footprint = footprintBytes();
        const U64 limit = footprint > 0 ? memoryLimitFor(footprint, availableBytes()) : 0;
        need = roomNeededBytes(0, true);
        room = limit > footprint ? limit - footprint : 0;
        return footprint == 0 || need <= room;
    }

    bool roomShort()
    {
        // Twice a second; not while a render waits or renders, which takes
        // the room it was kept for -- unless it is making room itself.
        static LLFrameTimer timer;
        static bool short_now = false;
        static bool skipped = false; // a render (or the start) took the room: the hold starts again after it
        if (sMakingRoom)
        {
            skipped = true;
            return true;
        }
        if (sWaiting || LLStartUp::getStartupState() < STATE_STARTED)
        {
            skipped = true;
            return false;
        }
        if (timer.getElapsedTimeF32() < 0.5f)
        {
            return short_now;
        }
        timer.reset();
        const U64 footprint = footprintBytes();
        const bool was_short = short_now;
        // A custom size larger than Double that cannot fit beside the viewer
        // even with the whole share of the Mac a render may reach
        // (memoryLimitFor with nothing known of what macOS could give) keeps
        // no room: letting textures out of view go would not make it fit, and
        // the render then chooses a size that does (takeAndSave). Window size
        // and Double keep room as before, since letting textures go is what
        // makes them fit. Making room just before a render (whenSharp) still
        // counts the size chosen.
        const U64 need = roomNeededBytes();
        const bool never_fits = footprint > 0 && need > roomNeededBytes(2)
            && footprint + need > memoryLimitFor(footprint, 0);
        // Short at once when the room is gone; room again only once there has
        // been room with a gigabyte to spare for LuminousRenderRoomHoldSeconds,
        // as sceneShort, so a swing in the other apps' memory (a render in
        // Blender) does not let the textures out of view go and come back,
        // decoded and compressed again, every few seconds.
        static LLCachedControl<F32> hold_seconds(gSavedSettings, "LuminousRenderRoomHoldSeconds", 20.f);
        static LLFrameTimer room_for;
        if (skipped)
        {
            room_for.reset();
            skipped = false;
        }
        if (never_fits)
        {
            short_now = false;
        }
        else if (!short_now || hold_seconds() <= 0.f)
        {
            short_now = lacksRoom(footprint);
            room_for.reset();
        }
        else
        {
            const U64 spare = 1ull << 30;
            const bool roomy = footprint == 0 || footprint + need + spare <= memoryLimitFor(footprint, availableBytes());
            if (!roomy)
            {
                room_for.reset();
            }
            short_now = !(roomy && room_for.getElapsedTimeF32() >= hold_seconds());
        }
        if (short_now != was_short)
        {
            LL_INFOS("LuminousHDRSnapshot") << (short_now ? "Short of room for a render at its size"
                                                : never_fits ? "No room kept for a render at its size, which cannot fit on this Mac"
                                                : "Room for a render at its size again")
                << ": the viewer at " << footprint / (1024 * 1024) << " MB of " << memoryLimitFor(footprint, availableBytes()) / (1024 * 1024)
                << " MB allowed, the render needs about " << roomNeededBytes() / (1024 * 1024) << " MB"
                << (short_now ? "; textures out of view give way" : "") << LL_ENDL;
        }
        return short_now;
    }

    bool sceneShort()
    {
        // Twice a second; not while a render waits or renders. Short once a
        // render at the window's size would no longer fit; room again only
        // with a gigabyte to spare beyond that, so it does not swing.
        static LLFrameTimer timer;
        static bool short_now = false;
        static bool told = false;
        static LLCachedControl<bool> enabled(gSavedSettings, "LuminousMemoryStepDown", true);
        // Objects with less detail while the scene stays short: after 20 s
        // short, half the user's object detail (RenderVolumeLODFactor, 1 at
        // least) as a value that is not saved; the user's own again once
        // there has been room for a minute with 3 GB to spare, as the detail
        // loading again takes 1-2 GB in a crowd.
        static LLFrameTimer short_for;
        static LLFrameTimer room_for;
        static bool lowered = false;
        static bool told_lowered = false;
        LLControlVariable* detail = gSavedSettings.getControl("RenderVolumeLODFactor");
        if (!enabled() || sWaiting || LLStartUp::getStartupState() < STATE_STARTED)
        {
            if (!enabled() && lowered && detail)
            {
                detail->setValue(detail->getSaveValue(), false);
                lowered = false;
            }
            short_now = short_now && enabled();
            return short_now;
        }
        if (timer.getElapsedTimeF32() < 0.5f)
        {
            return short_now;
        }
        timer.reset();
        const U64 footprint = footprintBytes();
        if (footprint == 0)
        {
            return short_now;
        }
        const U64 limit = memoryLimitFor(footprint, availableBytes());
        const U64 need = roomNeededBytes(1) + (short_now ? (1024ULL << 20) : 0);
        const bool was_short = short_now;
        short_now = footprint + need > limit;
        if (!short_now || !was_short)
        {
            short_for.reset();
        }
        if (footprint + roomNeededBytes(1) + (3ULL << 30) > limit)
        {
            room_for.reset();
        }
        if (detail && !lowered && short_now && short_for.getElapsedTimeF32() > 20.f)
        {
            const F32 lower = llmax(1.f, (F32)detail->getSaveValue().asReal() * 0.5f);
            if (lower < (F32)detail->getValue().asReal())
            {
                LL_INFOS("LuminousHDRSnapshot") << "The scene still leaves no room: objects drawn with less detail, "
                    << detail->getValue().asReal() << " to " << lower << ", the viewer at " << footprint / (1024 * 1024) << " MB of "
                    << limit / (1024 * 1024) << " MB allowed" << LL_ENDL;
                detail->setValue(lower, false);
                lowered = true;
                if (!told_lowered)
                {
                    told_lowered = true;
                    LLNotificationsUtil::add("SystemMessageTip", LLSD().with("MESSAGE",
                        "Memory is still short here, so Luminous draws objects with less detail until there is room again."));
                }
            }
        }
        else if (detail && lowered && room_for.getElapsedTimeF32() > 60.f)
        {
            LL_INFOS("LuminousHDRSnapshot") << "Room again: objects drawn with their detail, " << detail->getSaveValue().asReal()
                << ", the viewer at " << footprint / (1024 * 1024) << " MB of " << limit / (1024 * 1024) << " MB allowed" << LL_ENDL;
            detail->setValue(detail->getSaveValue(), false);
            lowered = false;
        }
        if (short_now != was_short)
        {
            LL_INFOS("LuminousHDRSnapshot") << (short_now ? "The scene leaves no room for a render at the window's size" : "Room for a render at the window's size again")
                << ": the viewer at " << footprint / (1024 * 1024) << " MB of " << limit / (1024 * 1024)
                << " MB allowed, the render needs about " << roomNeededBytes(1) / (1024 * 1024) << " MB"
                << (short_now ? "; textures on screen give way too" : "") << LL_ENDL;
            if (short_now && !told)
            {
                told = true;
                LLNotificationsUtil::add("SystemMessageTip", LLSD().with("MESSAGE",
                    "Memory is short here, so Luminous loads textures with a little less detail until there is room again."));
            }
        }
        return short_now;
    }

    bool takePicture(LLPointer<LLImageRaw>& picture, std::string& error)
    {
        sKeep = &picture;
        const bool ok = takeAndSave(PNG8, std::string(), error);
        sKeep = nullptr;
        return ok && picture.notNull();
    }

    namespace
    {
        // Whether a render can be drawn in pieces: on Metal, in photo mode; its frames averaged as light; neither
        // Firestorm's own depth of field nor an RLVa sphere, which take the whole frame's depth on the finished
        // picture; no SMAA for a single frame.
        bool piecesPossible(EFormat format, S32 frames)
        {
            static LLCachedControl<U32> fsaa(gSavedSettings, "RenderFSAAType", 0);
            static LLCachedControl<bool> as_light(gSavedSettings, "LuminousSnapshotAverageAsLight", true);
            return LuminousMetal::metal() && LuminousPhotoMode::isOn() && !sPreview && LuminousMetalRender::piecesReady()
                && (frames < 2 || (as_light && LuminousMetal::on(LuminousMetal::Effect::Accumulation)))
                && !(LLPipeline::RenderDepthOfField && !LuminousPhotoMode::depthOfField())
                && !RlvActions::hasBehaviour(RLV_BHVR_SETSPHERE)
                && !(frames < 2 && fsaa() == 2);
        }

        // Bytes a frame pixel the whole frame holds through the pieces and the finish: the light (RGBA16F), the
        // depth (32-bit) and deferredScreen's unused R8 colour.
        constexpr F64 WHOLE_BYTES_A_PIXEL = 13.0;
        // Bytes a frame pixel the finish makes above that: the lens's second target, the post maps, the frame the
        // picture is presented to, the lens's chains with every effect on. An eight-bit picture adds the frame read
        // back (3) and its read (4); a TIFF the 32-bit float frame it is tonemapped into (16).
        constexpr F64 FINISH_BYTES_A_PIXEL = 32.0;
        // Bytes a pixel of the whole view's scene map the pieces' reflections read: RGBA16F with its levels, and the
        // 32-bit depth.
        constexpr F64 WHOLE_SCENE_MAP_BYTES_A_PIXEL = 15.0;

        // The most a render in tiles x tiles pieces takes above the scene: the larger of the pieces' part (a piece's
        // targets at the scene's bytes a pixel, the shadow maps, the whole frame) and the finish's (the whole frame,
        // the finish's own targets, the main targets at the window's size, the reads).
        // With traced reflections their pass's bytes a pixel over one piece's frame and its fixed buffers are a term of
        // the pieces' need of their own (rt_bytes: that term).
        U64 piecesNeedBytes(U32 render_w, U32 render_h, U32 picture_h, U32 out_w, U32 out_h, U32 tiles, F64 bytes_a_pixel,
                            S64 shadow_bytes, EFormat format, U64 rt_pixel_bytes, U64 rt_fixed_bytes, U64* rt_bytes)
        {
            static LLCachedControl<F32> overlap_setting(gSavedSettings, "LuminousRenderPiecesOverlap", 0.1f);
            const U64 ov = (U64)ll_round(llclamp((F32)overlap_setting(), 0.f, 0.5f) * (F32)picture_h);
            const U64 n = llmax(tiles, 1U);
            const U64 piece = ((render_w + n - 1) / n + 2 * ov) * ((render_h + n - 1) / n + 2 * ov);
            const F64 frame = (F64)render_w * (F64)render_h;
            const F64 window = (F64)gViewerWindow->getWindowWidthRaw() * (F64)gViewerWindow->getWindowHeightRaw();
            const F64 whole = frame * WHOLE_BYTES_A_PIXEL;
            const U64 traced = rt_pixel_bytes * piece + rt_fixed_bytes;
            if (rt_bytes)
            {
                *rt_bytes = traced;
            }
            // the whole view's scene map the pieces' reflections read (wholeSceneMap): the exposure's frame at about
            // the window's size, light, depth and the light's levels
            static LLCachedControl<bool> whole_reflections(gSavedSettings, "LuminousRenderPiecesWholeReflections", true);
            const F64 fit = llmin(1.0, llmin((F64)gViewerWindow->getWindowWidthRaw() / (F64)llmax(render_w, 1U),
                                             (F64)gViewerWindow->getWindowHeightRaw() / (F64)llmax(render_h, 1U)));
            const F64 whole_map = whole_reflections() && n > 1 ? frame * fit * fit * WHOLE_SCENE_MAP_BYTES_A_PIXEL : 0.0;
            const F64 pieces = (F64)piece * bytes_a_pixel + (F64)(256LL << 20) + (F64)llmax(shadow_bytes, 0LL) + whole
                             + (F64)traced + whole_map;
            const F64 extra = eightBit(format) ? 7.0 : (format == TIFF16 ? 16.0 : 0.0);
            const F64 finish = whole + frame * (FINISH_BYTES_A_PIXEL + extra) + window * bytes_a_pixel + (F64)(256LL << 20)
                             + (F64)LuminousMetalRender::readBytes(out_w, out_h, eightBit(format), format == EXR)
                             + (F64)printBytes(out_w, out_h, format);
            return (U64)llmax(pieces, finish);
        }

        // The whole picture of a render drawn in pieces, finished once: what the pieces drew with let go (the
        // averaging target, the effects' targets at the piece's size, the main targets back to the window's size
        // with the live view's shadow maps), the finish's own targets made at the frame's size (the lens's second
        // target, the post maps, FXAA's for a single frame, and one the picture is presented to), and
        // LLPipeline::renderFinalize drawn on the pieces' light as a snapshot's frame of the whole picture: its
        // area, its view without jitter or lens shift, its light and depth. A TIFF or EXR is read in it, as in the
        // last frame of a render in one piece.
        bool finishPieces(U32 width, U32 height, S32 frames, EFormat format, LLImageRaw* raw, LLTimer& timer, U64& peak,
                          U64 finish_need, U64 frame_limit, bool& too_big, std::string& error)
        {
            if (!sWholeViewNoted)
            {
                error = "the whole frame's view was not noted";
                return false;
            }
            const U64 before = footprintBytes();
            peak = llmax(peak, before);
            // However the finish ends: the main targets and the live view's state back, and the post maps made at
            // the live view's size by the next frame.
            struct PutBack
            {
                LLPipeline::RenderTargetPack* main = gPipeline.mRT;
                LLRect view = gViewerWindow->getWorldViewRectRaw();
                bool snapshot = gSnapshot;
                bool ui = gPipeline.hasRenderDebugFeatureMask(LLPipeline::RENDER_DEBUG_FEATURE_UI);
                ~PutBack()
                {
                    sFinishing = false;
                    gSnapshot = snapshot;
                    gPipeline.mRT = main;
                    gViewerWindow->setWorldViewRectRawForRender(view);
                    gResizeScreenTexture = true;
                    if (ui && !gPipeline.hasRenderDebugFeatureMask(LLPipeline::RENDER_DEBUG_FEATURE_UI))
                    {
                        LLPipeline::toggleRenderDebugFeature(LLPipeline::RENDER_DEBUG_FEATURE_UI);
                    }
                }
            } put_back;
            // The picture without the interface's marks that LLPipeline::renderFinalize draws over a frame (the depth
            // of field's focus cross, the capture frame and guides), as rawSnapshot leaves them out of every picture.
            if (put_back.ui)
            {
                LLPipeline::toggleRenderDebugFeature(LLPipeline::RENDER_DEBUG_FEATURE_UI);
            }
            sAverageTarget.release();
            LuminousPhotoMode::releaseRenderSizedTargets();
            LuminousPhotoMode::setSnapshotShadows(false);
            gPipeline.allocateScreenBuffer(gViewerWindow->getWindowWidthRaw(), gViewerWindow->getWindowHeightRaw());
            LL::RHI::Device* device = LL::RHI::viewerDevice();
            if (device)
            {
                device->submitAndWait(); // what was let go is freed before the finish's targets are made
            }
            // The limit checked first, as before each frame: the choice of pieces counted what the finish makes
            // (finish_need), and what was let go above reaches macOS's figures only gradually.
            {
                const U64 footprint = footprintBytes();
                const S32 pressure = memoryPressure();
                if (footprint > frame_limit || pressure >= 4)
                {
                    LL_WARNS("LuminousHDRSnapshot") << "Render stopped before the finish: the viewer uses " << footprint / (1024 * 1024)
                        << " MB, the finish needs about " << finish_need / (1024 * 1024) << " MB more, " << frame_limit / (1024 * 1024)
                        << " MB allowed, macOS's memory pressure " << pressure << LL_ENDL;
                    too_big = true;
                    return false;
                }
            }
            // A TIFF or EXR is read before tonemapping (capture()): no post maps and nothing presented.
            static LLCachedControl<U32> fsaa(gSavedSettings, "RenderFSAAType", 0);
            const bool eight_bit = eightBit(format);
            LLRenderTarget presented;
            const bool made = sWhole.deferredLight.allocate(width, height, GL_RGBA16F)
                && (!eight_bit
                    || (gPipeline.mPostPingMap.allocate(width, height, GL_RGBA) && gPipeline.mPostPongMap.allocate(width, height, GL_RGBA)
                        && (frames > 1 || fsaa() != 1 || gPipeline.mFXAAMap.allocate(width, height, GL_RGBA))
                        && presented.allocate(width, height, GL_RGBA)));
            if (!made)
            {
                error = llformat("no %u x %u targets to finish the picture", width, height);
                return false;
            }
            gViewerWindow->setWorldViewRectRawForRender(LLRect(0, height, width, 0));
            gGL.matrixMode(LLRender::MM_PROJECTION);
            gGL.loadMatrix(sWholeProjection);
            set_current_projection(glm::make_mat4(sWholeProjection));
            gGL.matrixMode(LLRender::MM_MODELVIEW);
            gGL.loadMatrix(sWholeModelview);
            set_current_modelview(glm::make_mat4(sWholeModelview));
            gPipeline.mRT = &sWhole;
            gSnapshot = true;
            sAverage = false;
            sFinishing = true;
            LuminousMetal::beginFrame();
            // volumetric light and beams are in the pieces' light
            LuminousMetal::context().drawnThisFrame |= (U64(1) << U64(LuminousMetal::Pass::VolumetricLight))
                                                     | (U64(1) << U64(LuminousMetal::Pass::ProjectorBeams));
            if (eight_bit)
            {
                presented.bindTarget();
            }
            gPipeline.renderFinalize();
            if (eight_bit)
            {
                presented.flush();
            }
            // An eight-bit picture: the presented frame read into raw, as rawSnapshot reads a frame (the margin is
            // cut and the picture scaled after, as for one piece).
            bool read = true;
            if (eightBit(format))
            {
                read = raw->resize((U16)width, (U16)height, 3);
                if (read)
                {
                    LLGPUReadback::OwnReads own_reads;
                    presented.bindTarget();
                    read = LLGPUReadback::readFramebufferRows(0, 0, (S32)width, (S32)height, GL_RGB, GL_UNSIGNED_BYTE, raw->getData(),
                                                              (size_t)width * 3, (size_t)width * 3);
                    presented.flush();
                }
            }
            sFinishing = false;
            if (device)
            {
                device->submitAndWait();
            }
            const U64 finished = footprintBytes(); // the finish's targets still held
            peak = llmax(peak, finished);
            LL_INFOS("LuminousHDRSnapshot") << "Finish at " << width << "x" << height << ": the viewer at " << before / (1024 * 1024)
                << " MB after the pieces, " << finished / (1024 * 1024) << " MB with the finish's targets" << LL_ENDL;
            presented.release();
            if (!read)
            {
                error = "the finished picture could not be read";
                return false;
            }
            LL_INFOS("LuminousHDRSnapshot") << "Pieces drawn and the picture finished in " << timer.getElapsedTimeF64().value()
                                            << " s" << LL_ENDL;
            if (!sCaptureError.empty())
            {
                error = sCaptureError;
                return false;
            }
            return true;
        }
    }

    namespace
    {
        // A frame round the picture (Print frame on Render and Portraits; LuminousPrintFrames), laid on the CPU after
        // every effect, before the picture is kept, shown or written, the same in every format. The frame's painter for
        // a picture of w x h, with the user's line of text; null without a frame.
        std::unique_ptr<LuminousPrintFrames::Painter> framePainter(U32 frame, U32 w, U32 h)
        {
            static LLCachedControl<std::string> text(gSavedSettings, "LuminousInstaPrintText", "");
            static LLCachedControl<std::string> font(gSavedSettings, "LuminousInstaPrintFont", "Bradley Hand");
            return LuminousPrintFrames::painter(frame, w, h, text(), font());
        }

        void sayFramed(U32 frame, const LuminousPrintFrames::Layout& l)
        {
            // a camcorder's display lies on the picture, every other frame round it
            LL_INFOS("LuminousHDRSnapshot") << LuminousPrintFrames::name(frame) << " " << l.width << "x" << l.height
                                            << (frame == LuminousPrintFrames::CAMCORDER ? " on the " : " round the ") << l.pic_w << "x"
                                            << l.pic_h << " picture" << LL_ENDL;
        }

        // An eight-bit picture (bottom row first, as images are) laid in its frame, in place of it; painter is kept
        // for the PNG's clear copy (clearOutside).
        bool frameEightBit(U32 frame, LLPointer<LLImageRaw>& raw, std::unique_ptr<LuminousPrintFrames::Painter>& painter,
                           std::string& error)
        {
            const U32 w = (U32)raw->getWidth();
            const U32 h = (U32)raw->getHeight();
            const S32 c = raw->getComponents();
            painter = framePainter(frame, w, h);
            if (!painter)
            {
                return true;
            }
            const LuminousPrintFrames::Layout& l = painter->layout();
            // The picture in each of the frame's places; a photo booth's strip has the pictures kept before it
            // (takeAndSave) above it, each made this one's size if its render came out another
            std::vector<const U8*> pictures(llmax(l.pictures, 1U), raw->getData());
            for (size_t i = 0; sBooth.on && i < sBooth.eight.size() && i + 1 < pictures.size(); ++i)
            {
                LLPointer<LLImageRaw>& kept = sBooth.eight[i];
                if (kept->getComponents() != c
                    || ((kept->getWidth() != (S32)w || kept->getHeight() != (S32)h) && !kept->scale((S32)w, (S32)h)))
                {
                    error = "the photo booth's pictures could not be made one size";
                    return false;
                }
                pictures[i] = kept->getData();
            }
            // made empty and allowed past 256 MB before its buffer is made
            LLPointer<LLImageRaw> framed = new LLImageRaw;
            framed->enableOverSize();
            if (c < 3 || !framed->resize((U16)l.width, (U16)l.height, (S8)c)
                || !LuminousPrintFrames::composeEightBit(*painter, pictures.data(), w, c, framed->getData()))
            {
                error = "not enough memory for the frame";
                return false;
            }
            sayFramed(frame, l);
            raw = framed;
            return true;
        }

        // A framed picture's copy for a PNG: clear past the frame's shape (rounded corners), the frame's own colour
        // where its edge crosses a pixel. Null for a rectangle, or when there is no room for it.
        LLPointer<LLImageRaw> clearOutside(const LLPointer<LLImageRaw>& raw, const LuminousPrintFrames::Painter& painter)
        {
            const LuminousPrintFrames::Layout& l = painter.layout();
            const S32 c = raw->getComponents();
            if (!l.shaped || c < 3 || raw->getWidth() != (S32)l.width || raw->getHeight() != (S32)l.height)
            {
                return nullptr;
            }
            LLPointer<LLImageRaw> clear = new LLImageRaw;
            clear->enableOverSize();
            if (!clear->resize((U16)l.width, (U16)l.height, 4))
            {
                return nullptr;
            }
            LuminousPrintFrames::clearOutside(painter, raw->getData(), c, clear->getData());
            return clear;
        }

        // The picture panel's copy of a framed picture shown (an eight-bit file's own picture, or a TIFF's or EXR's
        // copy shown), for a frame whose shape is not a rectangle: RGBA, clear past the shape as the PNG is, its colour
        // times its alpha for the panel's blending (clearShown). Made once the file is written, the render's own
        // buffers gone. Null for a rectangle, or when there is no room for it: the picture itself is shown then.
        LLPointer<LLImageRaw> shownClear(const LLPointer<LLImageRaw>& shown, const LuminousPrintFrames::Painter& painter)
        {
            const LuminousPrintFrames::Layout& l = painter.layout();
            if (shown.isNull() || shown->isBufferInvalid() || !l.shaped || shown->getComponents() < 3
                || shown->getWidth() != (S32)l.width || shown->getHeight() != (S32)l.height)
            {
                return nullptr;
            }
            LLPointer<LLImageRaw> clear = new LLImageRaw;
            clear->enableOverSize();
            if (!clear->resize((U16)l.width, (U16)l.height, 4))
            {
                LL_WARNS("LuminousHDRSnapshot") << "No memory to show the " << l.width << "x" << l.height
                                                << " picture clear past its frame's shape; shown as sent on" << LL_ENDL;
                return nullptr;
            }
            LuminousPrintFrames::clearShown(painter, shown->getData(), shown->getComponents(), clear->getData());
            return clear;
        }

        // RGB floats (top row first), w x h, made to_w x to_h in place, each pixel between its four nearest; false
        // without memory for it.
        bool resizeFloat(std::vector<F32>& rgb, U32 w, U32 h, U32 to_w, U32 to_h)
        {
            if (w == to_w && h == to_h)
            {
                return true;
            }
            std::vector<F32> out;
            try
            {
                out.resize((size_t)to_w * to_h * 3);
            }
            catch (const std::bad_alloc&)
            {
                return false;
            }
            for (U32 y = 0; y < to_h; ++y)
            {
                const F32 sy = llclamp(((F32)y + 0.5f) * (F32)h / (F32)to_h - 0.5f, 0.f, (F32)(h - 1));
                const U32 y0 = (U32)sy;
                const U32 y1 = llmin(y0 + 1, h - 1);
                const F32 ty = sy - (F32)y0;
                for (U32 x = 0; x < to_w; ++x)
                {
                    const F32 sx = llclamp(((F32)x + 0.5f) * (F32)w / (F32)to_w - 0.5f, 0.f, (F32)(w - 1));
                    const U32 x0 = (U32)sx;
                    const U32 x1 = llmin(x0 + 1, w - 1);
                    const F32 tx = sx - (F32)x0;
                    for (S32 k = 0; k < 3; ++k)
                    {
                        const F32 a0 = rgb[((size_t)y0 * w + x0) * 3 + k];
                        const F32 a1 = rgb[((size_t)y0 * w + x1) * 3 + k];
                        const F32 b0 = rgb[((size_t)y1 * w + x0) * 3 + k];
                        const F32 b1 = rgb[((size_t)y1 * w + x1) * 3 + k];
                        const F32 top = a0 + (a1 - a0) * tx;
                        const F32 bottom = b0 + (b1 - b0) * tx;
                        out[((size_t)y * to_w + x) * 3 + k] = top + (bottom - top) * ty;
                    }
                }
            }
            rgb.swap(out);
            return true;
        }

        // A TIFF's or EXR's picture (RGB floats, top row first) laid in its frame, in place of it, and width and
        // height made the whole's. light_scale: an EXR's, what its light is multiplied by when written, the frame then
        // light divided by it; 0 for a TIFF's finished values. painter is kept for the copy shown (shownClear).
        bool frameFloat(U32 frame, std::vector<F32>& picture, U32& width, U32& height, F32 light_scale,
                        std::unique_ptr<LuminousPrintFrames::Painter>& painter, std::string& error)
        {
            painter = framePainter(frame, width, height);
            if (!painter)
            {
                return true;
            }
            const LuminousPrintFrames::Layout& l = painter->layout();
            // The picture in each of the frame's places; a photo booth's strip has the pictures kept before it
            // (takeAndSave) above it, each made this one's size if its render came out another, an EXR's light
            // brought to this one's scale so that each keeps its own exposure
            std::vector<const F32*> pictures(llmax(l.pictures, 1U), picture.data());
            for (size_t i = 0; sBooth.on && i < sBooth.light.size() && i + 1 < pictures.size(); ++i)
            {
                std::vector<F32>& kept = sBooth.light[i];
                if (!resizeFloat(kept, sBooth.sizes[i * 2], sBooth.sizes[i * 2 + 1], width, height))
                {
                    error = "not enough memory for the photo booth's pictures";
                    return false;
                }
                if (light_scale > 0.f && sBooth.scales[i] != light_scale)
                {
                    const F32 by = sBooth.scales[i] / light_scale;
                    for (F32& v : kept)
                    {
                        v *= by;
                    }
                }
                pictures[i] = kept.data();
            }
            std::vector<F32> framed;
            try
            {
                framed.resize((size_t)l.width * l.height * 3);
            }
            catch (const std::bad_alloc&)
            {
                error = "not enough memory for the frame";
                return false;
            }
            if (!LuminousPrintFrames::composeFloat(*painter, pictures.data(), width, light_scale, framed.data()))
            {
                error = "not enough memory for the frame";
                return false;
            }
            sayFramed(frame, l);
            picture.swap(framed);
            width = l.width;
            height = l.height;
            return true;
        }

        U64 printBytes(U32 out_w, U32 out_h, EFormat format)
        {
            const U32 frame = printFrame();
            if (frame == LuminousPrintFrames::NONE)
            {
                return 0;
            }
            // the whole beside the picture, its text's masks, and what is larger for being framed: an eight-bit
            // file's encoding, a TIFF's or EXR's copy shown, and a PNG's copy clear past a shape that is not a
            // rectangle, or the picture panel's (shownClear), as large, beside an eight-bit file's own picture
            // (a TIFF's or EXR's is made once their floats have gone)
            const LuminousPrintFrames::Layout l = LuminousPrintFrames::layout(frame, out_w, out_h);
            const U64 whole = (U64)l.width * l.height;
            const U64 more = whole - llmin(whole, (U64)l.pictures * l.pic_w * l.pic_h);
            const U64 clear = l.shaped && eightBit(format) ? whole * 4 : 0;
            // a photo booth's: the pictures still to be kept for its strip -- all but the last for a render to
            // come, fewer once some are kept (those are in the viewer's memory already); none for a preview
            const U32 kept = sBooth.on ? llmin(sBooth.shot, boothShots() - 1) : 0;
            const U64 to_keep = frame == LuminousPrintFrames::PHOTO_BOOTH && !sPreview
                ? (U64)(boothShots() - 1 - kept) * out_w * out_h * (eightBit(format) ? 3 : 12)
                : 0;
            return whole * (eightBit(format) ? 3 : 12) + more * 3 + l.text_bytes + clear + to_keep;
        }
    }

    bool takeAndSave(EFormat format, const std::string& path, std::string& error)
    {
        if (!LuminousPhotoMode::rendersAvailable())
        {
            error = LuminousPhotoMode::needsOpenGLText();
            return false;
        }
        // The window's size, in pixels, twice it, or a size of the user's own
        // (chosenSize), as a scale of the window's.
        static LLCachedControl<U32> scale_setting(gSavedSettings, "LuminousSnapshotScale", 1);
        const bool custom = !sPreview && !sWindowSizeOnly && scale_setting() == 0;
        const F32 asked_scale = sPreview || sWindowSizeOnly ? 1.f : chosenScale(); // what fits may be less (below)
        // A frame (Print frame): the picture in its shape (chosenSize), laid in it once every effect is on it
        const U32 frame = printFrame();
        // Another frame chosen while a photo booth's strip was being taken: this render in it, alone; a picture to
        // be kept (takePicture) never goes into a strip
        if (sBooth.on && (frame != LuminousPrintFrames::PHOTO_BOOTH || sKeep))
        {
            sBooth = Booth();
        }
        static LLCachedControl<bool> smooth(gSavedSettings, "LuminousHDRSnapshotSmooth", true);
        static LLCachedControl<U32> frames_setting(gSavedSettings, "LuminousSnapshotFrames", 16);
        // A preview takes four: enough for smooth edges and hair.
        const S32 frames = sPreview ? 4 : (S32)llclamp((U32)frames_setting(), 1U, 256U);

        static LLCachedControl<bool> hdr(gSavedSettings, "RenderHDREnabled", true);
        if (!hdr && !eightBit(format)) // the eight-bit picture is the finished one, HDR or not
        {
            error = "HDR rendering is off";
            return false;
        }

        // In one piece, or in pieces finished on the whole frame (render_pieces below).
        // As large as the GPU's largest texture (16384 on Apple silicon).
        const U32 most = (U32)gGLManager.mGLMaxTextureSize;
        static LLCachedControl<bool> margin_setting(gSavedSettings, "LuminousSnapshotMargin", true);
        struct Sizes
        {
            U32 out_w, out_h;         // the picture as saved
            U32 picture_w, picture_h; // as rendered, before any smoothing reduces it
            U32 margin_x, margin_y;   // the frame round it
            U32 render_w, render_h;
        };
        const bool margin_wanted = margin_setting() && LuminousPhotoMode::isOn() && !sPreview;
        // In pieces (render_pieces below): when the size asked does not fit in one piece (LuminousRenderPieces 0,
        // the choice further down), or as many a side as LuminousRenderPieces asks (2 to 8; 1 never in pieces), or
        // one piece the same way with LuminousRenderPiecesAlways.
        static LLCachedControl<U32> pieces_setting(gSavedSettings, "LuminousRenderPieces", 0);
        static LLCachedControl<bool> pieces_always(gSavedSettings, "LuminousRenderPiecesAlways", false);
        const U32 pieces_asked = llmin((U32)pieces_setting(), 8U);
        const bool pieces_possible = piecesPossible(format, frames);
        bool pieces_way = (pieces_asked >= 2 || pieces_always) && pieces_possible;
        U32 tiles = pieces_way ? llmax(pieces_asked, 1U) : 1U;
        // margin: 0 none, 1 the usual (margin_wanted), 2 also wide enough for a sun the picture's shape cuts off
        auto sizes_for = [&](F32 scale, U32 margin)
        {
            Sizes z;
            if (custom && scale == asked_scale)
            {
                chosenSize(z.out_w, z.out_h); // the custom size to the pixel
            }
            else
            {
                pictureSize(scale, z.out_w, z.out_h);
            }
            // An eight-bit picture is read after anti-aliasing, and an
            // accumulated snapshot's frames are shifted by fractions of a
            // pixel, so neither needs doubling.
            const U32 factor = !eightBit(format) && frames == 1 && smooth && z.out_w * 2 <= most && z.out_h * 2 <= most ? 2 : 1;
            z.picture_w = z.out_w * factor;
            z.picture_h = z.out_h * factor;
            // ... and the frame round it: a tenth more on each side
            // (LuminousSnapshotMargin), the view widened to match, so that
            // what looks at its neighbours on screen -- reflections, GTAO,
            // contact shadows, depth of field, bloom -- finds
            // something there at the picture's edges. Less where the GPU's
            // largest texture would not hold it, none where the memory
            // would not (below).
            // A sun the picture's shape cuts off (a square picture in a wide window, an Insta print): the live view
            // shows it and draws its shafts and flare from it; a render of the picture alone would not see it, and
            // they would fade. The frame then as wide as takes it in (LuminousPhotoMode::sunFrameScale), in
            // previews too, the picture cut from its middle as with the margin.
            z.margin_x = 0;
            z.margin_y = 0;
            F32 share = margin >= 1 && margin_wanted ? 0.1f : 0.f;
            if (margin >= 2)
            {
                share = llmax(share, (LuminousPhotoMode::sunFrameScale((F32)z.picture_w / (F32)llmax(z.picture_h, 1U)) - 1.f) * 0.5f);
            }
            if (share > 0.f)
            {
                share = llmin(share, llmin(((F32)most / z.picture_w - 1.f) * 0.5f, ((F32)most / z.picture_h - 1.f) * 0.5f));
                if (share > 0.01f)
                {
                    z.margin_y = (U32)ll_round(z.picture_h * share);
                    z.margin_x = (U32)ll_round(z.picture_w * (F32)z.margin_y / (F32)z.picture_h);
                    // rounded, a side could pass the largest texture: each kept within it
                    z.margin_x = llmin(z.margin_x, (most - llmin(z.picture_w, most)) / 2);
                    z.margin_y = llmin(z.margin_y, (most - llmin(z.picture_h, most)) / 2);
                }
            }
            z.render_w = z.picture_w + 2 * z.margin_x;
            z.render_h = z.picture_h + 2 * z.margin_y;
            return z;
        };

        // What fits in memory, chosen before anything is made: the size asked
        // with photo mode's shadow maps, else with smaller ones, else the
        // largest size between it and the window's that fits -- a picture
        // rather than a failure.
        // A render costs some bytes a pixel above the scene -- the pipeline's
        // targets at its size and Luminous's own -- which depend on the
        // effects on: about 140 with all of them on, less with fewer.
        // LuminousRenderBytesPerPixel starts at 140 and is learnt from each
        // render (below); TIFF and EXR read floats back, 20 more. Then 256 MB,
        // and the shadow maps whatever the size.
        // The limit: what the viewer has now and macOS could still give it,
        // less a margin, at most a share of the Mac (memoryLimitFor).
        // Traced reflections (LuminousRTReflections): the scene paused, captured and built before the footprint
        // is read, so the choice of size and pieces sees its structures; untraced when it cannot be.
        // footprint_untraced: the footprint before the scene was built, the base a render drawn again untraced learns
        // from
        U64 footprint_untraced = 0;
        if (LuminousRT::Life::wanted())
        {
            footprint_untraced = footprintBytes();
            const Sizes asked = sizes_for(asked_scale, 1);
            std::string rt_why;
            LuminousRT::Life::prepare(asked.render_w, asked.render_h, rt_why);
        }
        // The traced pass's targets a pixel and its fixed buffers, in the estimate while the render is traced
        U64 rt_pixel_bytes = LuminousRT::Life::tracing() ? LuminousRT::bytesPerPixel() : 0;
        U64 rt_fixed_bytes = LuminousRT::Life::tracing() ? LuminousRT::fixedBytes() : 0;
        U64 footprint_now = footprintBytes();
        U64 available_now = availableBytes();
        U64 memory_limit = memoryLimitFor(footprint_now, available_now);
        static LLCachedControl<U32> shadow_setting(gSavedSettings, "LuminousPhotoShadowMapSize", 8192);
        static LLCachedControl<S32> shadow_detail(gSavedSettings, "RenderShadowDetail", 2);
        static LLCachedControl<F32> bytes_setting(gSavedSettings, "LuminousRenderBytesPerPixel", 140.f);
        // On Metal the reads of TIFF and EXR are counted from what they make
        // instead of the 20 measured on OpenGL (need_bytes); the rest of the
        // render's native targets are in the learnt bytes a pixel, which
        // measure the whole footprint, the GPU's memory included.
        const F64 bytes_a_pixel = llclamp((F64)bytes_setting(), 60.0, 300.0) + (eightBit(format) || LuminousMetal::metal() ? 0.0 : 20.0);
        const U32 full_shadow = llclamp((U32)shadow_setting(), 1024U, llmax(most, 1024U));
        const U32 small_shadow = llmin(full_shadow, 4096U);
        static LLCachedControl<F32> shadow_scale(gSavedSettings, "RenderShadowResolutionScale", 1.f);
        // The shadow maps the render makes, less the live view's that they
        // replace: those are in the footprint already, and are given back
        // before the first frame (below).
        auto shadow_bytes = [&](const Sizes& z, U32 shadow) -> S64
        {
            S64 bytes = 0;
            if (shadow_detail() > 0 && LuminousPhotoMode::isOn()) // the sun's four
            {
                const LLRenderTarget& live = gPipeline.mRT->shadow[0];
                bytes += 4LL * shadow * shadow * 4 - 4LL * live.getWidth() * live.getHeight() * 4;
            }
            // the two projectors', at the frame's width times the shadow
            // scale, no larger than the sun's (LLPipeline::allocateShadowBuffer)
            // -- only if a projector casts shadows: an empty slot's map is
            // never drawn or read, so it takes no memory (bindShadowMaps)
            if (shadow_detail() > 1 && (gPipeline.mShadowSpotLight[0].notNull() || gPipeline.mShadowSpotLight[1].notNull()))
            {
                const S64 spot = (S64)llmin((U64)(z.render_w * llmax((F32)shadow_scale(), 0.f)), (U64)shadow);
                const LLRenderTarget* live = gPipeline.getSpotShadowTarget(0);
                bytes += 2LL * spot * spot * 4 - (live ? 2LL * live->getWidth() * live->getHeight() * 4 : 0);
            }
            return bytes;
        };
        auto need_bytes = [&](const Sizes& z, U32 shadow) -> U64
        {
            const S64 need = (S64)((F64)z.render_w * z.render_h * bytes_a_pixel) + (256LL << 20) + shadow_bytes(z, shadow)
                           + (S64)(rt_pixel_bytes * z.render_w * z.render_h + rt_fixed_bytes)
                           + (S64)LuminousMetalRender::readBytes(z.out_w, z.out_h, eightBit(format), format == EXR)
                           + (S64)printBytes(z.out_w, z.out_h, format);
            return (U64)llmax(need, (S64)(256LL << 20));
        };
        // In pieces: the larger of the pieces' need and the finish's (piecesNeedBytes), the traced pass's term in the
        // pieces' (rt_bytes: that term).
        auto pieces_need_bytes = [&](const Sizes& z, U32 shadow, U32 n, U64* rt_bytes = nullptr) -> U64
        {
            return piecesNeedBytes(z.render_w, z.render_h, z.picture_h, z.out_w, z.out_h, n, bytes_a_pixel, shadow_bytes(z, shadow),
                                   format, rt_pixel_bytes, rt_fixed_bytes, rt_bytes);
        };
        struct Option
        {
            F32 scale;
            U32 shadow;
            U32 margin; // as sizes_for's
        };
        // The size asked as it is; with 6144 maps between 8192 and 4096 (half
        // a GB less than 8192, the picture the same within noise); then
        // without the margin (about 780 MB less at twice a 2560-wide window:
        // what lies just outside the picture is not seen, but the picture
        // keeps its size); then with 4096 maps, which take almost a GB more
        // off and soften shadows a little; then smaller sizes a quarter of the
        // window apart down to the window's.
        // Before all of them, a frame widened for a sun the picture's shape cuts off (sizes_for), with the full and
        // the 6144 maps: what does not fit falls back to the usual margin before anything else gives way.
        const U32 mid_shadow = full_shadow > 6144U && small_shadow < 6144U ? 6144U : full_shadow;
        const bool sun_widens = sizes_for((F32)asked_scale, 2).render_h > sizes_for((F32)asked_scale, 1).render_h + 2;
        std::vector<Option> options;
        if (sun_widens)
        {
            options.push_back({ (F32)asked_scale, full_shadow, 2 });
            if (mid_shadow < full_shadow)
            {
                options.push_back({ (F32)asked_scale, mid_shadow, 2 });
            }
        }
        options.push_back({ (F32)asked_scale, full_shadow, 1 });
        if (mid_shadow < full_shadow)
        {
            options.push_back({ (F32)asked_scale, mid_shadow, 1 });
        }
        if (margin_wanted)
        {
            options.push_back({ (F32)asked_scale, mid_shadow, 0 });
        }
        if (small_shadow < mid_shadow)
        {
            options.push_back({ (F32)asked_scale, small_shadow, 0 });
        }
        for (F32 scale = (F32)asked_scale - 0.25f; scale > 0.99f; scale -= 0.25f)
        {
            options.push_back({ scale, small_shadow, 0 });
        }
        // A custom size larger than the window's ends at the window's too, as
        // Double does; one smaller than it has nothing smaller to fall to.
        if (custom && options.back().scale > 1.01f)
        {
            options.push_back({ 1.f, small_shadow, 0 });
        }
        // Traced reflections may raise the number of pieces but give way before anything else: the size asked with them
        // in one piece; else, when pieces to fit are allowed (LuminousRenderPieces 0), in the fewest pieces, 2 to 4 a
        // side; else the render is untraced (the scene released, the memory read again) before shadow maps, the margin
        // or the size give way. Pieces asked for are traced in them.
        bool rt_in_pieces = false;
        if (rt_pixel_bytes > 0 && footprint_now > 0 && !pieces_way)
        {
            const Option& first = options.front();
            const Sizes z = sizes_for(first.scale, first.margin);
            bool rt_fits = footprint_now + need_bytes(z, first.shadow) <= memory_limit;
            for (U32 n = 2; !rt_fits && pieces_asked == 0 && pieces_possible && n <= 4; ++n)
            {
                U64 traced = 0;
                const U64 need = pieces_need_bytes(z, first.shadow, n, &traced);
                if (footprint_now + need <= memory_limit)
                {
                    rt_fits = true;
                    rt_in_pieces = true;
                    pieces_way = true;
                    tiles = n;
                    LL_INFOS("LuminousHDRSnapshot") << "Not in one piece: in " << n << " x " << n << " pieces at "
                        << first.scale << " times the window's size with " << first.shadow << " shadow maps"
                        << (first.margin ? "" : ", without the margin") << ", about " << need / (1024 * 1024)
                        << " MB more, the traced pass " << traced / (1024 * 1024) << " MB" << LL_ENDL;
                }
            }
            if (!rt_fits)
            {
                LuminousRT::Life::fail(LuminousRT::Life::Failure::Memory,
                                       "it does not fit in memory at the size asked, in one piece or in pieces");
                rt_pixel_bytes = 0;
                rt_fixed_bytes = 0;
                footprint_now = footprintBytes();
                available_now = availableBytes();
                memory_limit = memoryLimitFor(footprint_now, available_now);
            }
        }
        Option chosen = options.front(); // unread memory: as asked, the limit between frames still holds
        bool fits = true;
        static LLCachedControl<bool> when_short(gSavedSettings, "LuminousRenderWhenShort", true);
        if (footprint_now > 0)
        {
            chosen = options.back(); // none fits: the smallest, and the limit between frames decides
            fits = false;
            // Each way in turn, in one piece and then (LuminousRenderPieces 0) in the fewest pieces, 2 to 4 a side,
            // that fit: pieces before smaller shadow maps, no margin or a smaller size.
            const bool auto_pieces = !pieces_way && pieces_asked == 0 && pieces_possible;
            if (rt_in_pieces)
            {
                // traced in pieces: the size, margin and shadow maps as asked, the pieces chosen above
                chosen = options.front();
                fits = true;
            }
            for (const Option& option : options)
            {
                if (rt_in_pieces)
                {
                    break;
                }
                const Sizes z = sizes_for(option.scale, option.margin);
                if (footprint_now + need_bytes(z, option.shadow) <= memory_limit)
                {
                    chosen = option;
                    fits = true;
                    break;
                }
                for (U32 n = 2; auto_pieces && n <= 4 && !fits; ++n)
                {
                    const U64 need = pieces_need_bytes(z, option.shadow, n);
                    if (footprint_now + need <= memory_limit)
                    {
                        chosen = option;
                        fits = true;
                        pieces_way = true;
                        tiles = n;
                        LL_INFOS("LuminousHDRSnapshot") << "Not in one piece: in " << n << " x " << n << " pieces at "
                            << option.scale << " times the window's size with " << option.shadow << " shadow maps"
                            << (option.margin ? "" : ", without the margin") << ", about " << need / (1024 * 1024)
                            << " MB more" << LL_ENDL;
                    }
                }
                if (fits)
                {
                    break;
                }
            }
            // Past the limit (LuminousRenderWhenShort): the largest size that
            // fits in what macOS could still give without taking it from
            // other apps, else the smallest.
            if (!fits && when_short())
            {
                for (const Option& option : options)
                {
                    if (need_bytes(sizes_for(option.scale, option.margin), option.shadow) <= available_now)
                    {
                        chosen = option;
                        break;
                    }
                }
            }
            LL_INFOS("LuminousHDRSnapshot") << "Memory: the viewer at " << footprint_now / (1024 * 1024) << " MB of "
                << memory_limit / (1024 * 1024) << " MB allowed (macOS could give " << available_now / (1024 * 1024)
                << " MB more); the render as asked needs about "
                << need_bytes(sizes_for((F32)asked_scale, 1), full_shadow) / (1024 * 1024) << " MB more at "
                << (S32)ll_round(bytes_a_pixel) << " bytes a pixel; rendering at " << chosen.scale
                << " times the window's size with " << chosen.shadow << " shadow maps"
                << (margin_wanted && !chosen.margin ? ", without the margin" : "") << "; projectors casting shadows: "
                << (gPipeline.mShadowSpotLight[0].notNull() ? 1 : 0) + (gPipeline.mShadowSpotLight[1].notNull() ? 1 : 0) << LL_ENDL;
        }
        if (pieces_way && (pieces_asked >= 2 || pieces_always))
        {
            chosen = options.front(); // asked for: the size, margin and shadow maps as asked; the limit between frames holds
            fits = true;
        }
        if (pieces_way)
        {
            LL_INFOS("LuminousHDRSnapshot") << "In " << tiles << " x " << tiles << " pieces" << LL_ENDL;
        }
        // In pieces to fit (not asked for): what is said of them, with the note below or on its own. Screen-space
        // reflections reach only as far as a piece and its overlap: in smaller pieces, what a mirror or water would
        // show from further off may be missing. What the size asked needs is then the most pieces' need.
        const bool pieces_to_fit = pieces_way && pieces_asked == 0 && !pieces_always;
        // (with LuminousRenderPiecesWholeReflections every piece reads the whole view's reflections: nothing missing)
        static LLCachedControl<bool> whole_reflections(gSavedSettings, "LuminousRenderPiecesWholeReflections", true);
        const std::string pieces_said = pieces_to_fit && tiles > 2 && LuminousPhotoMode::reflections() && !whole_reflections()
            ? llformat("It is drawn in %u x %u pieces to fit, so reflections in mirrors and water of things further off may be missing.", tiles, tiles)
            : std::string();
        auto asked_need = [&](const Sizes& z, U32 shadow) -> U64
        {
            return pieces_to_fit ? pieces_need_bytes(z, shadow, 4) : need_bytes(z, shadow);
        };
        bool noted = false;
        const U64 free_bytes = memory_limit > footprint_now ? memory_limit - footprint_now : 0;
        const F64 free_gb = (F64)free_bytes / (1024.0 * 1024.0 * 1024.0);
        if (chosen.scale >= (F32)asked_scale && margin_wanted && !chosen.margin && fits)
        {
            // The size asked, without the margin: said as a smaller size is
            noted = true;
            const F64 need_gb = (F64)asked_need(sizes_for((F32)asked_scale, 1), mid_shadow) / (1024.0 * 1024.0 * 1024.0);
            const std::string what = llformat("This render is drawn without the margin round the picture, to fit: with it, it needs about %.1f GB, and this Mac has %.1f GB free for it with this region loaded. Reflections, blur and glow at the picture's very edges see less beyond them.",
                                              need_gb, free_gb) + (pieces_said.empty() ? std::string() : " " + pieces_said);
            LL_INFOS("LuminousHDRSnapshot") << "Rendering without the margin: with it needs about " << need_gb << " GB, " << free_gb << " GB free" << LL_ENDL;
            if (sProgress)
            {
                addNote(what
                    + "\nFor the margin, quit apps you are not using -- right-click each in the Dock and choose Quit (Preview with large pictures open can hold a lot) -- and render again."
                    + (sFullTextures ? " Turning off Full detail on the Render tab helps too." : ""));
            }
            else
            {
                report(what + QUIT_OTHER_APPS);
            }
        }
        if (chosen.scale < (F32)asked_scale && fits) // not fitting at all, the render's own message says so
        {
            // what it would take at the size asked: without the margin, with the smaller maps
            noted = true;
            const Sizes asked = sizes_for((F32)asked_scale, 0);
            const Sizes taken = sizes_for(chosen.scale, 0);
            const std::string how = chosen.scale > 1.01f ? llformat("%g times the window's size", chosen.scale) : std::string("the window's size");
            const F64 need_gb = (F64)asked_need(asked, small_shadow) / (1024.0 * 1024.0 * 1024.0);
            const std::string and_pieces = pieces_said.empty() ? std::string() : " " + pieces_said;
            if (sProgress)
            {
                // On the render itself, while it renders and on the
                // picture after: a line in nearby chat would lie behind
                // the overlay
                LL_INFOS("LuminousHDRSnapshot") << "Rendering at " << how << " (" << taken.out_w << " x " << taken.out_h << ") instead of "
                    << asked.out_w << " x " << asked.out_h << ": needs about " << need_gb << " GB, " << free_gb << " GB free" << LL_ENDL;
                // a custom size named by its pixels, the size taken too
                const std::string said = custom
                    ? llformat("This render is %u x %u, not the %u x %u chosen: that needs about %.1f GB, and this Mac has %.1f GB free for it with this region loaded.",
                               taken.out_w, taken.out_h, asked.out_w, asked.out_h, need_gb, free_gb)
                    : llformat("This render is %s (%u x %u), not twice it (%u x %u): twice it needs about %.1f GB, and this Mac has %.1f GB free for it with this region loaded.",
                               how.c_str(), taken.out_w, taken.out_h, asked.out_w, asked.out_h, need_gb, free_gb);
                addNote(said + and_pieces
                    + "\nFor the full size, quit apps you are not using -- right-click each in the Dock and choose Quit (Preview with large pictures open can hold a lot) -- and render again."
                    + (sFullTextures ? " Turning off Full detail on the Render tab helps too." : ""));
            }
            else
            {
                report((custom
                            ? llformat("Rendering at %u x %u: the %u x %u chosen needs about %.1f GB, and this Mac has %.1f GB free for it with this region loaded.",
                                       taken.out_w, taken.out_h, asked.out_w, asked.out_h, need_gb, free_gb)
                            : llformat("Rendering at %s (%u x %u): twice it (%u x %u) needs about %.1f GB, and this Mac has %.1f GB free for it with this region loaded.",
                                       how.c_str(), taken.out_w, taken.out_h, asked.out_w, asked.out_h, need_gb, free_gb))
                       + and_pieces + QUIT_OTHER_APPS);
            }
        }
        if (!noted && !pieces_said.empty())
        {
            const std::string what = llformat("This render is drawn in %u x %u pieces to fit in memory. Reflections in mirrors and water of things further off may be missing.", tiles, tiles);
            if (sProgress)
            {
                addNote(what + "\nFor fewer pieces, quit apps you are not using -- right-click each in the Dock and choose Quit -- and render again.");
            }
            else
            {
                report(what + QUIT_OTHER_APPS);
            }
        }
        // Not even the window's size fits beside the scene: with
        // LuminousRenderWhenShort it renders all the same, at the size chosen
        // above, on what macOS frees by compressing and swapping, and stops
        // only if macOS's pressure turns critical or the render takes half as
        // much again as it was reckoned to; stopped larger than the window,
        // it renders again at the window's size (saveTo).
        const bool on_swap = !fits && footprint_now > 0 && when_short();
        const U64 frame_limit = on_swap
            ? footprint_now + need_bytes(sizes_for(chosen.scale, chosen.margin), chosen.shadow) * 3 / 2 + (512ULL << 20)
            : memory_limit;
        if (on_swap)
        {
            const Sizes taken = sizes_for(chosen.scale, 0);
            const std::string how = custom ? llformat("%u x %u", taken.out_w, taken.out_h) // a custom size by its pixels
                                  : chosen.scale > 1.01f ? llformat("%g times the window's size", chosen.scale) : std::string("the window's size");
            LL_INFOS("LuminousHDRSnapshot") << "Rendering at " << how << " beyond the limit: the viewer at " << footprint_now / (1024 * 1024)
                << " MB of " << memory_limit / (1024 * 1024) << " MB allowed, macOS could give " << available_now / (1024 * 1024)
                << " MB more; frames stop past " << frame_limit / (1024 * 1024) << " MB or at critical memory pressure" << LL_ENDL;
            const std::string what = "Memory is short here: this render is drawn at " + how + " with the help of the Mac's swap, so it takes longer than usual.";
            if (sProgress)
            {
                addNote(what + "\nQuitting apps you are not using -- right-click each in the Dock and choose Quit -- makes room for larger renders.");
            }
            else
            {
                report(what + QUIT_OTHER_APPS);
            }
        }
        const Sizes sizes = sizes_for(chosen.scale, chosen.margin);
        const S64 render_shadow_bytes = shadow_bytes(sizes, chosen.shadow); // before the maps are made, for the learning below
        const U32 out_w = sizes.out_w;
        const U32 out_h = sizes.out_h;
        const U32 picture_w = sizes.picture_w;
        const U32 picture_h = sizes.picture_h;
        const U32 margin_y = sizes.margin_y;
        const U32 render_w = sizes.render_w;
        const U32 render_h = sizes.render_h;
        // The traced rays' core: the picture grown by the band depth of field and glow can blur into it (the largest
        // blur radius in use, render pixels), at most the margin; none with both off. Glow's reach is its blur's
        // (LLPipeline::renderGlow: RenderGlowIterations passes each way of taps 3.5 steps out, and a texel of its
        // target); depth of field's largest circle of confusion is known only in its pass, so it takes the margin.
        U32 band_x = 0;
        U32 band_y = 0;
        if (LuminousRT::Life::tracing())
        {
            if (LLPipeline::sRenderGlow && LLPipeline::RenderGlowIterations > 0)
            {
                const S32 glow_pow = llclamp(LLPipeline::RenderGlowResolutionPow, 0, 10);
                const F32 glow_res = (F32)(1 << glow_pow);
                const F32 glow_rows = (F32)llmin(512, 1 << glow_pow);
                const F32 step = fabsf(LLPipeline::RenderGlowWidth) / glow_res * (glow_pow < 9 ? 0.5f : 1.f);
                const F32 passes = (F32)LLPipeline::RenderGlowIterations;
                band_x = (U32)ceilf(passes * (3.5f * step + 1.f / 512.f) * (F32)render_w);
                band_y = (U32)ceilf(passes * (3.5f * step + 1.f / glow_rows) * (F32)render_h);
            }
            if (LLPipeline::RenderDepthOfField || LuminousPhotoMode::depthOfField())
            {
                band_x = sizes.margin_x;
                band_y = sizes.margin_y;
            }
            band_x = llmin(band_x, sizes.margin_x);
            band_y = llmin(band_y, sizes.margin_y);
            if (band_x > 0 || band_y > 0)
            {
                LL_INFOS("LuminousRT") << "Traced rays also in the margin's band that depth of field and glow blur into the "
                                       << "picture: " << band_x << " x " << band_y << " render pixels" << LL_ENDL;
            }
        }
        const LuminousRT::Life::Core ray_core = { sizes.margin_x - band_x, sizes.margin_y - band_y, picture_w + 2 * band_x,
                                                  picture_h + 2 * band_y };
        LuminousRT::Life::setFrame(ray_core, (U32)frames, pieces_way ? tiles * tiles : 0);
        const F32 frame_scale = (F32)render_h / (F32)picture_h;
        // Widened for the sun: how much beyond the usual margin (the shafts keep their size in the picture)
        F32 sun_widening = 1.f;
        if (chosen.margin >= 2)
        {
            const Sizes usual = sizes_for(chosen.scale, 1);
            sun_widening = llmax(frame_scale / ((F32)usual.render_h / (F32)llmax(usual.picture_h, 1U)), 1.f);
            LL_INFOS("LuminousHDRSnapshot") << "The sun outside the picture's shape: the frame " << render_w << "x" << render_h
                                            << " round the " << picture_w << "x" << picture_h << " picture, "
                                            << sun_widening << " times the usual margin's" << LL_ENDL;
        }

        // At full resolution, whatever the live view renders at: held for all
        // the frames, so the targets are resized once each way, and the first
        // rawSnapshot draws one warm-up frame. The world view as rawSnapshot
        // will set it (no interface: the whole window) first, so that the
        // hold sizes the targets for it.
        gViewerWindow->updateWorldViewRect(true);
        LuminousPhotoMode::FullResolution full_resolution;
        // A picture larger than the window: its targets kept from frame to frame.
        LuminousPhotoMode::KeepSnapshotTargets keep_targets;

        sFrame = Frame();
        sFrameCount = 0;
        sCaptureError.clear();
        sFormat = format;
        sArmed = !eightBit(format);
        // Metal: the sizes the frames are read into the picture at, and the
        // render group's reads from an earlier render let go; this render's go
        // when it returns, however it ends.
        sPictureSizes = { render_w, render_h, picture_w, picture_h, out_w, out_h, margin_y };
        LuminousMetalRender::beginRender();
        struct EndMetalRender
        {
            ~EndMetalRender() { LuminousMetalRender::endRender(); }
        } end_metal_render;
        LLPointer<LLImageRaw> raw = new LLImageRaw;
        raw->enableOverSize(); // past 256 MB, as Firestorm's high-res snapshot
        std::vector<F32> png_sum;
        S32 png_frames = 0; // in png_sum: all, or those after averaging as light failed
        bool rendered = true;
        // The frames, each shifted by a fraction of a pixel and with fresh
        // noise, rendered back to back: the scene does not move between them,
        // as the viewer does no other work meanwhile.
        // Photo mode's snapshot shadow maps: allocated for the shot, and given
        // back after it.
        const bool big_shadows = LuminousPhotoMode::isOn();
        if (big_shadows)
        {
            LuminousPhotoMode::setSnapshotShadows(true, chosen.shadow);
            gPipeline.allocateShadowBuffer(gPipeline.mRT->screen.getWidth(), gPipeline.mRT->screen.getHeight());
        }
        // What that and the full resolution gave back -- the live view's
        // maps and targets, drawn -- deleted now, not after the first frame:
        // the main loop that would delete it waits for the render. No
        // texture unit may still think one of them bound. Metal's textures
        // go through its frame lifecycle, once the GPU is done with them.
        if (!LuminousMetal::metal())
        {
            LLImageGL::flushDeletedTextures();
        }
        for (U32 unit = 0; unit < LL_NUM_TEXTURE_LAYERS; ++unit)
        {
            gGL.getTexUnit(unit)->unbind(LLTexUnit::TT_TEXTURE);
        }
        gGL.getTexUnit(0)->activate();
        // A render that would take the viewer past what it may reach
        // (frame_limit above: the limit, or for a render on swap what was
        // reckoned for it) stops between frames, with a message.
        bool too_big = false;
        bool stopped = false;
        LuminousPhotoMode::setAccumulationFrames(frames); // for the lens and sun sampled across them
        // The margin: the view widened by the frame's extra height; put back after.
        LLViewerCamera* camera = LLViewerCamera::getInstance();
        const F32 view = camera->getView();
        // The lens is the live view's, whatever the margin and the picture's shape do to the camera's view
        const bool lens_view_set = LuminousPhotoMode::beginLensView(view);
        LL_INFOS("LuminousHDRSnapshot") << "Lens: " << LuminousPhotoMode::lensSummary() << LL_ENDL;
        if (margin_y > 0)
        {
            camera->setViewNoBroadcast(2.f * atanf(tanf(view * 0.5f) * frame_scale));
            LuminousPhotoMode::setFrameMargin(frame_scale);
            LuminousPhotoMode::setSunWidening(sun_widening);
        }
        // Averaged on the GPU as light, EXR too; with the setting off, EXR
        // reads every frame back as floats and sums them here.
        static LLCachedControl<bool> as_light(gSavedSettings, "LuminousSnapshotAverageAsLight", true);
        sAverage = as_light && frames > 1
            && (LuminousMetal::metal() ? LuminousMetal::on(LuminousMetal::Effect::Accumulation) : gLuminousAverageProgram.isComplete());
        sAverageFrames = frames;
        sCircuitPing.reset();
        sCircuitService.reset();
        sCircuitRender.reset();
        sCircuitsKept = false;
        sRendering = true; // Metal: frames whose eight bits are never read skip rawSnapshot's read
        // Everything the frames change, put back once they are done, on
        // every way out -- an exception from inside a frame included, which
        // is caught further out (whenSharp) by code that knows none of this.
        struct PutBack
        {
            LLViewerCamera* camera;
            F32 view;
            bool big_shadows;
            bool lens_view_set;
            bool done = false;
            void now()
            {
                if (done)
                {
                    return;
                }
                done = true;
                if (lens_view_set)
                {
                    LuminousPhotoMode::endLensView();
                }
                LuminousPhotoMode::setAccumulationFrame(-1);
                LuminousPhotoMode::setAccumulationFrames(0);
                LuminousPhotoMode::setFrameMargin(1.f);
                LuminousPhotoMode::setSunWidening(1.f);
                camera->setViewNoBroadcast(view);
                sArmed = false;
                sAverage = false;
                sRendering = false;
                if (sCircuitsKept)
                {
                    sCircuitsKept = false;
                    keepCircuits(true);
                }
                sShapedRender = false;
                sAverageTarget.release();
                // the effects' own targets, sized to the render: those drawn
                // live are made again at the live view's size
                LuminousPhotoMode::releaseRenderSizedTargets();
                if (big_shadows)
                {
                    LuminousPhotoMode::setSnapshotShadows(false);
                    gPipeline.allocateShadowBuffer(gPipeline.mRT->screen.getWidth(), gPipeline.mRT->screen.getHeight());
                }
                // Given back now, before the picture is encoded, as after
                // each frame: no unit may still think one of them bound.
                if (!LuminousMetal::metal())
                {
                    LLImageGL::flushDeletedTextures();
                }
                for (U32 unit = 0; unit < LL_NUM_TEXTURE_LAYERS; ++unit)
                {
                    gGL.getTexUnit(unit)->unbind(LLTexUnit::TT_TEXTURE);
                }
                gGL.getTexUnit(0)->activate();
                LuminousRT::Life::endRender(); // the scene released, the pause and the boost put back
            }
            ~PutBack()
            {
                now();
            }
        } put_back{ camera, view, big_shadows, lens_view_set };
        // A shape other than the window's is drawn into targets of the
        // picture's size, so that the frame is the picture and its effects
        // lie on it (rawSnapshot).
        {
            const F32 window_aspect = (F32)gViewerWindow->getWindowWidthRaw() / (F32)llmax(gViewerWindow->getWindowHeightRaw(), 1);
            const F32 aspect = chosenAspect();
            sShapedRender = aspect > 0.f && std::fabs(aspect - window_aspect) > 0.002f;
            // So is any size smaller than the window either way: rawSnapshot
            // would draw the window's and scale it, a frame TIFF and EXR do
            // not read.
            if (render_w < (U32)gViewerWindow->getWindowWidthRaw() || render_h < (U32)gViewerWindow->getWindowHeightRaw())
            {
                sShapedRender = true;
            }
        }
        if (pieces_way)
        {
            sShapedRender = true; // each piece's targets are its own size
        }
        U64 peak_footprint = 0; // before each frame and after the last, for the log
        // The peak the cost a pixel is learnt from: in one piece the same readings, but after traced reflections were
        // given up and the render drawn again untraced only the redraw's own, from the reading before its second
        // frame on (the given-up pass's targets and scene, let go at the restart, are freed once its first frame has
        // finished on the GPU)
        U64 learn_peak = 0;
        bool learn_skip = false;
        bool redrawn_untraced = false;
        // A traced render given up at the memory limit is drawn again untraced: the device lets the traced pass's
        // targets go only once the GPU has finished the frames that used them, so the footprint read before the
        // redraw's first frame still holds them. The limit is tested again from the redraw's second frame on
        // (macOS's critical memory pressure from its first).
        bool limit_after_redraw = false;
        const auto restart_learning = [&]()
        {
            if (!LuminousRT::Life::tracing())
            {
                learn_peak = 0;
                learn_skip = true;
                redrawn_untraced = true;
            }
        };

        // ---- In pieces.
        // The exposure is metered first on the whole view at about the window's size. Then the frame is cut into
        // tiles x tiles cores, each drawn with an overlap round it (LuminousRenderPiecesOverlap, a share of the
        // picture's height on each side) as a part of the same camera's view (piece()), all its frames before the
        // next; each piece's frames end with their light (LLPipeline::renderFinalize), averaged, and the core stored
        // at its place in the whole frame (takePiece). Then the targets the pieces used are let go and the whole
        // picture is finished once at the frame's size: LLPipeline::renderFinalize on the pieces' light, with the
        // sun shafts, the vignette, the lens, the read of a TIFF or EXR, tonemapping and glow.
        auto render_pieces = [&]() -> bool
        {
            static LLCachedControl<F32> overlap_setting(gSavedSettings, "LuminousRenderPiecesOverlap", 0.1f);
            const U32 ov = (U32)ll_round(llclamp((F32)overlap_setting(), 0.f, 0.5f) * (F32)picture_h);
            const U32 core_w = (render_w + tiles - 1) / tiles;
            const U32 core_h = (render_h + tiles - 1) / tiles;
            const U32 piece_w = core_w + 2 * ov;
            const U32 piece_h = core_h + 2 * ov;
            if (piece_w > most || piece_h > most)
            {
                error = llformat("a piece of %u x %u is larger than the GPU's largest texture", piece_w, piece_h);
                return false;
            }
            struct LetGo
            {
                ~LetGo()
                {
                    if (LuminousRT::Life::tracing())
                    {
                        LuminousRT::Life::setPiece(LuminousRT::Life::Piece());
                    }
                    sPiece = Piece();
                    sFinishing = false;
                    sPiecesDrawing = false;
                    sWhole.screen.release();
                    sWhole.deferredScreen.release();
                    sWhole.deferredLight.release();
                    sKeepWholeSceneMap = false;
                    sWholeSceneMapHeld = false;
                    LuminousMetal::wholeSceneMapDrawn(nullptr, false);
                    sWholeSceneMap.release();
                }
            } let_go;
            // The whole frame: the light, and the depth it shares with deferredScreen (whose colour is unused).
            if (!sWhole.deferredScreen.allocate(render_w, render_h, GL_R8, true) || !sWhole.screen.allocate(render_w, render_h, GL_RGBA16F))
            {
                error = llformat("no %u x %u targets for the whole picture", render_w, render_h);
                return false;
            }
            sWhole.deferredScreen.shareDepthBuffer(sWhole.screen);
            sWhole.width = render_w;
            sWhole.height = render_h;
            LL_INFOS("LuminousHDRSnapshot") << "Pieces: " << tiles << " x " << tiles << " of " << piece_w << "x" << piece_h
                << " (core " << core_w << "x" << core_h << ", overlap " << ov << ") for a frame of " << render_w << "x"
                << render_h << ", the picture " << picture_w << "x" << picture_h << LL_ENDL;

            sPiecesDrawing = true;
            // The exposure, metered on the whole view at about the window's size, in the frame's shape. Its scene
            // map is kept for the pieces' screen-space reflections (wholeSceneMap).
            {
                static LLCachedControl<bool> whole_reflections(gSavedSettings, "LuminousRenderPiecesWholeReflections", true);
                const F32 fit = llmin(1.f, llmin((F32)gViewerWindow->getWindowWidthRaw() / (F32)render_w,
                                                 (F32)gViewerWindow->getWindowHeightRaw() / (F32)render_h));
                const U32 meter_w = llmax((U32)ll_round(render_w * fit), 16U);
                const U32 meter_h = llmax((U32)ll_round(render_h * fit), 16U);
                const bool armed = sArmed;
                const bool average = sAverage;
                sArmed = false;
                sAverage = false;
                LuminousPhotoMode::setAccumulationFrame(0);
                LuminousPhotoMode::askWarmUp();
                sWholeSceneMapHeld = false;
                sKeepWholeSceneMap = whole_reflections() && tiles > 1; // one piece already holds the whole frame
                const bool metered = gViewerWindow->rawSnapshot(raw, meter_w, meter_h, false, false, false, false, false, false,
                                                                false, LLSnapshotModel::SNAPSHOT_TYPE_COLOR, S32_MAX);
                sKeepWholeSceneMap = false;
                sArmed = armed;
                sAverage = average;
                if (metered)
                {
                    LL_INFOS("LuminousHDRSnapshot") << "Pieces: screen-space reflections read "
                        << (sWholeSceneMapHeld ? llformat("the whole view's scene map of %ux%u", sWholeSceneMap.getWidth(),
                                                          sWholeSceneMap.getHeight())
                                               : std::string("each piece's own scene map")) << LL_ENDL;
                }
                if (!metered)
                {
                    error = "the exposure could not be metered";
                    return false;
                }
            }

            LLTimer all_timer;
            S32 index = 0;
            const S32 count = (S32)(tiles * tiles);
            // Traced reflections: each piece's part of the ray core, in its own frame's pixels, and its origin in the
            // whole frame, which keys its rays as in one piece. A traced render given up or narrowed in any piece is
            // drawn again from the first piece, so no picture mixes pieces of two ways.
            bool again = true;
            while (again)
            {
                again = false;
                index = 0;
                sPiecesStored = 0;
                sWholeViewNoted = false;
                for (U32 j = 0; j < tiles && !again; ++j) // rows, bottom first
                {
                    for (U32 i = 0; i < tiles && !again; ++i)
                    {
                        const U32 x0 = i * core_w;
                        const U32 y0 = j * core_h;
                        if (x0 >= render_w || y0 >= render_h)
                        {
                            continue;
                        }
                        const U32 cw = llmin(core_w, render_w - x0);
                        const U32 ch = llmin(core_h, render_h - y0);
                        sPiece = Piece();
                        sPiece.active = true;
                        sPiece.frameWidth = render_w;
                        sPiece.frameHeight = render_h;
                        sPiece.frameAspect = (F32)render_w / (F32)render_h;
                        sPiece.scaleX = (F32)render_w / (F32)piece_w;
                        sPiece.scaleY = (F32)render_h / (F32)piece_h;
                        sPiece.centreX = (2.f * ((F32)x0 - (F32)ov) + (F32)piece_w) / (F32)render_w - 1.f;
                        sPiece.centreY = (2.f * ((F32)y0 - (F32)ov) + (F32)piece_h) / (F32)render_h - 1.f;
                        sPieceStore = { piece_w, piece_h, ov, ov, x0, y0, cw, ch };
                        if (LuminousRT::Life::tracing())
                        {
                            LuminousRT::Life::setPiece(rayPiece((U32)index, (U32)count, x0, y0, cw, ch, ov, render_w, render_h,
                                                                ray_core));
                        }
                        LuminousPhotoMode::askWarmUp();
                        LLTimer timer;
                        const S32 stored = sPiecesStored;
                        for (S32 f = 0; f < frames && rendered; ++f)
                        {
                            if (sProgress && (LuminousPictureView::pollStop() || LuminousRT::Life::stopAsked()))
                            {
                                LL_INFOS("LuminousHDRSnapshot") << "Render stopped in piece " << index + 1 << " of " << count << LL_ENDL;
                                stopped = true;
                                return false;
                            }
                            const U64 footprint = footprintBytes();
                            peak_footprint = llmax(peak_footprint, footprint);
                            const S32 pressure = memoryPressure();
                            const bool test_full = LuminousRT::Life::tracing() && LuminousRT::Life::testFootprintReached();
                            // the redraw's first frame after the limit: what the traced render held still counts (above)
                            const bool over_limit = footprint > frame_limit && !limit_after_redraw;
                            if (footprint > frame_limit && limit_after_redraw && pressure < 4)
                            {
                                LL_INFOS("LuminousHDRSnapshot") << "Piece " << index + 1 << " of " << count << ", frame " << f
                                    << " drawn again untraced at " << footprint / (1024 * 1024) << " MB of " << frame_limit / (1024 * 1024)
                                    << " MB allowed: the traced render's memory goes as this frame ends, the limit is tested from the next"
                                    << LL_ENDL;
                            }
                            if (over_limit || pressure >= 4 || test_full)
                            {
                                LL_WARNS("LuminousHDRSnapshot") << "Render stopped in piece " << index + 1 << " of " << count << ", frame "
                                    << f << ": the viewer uses " << footprint / (1024 * 1024) << " MB of " << frame_limit / (1024 * 1024)
                                    << " MB allowed, macOS's memory pressure " << pressure << (test_full ? " (a test)" : "") << LL_ENDL;
                                if (LuminousRT::Life::tracing())
                                {
                                    LuminousRT::Life::fail(LuminousRT::Life::Failure::Memory,
                                        llformat("the viewer reached its memory limit during the traced render (%llu MB of %llu MB)",
                                                 (unsigned long long)(footprint >> 20), (unsigned long long)(frame_limit >> 20)));
                                    if (LuminousRT::Life::restartFromStart())
                                    {
                                        limit_after_redraw = !LuminousRT::Life::tracing();
                                        again = true;
                                        break;
                                    }
                                }
                                too_big = true;
                                return false;
                            }
                            LuminousPhotoMode::setAccumulationFrame(frames > 1 ? f : -1);
                            sAverageFrame = f;
                            rendered = gViewerWindow->rawSnapshot(raw, piece_w, piece_h, false, false, false, false, false, false, false,
                                                                  LLSnapshotModel::SNAPSHOT_TYPE_COLOR, S32_MAX);
                            limit_after_redraw = false;
                            if (rendered && LuminousRT::Life::stopAsked())
                            {
                                LL_INFOS("LuminousHDRSnapshot") << "Render stopped in piece " << index + 1 << " of " << count << LL_ENDL;
                                stopped = true;
                                return false;
                            }
                            if (rendered && LuminousRT::Life::restartFromStart())
                            {
                                again = true;
                                break;
                            }
                            if (sProgress && rendered)
                            {
                                showProgress((F32)(index * frames + f + 1) / (F32)(count * frames + 1),
                                                                 llformat("Piece %d of %d, frame %d of %d", index + 1, count, f + 1, frames), true);
                            }
                            for (U32 unit = 0; unit < LL_NUM_TEXTURE_LAYERS; ++unit)
                            {
                                gGL.getTexUnit(unit)->unbind(LLTexUnit::TT_TEXTURE);
                            }
                            gGL.getTexUnit(0)->activate();
                            LLAppViewer::instance()->pingMainloopTimeout("LuminousHDRSnapshot");
                            keepCircuits(false);
                        }
                        if (again)
                        {
                            LL_INFOS("LuminousHDRSnapshot") << "The render is drawn again from its first piece" << LL_ENDL;
                            break;
                        }
                        if (!rendered || !sCaptureError.empty() || sPiecesStored != stored + 1)
                        {
                            error = !sCaptureError.empty() ? sCaptureError : std::string("a piece was not drawn");
                            return false;
                        }
                        ++index;
                        LL_INFOS("LuminousHDRSnapshot") << "Piece " << index << " of " << count << " in "
                                                        << timer.getElapsedTimeF64().value() << " s" << LL_ENDL;
                    }
                }
            }
            if (LuminousRT::Life::tracing())
            {
                LuminousRT::Life::setPiece(LuminousRT::Life::Piece());
            }
            sPiece = Piece();
            peak_footprint = llmax(peak_footprint, footprintBytes());
            if (sProgress)
            {
                showProgress((F32)(count * frames) / (F32)(count * frames + 1), "Finishing", true);
            }
            const F64 extra = eightBit(format) ? 7.0 : (format == TIFF16 ? 16.0 : 0.0);
            const U64 finish_need = (U64)((F64)render_w * render_h * (FINISH_BYTES_A_PIXEL + extra))
                                  + LuminousMetalRender::readBytes(out_w, out_h, eightBit(format), format == EXR);
            return finishPieces(render_w, render_h, frames, format, raw.get(), all_timer, peak_footprint, finish_need, frame_limit,
                                too_big, error);
        };
        if (pieces_way)
        {
            rendered = render_pieces();
            if (!rendered && !stopped && !too_big)
            {
                put_back.now();
                if (error.empty())
                {
                    error = "the pieces were not drawn";
                }
                return false;
            }
        }
        for (S32 f = 0; !pieces_way && f < frames && rendered; ++f)
        {
            // Stop, or Esc, on the overlay: taken from the queue here, as the
            // main loop that would handle them waits for the render
            if (sProgress && (LuminousPictureView::pollStop() || LuminousRT::Life::stopAsked()))
            {
                LL_INFOS("LuminousHDRSnapshot") << "Render stopped after " << f << " of " << frames << " frames" << LL_ENDL;
                stopped = true;
                break;
            }
            // Before every frame, the first too: a viewer already past the
            // limit does not begin. macOS's figure unread (0), there is no
            // limit, and the log says so.
            const U64 footprint = footprintBytes();
            peak_footprint = llmax(peak_footprint, footprint);
            if (!learn_skip)
            {
                learn_peak = llmax(learn_peak, footprint);
            }
            learn_skip = false;
            if (footprint == 0 && f == 0)
            {
                LL_WARNS("LuminousHDRSnapshot") << "The viewer's memory footprint could not be read: no memory limit for this render" << LL_ENDL;
            }
            const S32 pressure = memoryPressure();
            const bool test_full = LuminousRT::Life::tracing() && LuminousRT::Life::testFootprintReached();
            // the redraw's first frame after the limit: what the traced render held still counts (above)
            const bool over_limit = footprint > frame_limit && !limit_after_redraw;
            if (footprint > frame_limit && limit_after_redraw && pressure < 4)
            {
                LL_INFOS("LuminousHDRSnapshot") << "Frame " << f << " drawn again untraced at " << footprint / (1024 * 1024)
                    << " MB of " << frame_limit / (1024 * 1024) << " MB allowed: the traced render's memory goes as this "
                    << "frame ends, the limit is tested from the next" << LL_ENDL;
            }
            if (over_limit || pressure >= 4 || test_full)
            {
                LL_WARNS("LuminousHDRSnapshot") << "Render stopped after " << f << " of " << frames << " frames: the viewer uses "
                    << footprint / (1024 * 1024) << " MB of " << frame_limit / (1024 * 1024) << " MB allowed, macOS's memory pressure "
                    << pressure << (test_full ? " (a test)" : "") << LL_ENDL;
                // Traced: given up, and the whole render drawn again untraced (the scene released)
                if (LuminousRT::Life::tracing())
                {
                    LuminousRT::Life::fail(LuminousRT::Life::Failure::Memory,
                        llformat("the viewer reached its memory limit during the traced render (%llu MB of %llu MB)",
                                 (unsigned long long)(footprint >> 20), (unsigned long long)(frame_limit >> 20)));
                    if (LuminousRT::Life::restartFromStart())
                    {
                        limit_after_redraw = !LuminousRT::Life::tracing();
                        restart_learning();
                        png_sum.clear();
                        png_frames = 0;
                        f = -1;
                        continue;
                    }
                }
                too_big = true;
                break;
            }
            LuminousPhotoMode::setAccumulationFrame(frames > 1 ? f : -1);
            sAverageFrame = f;
            rendered = gViewerWindow->rawSnapshot(raw, render_w, render_h,
                                                  false /*keep_window_aspect*/, false /*is_texture*/,
                                                  false /*show_ui*/, false /*show_hud*/,
                                                  false /*do_rebuild*/, false /*no_post*/, false /*show_balance*/,
                                                  LLSnapshotModel::SNAPSHOT_TYPE_COLOR, S32_MAX);
            limit_after_redraw = false;
            // A teleport, quit or logout during a traced frame ends the render as stopped
            if (rendered && LuminousRT::Life::stopAsked())
            {
                LL_INFOS("LuminousHDRSnapshot") << "Render stopped after " << f + 1 << " of " << frames << " frames" << LL_ENDL;
                stopped = true;
                break;
            }
            // Traced reflections given up (untraced) or narrowed (traced) during a frame: the whole render again from
            // its first frame, so a picture never mixes frames of two ways
            if (rendered && LuminousRT::Life::restartFromStart())
            {
                restart_learning();
                png_sum.clear();
                png_frames = 0;
                f = -1;
                continue;
            }
            if (sProgress && rendered)
            {
                // how far, shown at once: the main loop waits for the render
                showProgress((F32)(f + 1) / (F32)frames,
                                                 frames > 1 ? llformat("Rendering %d of %d", f + 1, frames) : std::string("Rendering"), true);
            }
            if (rendered && eightBit(format) && frames > 1 && !sAverage && !raw->isBufferInvalid())
            {
                const size_t n = (size_t)raw->getWidth() * raw->getHeight() * raw->getComponents();
                if (png_sum.size() != n)
                {
                    try
                    {
                        png_sum.assign(n, 0.f);
                    }
                    catch (const std::bad_alloc&)
                    {
                        put_back.now();
                        error = "not enough memory to average the frames";
                        return false;
                    }
                }
                const U8* data = raw->getData();
                for (size_t i = 0; i < n; ++i)
                {
                    png_sum[i] += data[i];
                }
                ++png_frames;
            }
            // What the frame gave back is deleted now: the main loop, which
            // would delete it, does not run until the render is done. The
            // read-back has waited for the GPU, so none of it is in use.
            // No texture unit may still think one of them bound: a name
            // deleted now can come back for a new texture next frame. On
            // Metal the frame lifecycle frees them once the GPU is done.
            if (!LuminousMetal::metal())
            {
                LLImageGL::flushDeletedTextures();
            }
            for (U32 unit = 0; unit < LL_NUM_TEXTURE_LAYERS; ++unit)
            {
                gGL.getTexUnit(unit)->unbind(LLTexUnit::TT_TEXTURE);
            }
            gGL.getTexUnit(0)->activate();
            LLAppViewer::instance()->pingMainloopTimeout("LuminousHDRSnapshot");
            keepCircuits(false);
        }
        {
            const U64 footprint_end = footprintBytes();
            peak_footprint = llmax(peak_footprint, footprint_end);
            learn_peak = llmax(learn_peak, footprint_end);
        }
#if LL_RHI_METAL
        // Metal: what the device holds after the frames, its largest groups first, on one line
        if (LL::RHI::Device* device = LL::RHI::viewerDevice())
        {
            const std::string census = LL::RHI::metalMemoryCensus(*device, 40);
            if (!census.empty())
            {
                LL_INFOS("LuminousRenderMemory") << "After the frames: " << census << LL_ENDL;
            }
        }
#endif
        LL_INFOS("LuminousHDRSnapshot") << "Frames at " << render_w << "x" << render_h << ": the viewer at most "
                                        << peak_footprint / (1024 * 1024) << " MB of " << memory_limit / (1024 * 1024)
                                        << " MB allowed" << LL_ENDL;

        // What this render cost a pixel above the scene, learnt for the next
        // one: the shadow maps out, 15 % on top for what falls between the
        // readings (each before a frame, and after the last). The effects on
        // decide it -- about 140 with all of them on, fewer less -- and the
        // limit between frames still catches a change since.
        // Only from a render larger than the window, which is what the
        // estimate decides: at the window's size the shadow maps are most of
        // the cost, and what is left over reads as 70-76 bytes a pixel where
        // renders at twice the window cost 95-135.
        {
            const U64 pixels = (U64)render_w * render_h;
            // a render given up mid-way and drawn again untraced learns as an untraced one: from the redraw's own
            // peak, above the footprint before the scene was built (the scene let go at the restart), with no traced
            // term taken out
            const U64 learn_base = redrawn_untraced && footprint_untraced > 0 ? footprint_untraced : footprint_now;
            if (!stopped && !too_big && rendered && learn_base > 0 && learn_peak > learn_base && pixels >= 2000000
                && chosen.scale > 1.01f && !pieces_way)
            {
                // a traced render's pass is a term of its own in the estimate: not learnt as the render's
                const bool traced_to_end = LuminousRT::Life::tracing();
                const U64 learnt_rt_fixed = traced_to_end ? rt_fixed_bytes : 0;
                const U64 learnt_rt_pixel = traced_to_end ? rt_pixel_bytes : 0;
                const F64 cost = ((F64)(learn_peak - learn_base) - (F64)render_shadow_bytes - (F64)learnt_rt_fixed) / (F64)pixels
                                 - (F64)learnt_rt_pixel
                                 - (LuminousMetal::metal()
                                        ? (F64)LuminousMetalRender::readBytes(out_w, out_h, eightBit(format), format == EXR) / (F64)pixels
                                        : (eightBit(format) ? 0.0 : 20.0));
                F32 learnt = (F32)llclamp(cost * 1.15, 70.0, 220.0);
                // a redraw's readings follow the pass given up: its figure may raise the estimate, not lower it
                const bool kept = redrawn_untraced && learnt < bytes_setting();
                if (kept)
                {
                    learnt = bytes_setting();
                }
                gSavedSettings.setF32("LuminousRenderBytesPerPixel", learnt);
                LL_INFOS("LuminousHDRSnapshot") << "This render cost about " << (S32)ll_round(cost) << " bytes a pixel above the scene; "
                                                << "the next estimate takes " << (S32)ll_round(learnt)
                                                << (kept ? " (kept: a render drawn again untraced does not lower it)" : "")
                                                << (rtOption() || redrawn_untraced
                                                        ? llformat("; learnt from a peak of %llu MB above %llu MB",
                                                                   (unsigned long long)(learn_peak >> 20),
                                                                   (unsigned long long)(learn_base >> 20))
                                                        : std::string())
                                                << LL_ENDL;
            }
        }
        put_back.now();
        if (stopped)
        {
            error = "stopped";
            return false;
        }
        if (too_big)
        {
            sSwapStoppedLarge = on_swap && chosen.scale > 1.01f;
            // Full detail loads the scene finer first, and a busy region is
            // most of the memory then: say so.
            // more frames do not cost more: they reuse the same targets
            error = std::string("this region and the render together need more memory than this Mac has free.")
                + (sFullTextures ? " Try without Full detail on the Render tab."
                   : chosen.scale > 1 ? (custom ? " Try a smaller size on the Render tab." : " Try the window's size on the Render tab.") : "")
                + QUIT_OTHER_APPS;
            return false;
        }

        if (eightBit(format))
        {
            if (!rendered || raw->isBufferInvalid())
            {
                error = "the frame was not rendered";
                return false;
            }
            if (frames > 1 && !png_sum.empty() && png_frames > 0)
            {
                // by the frames summed, not all of them: averaging as light
                // that fails part way leaves only the later ones here
                U8* data = raw->getData();
                for (size_t i = 0; i < png_sum.size(); ++i)
                {
                    data[i] = (U8)llclamp(ll_round(png_sum[i] / (F32)png_frames), 0, 255);
                }
            }
            LL_INFOS("LuminousHDRSnapshot") << "Frame " << raw->getWidth() << "x" << raw->getHeight() << ", rendered at "
                                            << render_w << "x" << render_h << ", the picture " << picture_w << "x" << picture_h << LL_ENDL;
            if (margin_y > 0 && raw->getWidth() >= (S32)picture_w && raw->getHeight() >= (S32)picture_h)
            {
                // the picture from the frame's middle (the frame may come out
                // a pixel or two wider than asked; its pixels are the same size)
                const U32 frame_w = (U32)raw->getWidth();
                const U32 cut_x = (frame_w - picture_w) / 2;
                const U32 cut_y = ((U32)raw->getHeight() - picture_h) / 2;
                const S32 c = raw->getComponents();
                // made empty and allowed past 256 MB before its buffer is
                // made: the constructor that takes a size refuses a larger one
                LLPointer<LLImageRaw> cut = new LLImageRaw;
                cut->enableOverSize();
                if (!cut->resize((U16)picture_w, (U16)picture_h, (S8)c))
                {
                    error = "not enough memory to cut the picture from its margin";
                    return false;
                }
                const U8* src = raw->getData();
                U8* dst = cut->getData();
                for (U32 y = 0; y < picture_h; ++y)
                {
                    memcpy(dst + (size_t)y * picture_w * c, src + ((size_t)(y + cut_y) * frame_w + cut_x) * c,
                           (size_t)picture_w * c);
                }
                raw = cut;
            }
            if ((raw->getWidth() != (S32)out_w || raw->getHeight() != (S32)out_h) && !raw->scale(out_w, out_h))
            {
                error = "not enough memory to scale the picture";
                return false;
            }
            // A photo booth's picture before the last: kept for the strip, laid round all four after the last
            if (sBooth.on && sBooth.shot + 1 < boothShots())
            {
                sBooth.eight.push_back(raw);
                ++sBooth.shot;
                LL_INFOS("LuminousHDRSnapshot") << "Photo booth: picture " << sBooth.shot << " of " << boothShots() << ", "
                                                << raw->getWidth() << "x" << raw->getHeight() << ", kept" << LL_ENDL;
                return true;
            }
            // A frame: the framed picture from here on -- the file, the picture shown and what is sent on
            std::unique_ptr<LuminousPrintFrames::Painter> painter;
            if (frame != LuminousPrintFrames::NONE && !frameEightBit(frame, raw, painter, error))
            {
                return false;
            }
            if (sKeep)
            {
                *sKeep = raw;
                LL_INFOS("LuminousHDRSnapshot") << "Picture " << raw->getWidth() << "x" << raw->getHeight() << ", " << frames
                                                << " frames" << LL_ENDL;
                return true;
            }
            if (sShow)
            {
                *sShow = raw; // the picture itself: nothing changes it after this
            }
            if (sProgress)
            {
                showProgress(1.f, "Saving...", true);
            }
            LLPointer<LLImageFormatted> file;
            if (format == JPEG8)
            {
                // Always quality 95: it looks as the picture does, and 100 is
                // far larger for nothing seen.
                file = new LLImageJPEG(95);
            }
            else if (format == BMP8)
            {
                file = new LLImageBMP;
            }
            else
            {
                file = new LLImagePNG;
            }
            file->enableOverSize();
            LLTimer timer;
            // a framed PNG clear past its frame's shape (an Insta print's, a slide's or a cabinet card's rounded
            // corners); every other file as the picture is
            LLPointer<LLImageRaw> written = raw;
            if (painter && format != JPEG8 && format != BMP8)
            {
                if (LLPointer<LLImageRaw> clear = clearOutside(raw, *painter))
                {
                    written = clear;
                }
            }
            if (!file->encode(written, 0.f) || !file->save(path))
            {
                error = "could not write " + path;
                return false;
            }
            LL_INFOS("LuminousHDRSnapshot") << (format == JPEG8 ? "JPEG " : format == BMP8 ? "BMP " : "PNG ")
                                            << raw->getWidth() << "x" << raw->getHeight() << ", " << frames << " frames, written in "
                                            << timer.getElapsedTimeF32().value() << " s: " << path << LL_ENDL;
            if (sShowFrame && sShow && painter && painter->layout().shaped)
            {
                *sShowFrame = std::move(painter); // the picture shown clear past the frame's shape (saveTo)
            }
            return true;
        }

        if (!sCaptureError.empty())
        {
            error = sCaptureError;
            return false;
        }
        // On Metal the frames are read by the render group: sFrame keeps only
        // the size read (captureMetal).
        if (!rendered || (LuminousMetal::metal() ? sFrame.width == 0 : sFrame.rgb.empty()))
        {
            error = "the frame was not rendered";
            return false;
        }
        // The frame read must be the one asked for: one rendered in tiles,
        // or at another size, would be resampled without a word.
        if (margin_y > 0 ? (sFrame.width < picture_w || sFrame.height < picture_h || sFrame.width > render_w + 64)
                         : (sFrame.width != render_w || sFrame.height != render_h))
        {
            const LLRect window = gViewerWindow->getWorldViewRectRaw();
            error = render_w > (U32)window.getWidth() || render_h > (U32)window.getHeight()
                ? llformat("it is too large to render in one piece (%u x %u)", render_w, render_h)
                : llformat("the frame came out %u x %u, not %u x %u", sFrame.width, sFrame.height, render_w, render_h);
            return false;
        }

        if (sFrameCount > 1 && !LuminousMetal::metal())
        {
            const F32 scale = 1.f / (F32)sFrameCount;
            for (F32& v : sFrame.rgb)
            {
                v *= scale;
            }
        }
        std::vector<F32> picture;
        // What the picture's values are multiplied by when written and shown:
        // the render's exposure for the light, read back as it was drawn on
        // OpenGL; on Metal the light comes back at its exposure already.
        F32 picture_scale = sExposure;
        if (LuminousMetal::metal())
        {
            // The frames were cut and reduced to the picture on the GPU, top
            // row first, and averaged here as their reads came in.
            F32 metered = 1.f;
            if (!LuminousMetalRender::takePicture(picture, out_w, out_h, metered, error))
            {
                return false;
            }
            sExposure = sExposureScale * metered;
            picture_scale = format == EXR ? 1.f : sExposure;
        }
        else
        try
        {
            if (margin_y > 0)
            {
                // The picture from the frame's middle, moved down in place:
                // each row lands at or below where it was read, so no second
                // buffer the picture's size (637 MB at twice a 5K window).
                const U32 cut_x = (sFrame.width - picture_w) / 2;
                const U32 cut_y = (sFrame.height - picture_h) / 2;
                for (U32 y = 0; y < picture_h; ++y)
                {
                    memmove(&sFrame.rgb[(size_t)y * picture_w * 3], &sFrame.rgb[((size_t)(y + cut_y) * sFrame.width + cut_x) * 3],
                            (size_t)picture_w * 3 * sizeof(F32));
                }
                sFrame.rgb.resize((size_t)picture_w * picture_h * 3);
                sFrame.width = picture_w;
                sFrame.height = picture_h;
            }
            if (sFrame.width == out_w && sFrame.height == out_h)
            {
                // Nothing to reduce: not copied, only turned top row first in
                // place, as reduce() gives it; GL reads the bottom row first.
                picture = std::move(sFrame.rgb);
                const size_t row = (size_t)out_w * 3;
                F32* rows = picture.data();
                for (U32 y = 0; y < out_h / 2; ++y)
                {
                    std::swap_ranges(rows + y * row, rows + (y + 1) * row, rows + (out_h - 1 - y) * row);
                }
            }
            else
            {
                reduce(sFrame, picture_w, picture_h, out_w, out_h, picture);
            }
        }
        catch (const std::bad_alloc&)
        {
            error = "not enough memory";
            return false;
        }
        sFrame = Frame();
        // A photo booth's picture before the last: kept for the strip, with its size and an EXR's scale
        if (sBooth.on && sBooth.shot + 1 < boothShots())
        {
            sBooth.light.push_back(std::move(picture));
            sBooth.sizes.push_back(out_w);
            sBooth.sizes.push_back(out_h);
            sBooth.scales.push_back(llmax(picture_scale, 1e-6f));
            ++sBooth.shot;
            LL_INFOS("LuminousHDRSnapshot") << "Photo booth: picture " << sBooth.shot << " of " << boothShots() << ", " << out_w
                                            << "x" << out_h << ", kept" << LL_ENDL;
            return true;
        }
        // A frame: the framed picture is shown and written in the picture's place
        U32 file_w = out_w;
        U32 file_h = out_h;
        std::unique_ptr<LuminousPrintFrames::Painter> painter;
        if (frame != LuminousPrintFrames::NONE
            && !frameFloat(frame, picture, file_w, file_h, format == EXR ? llmax(picture_scale, 1e-6f) : 0.f, painter, error))
        {
            return false;
        }

        if (sShow)
        {
            // An eight-bit copy to show, bottom row first as images are: the
            // TIFF's values are the finished picture's; the EXR's are light,
            // shown at the render's exposure, clipped -- without the Look's
            // tone, which an EXR leaves to its editor. Made empty and allowed
            // past 256 MB before its buffer is made. Without memory for it the
            // file is still written, and the overlay keeps it to download.
            LLPointer<LLImageRaw> shown = new LLImageRaw;
            shown->enableOverSize();
            if (!shown->resize((U16)file_w, (U16)file_h, 3))
            {
                LL_WARNS("LuminousHDRSnapshot") << "No memory for the " << file_w << "x" << file_h
                                                << " picture to show; only the file is kept" << LL_ENDL;
            }
            else
            {
                U8* data = shown->getData();
                for (U32 y = 0; y < file_h; ++y)
                {
                    const F32* src = &picture[(size_t)y * file_w * 3];
                    U8* dst = data + (size_t)(file_h - 1 - y) * file_w * 3;
                    for (U32 i = 0; i < file_w * 3; ++i)
                    {
                        F32 v = src[i];
                        if (format == EXR)
                        {
                            v = llclamp(v * picture_scale, 0.f, 1.f);
                            v = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.f / 2.4f) - 0.055f;
                        }
                        dst[i] = (U8)ll_round(llclamp(v, 0.f, 1.f) * 255.f);
                    }
                }
                *sShow = shown;
            }
        }

        if (sProgress)
        {
            showProgress(1.f, "Saving...", true);
        }
        const bool written = format == EXR ? writeEXR(path, file_w, file_h, picture, picture_scale)
                                           : writeTIFF16(path, file_w, file_h, picture);
        if (!written)
        {
            error = "could not write " + path;
            return false;
        }
        LL_INFOS("LuminousHDRSnapshot") << (format == EXR ? "EXR" : "16-bit TIFF") << " " << file_w << "x" << file_h
                                        << " from " << frames << " frames of " << render_w << "x" << render_h << ", exposure " << sExposure
                                        << ": " << path << LL_ENDL;
        if (sShowFrame && sShow && sShow->notNull() && painter && painter->layout().shaped)
        {
            *sShowFrame = std::move(painter); // the copy shown clear past the frame's shape (saveTo)
        }
        return true;
    }

    bool wantsFullTextures()
    {
        return sFullTextures;
    }

    F32 fullDetailAreaScale()
    {
        if (!sFullTextures)
        {
            return 1.f;
        }
        // The picture's pixels per pixel of the window, the margin included:
        // a texture as fine as the picture shows it. A texture large on
        // screen still loads at full size. A custom size smaller than the
        // window loads as the window's does. Asked for every texture
        // updated: the size once a frame.
        static LLCachedControl<bool> margin(gSavedSettings, "LuminousSnapshotMargin", true);
        static U32 frame = 0;
        static F32 scale = 1.f;
        if (frame != gFrameCount)
        {
            frame = gFrameCount;
            scale = llmax(chosenScale(), 1.f);
        }
        const F32 side = scale * (margin() && LuminousPhotoMode::isOn() ? 1.2f : 1.f);
        return side * side;
    }

    F32 textureAreaScale(bool on_screen)
    {
        if (on_screen && sFullTextures)
        {
            return fullDetailAreaScale(); // the picture's pixels, which the window's are part of
        }
        static LLCachedControl<bool> by_points(gSavedSettings, "LuminousTextureDetailByPoints", true);
        if (!by_points() || !gHiDPISupport || !gViewerWindow || !gViewerWindow->getWindow())
        {
            return 1.f;
        }
        // Asked for every texture updated: the backing scale once a frame.
        static U32 frame = 0;
        static F32 scale = 1.f;
        if (frame != gFrameCount)
        {
            frame = gFrameCount;
            const F32 backing = llmax(gViewerWindow->getWindow()->getSystemUISize(), 1.f);
            scale = 1.f / (backing * backing);
        }
        return scale;
    }

    bool fullDetailWaiting()
    {
        return sWaiting;
    }

    bool forgetOutOfView()
    {
        static LLFrameTimer timer;
        static bool forget = false;
        if (LLStartUp::getStartupState() < STATE_STARTED)
        {
            return false;
        }
        if (timer.getElapsedTimeF32() < 0.5f)
        {
            return forget;
        }
        timer.reset();
        static LLCachedControl<F32> share(gSavedSettings, "LuminousTextureForgetShare", 0.5f);
        const U64 footprint = footprintBytes();
        const U64 limit = (U64)((F64)gSysMemory.getPhysicalMemoryKB().value() * 1024.0 * llclamp((F64)share(), 0.05, 1.0));
        const bool was = forget;
        forget = share() > 0.f && footprint > limit;
        if (forget != was)
        {
            LL_INFOS("LuminousHDRSnapshot") << (forget ? "Textures out of view let go of their largest size" : "Textures out of view keep their largest size again")
                << ": the viewer at " << footprint / (1024 * 1024) << " MB, " << limit / (1024 * 1024) << " MB the mark" << LL_ENDL;
        }
        return forget;
    }

    namespace
    {
        void customSizeFor(S32 shape, bool portrait, U32& width, U32& height); // below
    }

    const Piece& piece()
    {
        return sPiece;
    }

    LLRenderTarget* wholeSceneMapToKeep()
    {
        return sKeepWholeSceneMap ? &sWholeSceneMap : nullptr;
    }

    void wholeSceneMapKept()
    {
        sWholeSceneMapHeld = sKeepWholeSceneMap;
    }

    LLRenderTarget* wholeSceneMap()
    {
        return sPiece.active && sWholeSceneMapHeld && sWholeSceneMap.getWidth() > 1 ? &sWholeSceneMap : nullptr;
    }

    void notePieceView(const LLVector3* frust, const F32* projection, const F32* modelview)
    {
        for (S32 i = 0; i < 8; ++i)
        {
            sPieceFrustum[i] = frust[i];
        }
        sPieceFrustumNoted = true;
        memcpy(sWholeProjection, projection, sizeof(sWholeProjection));
        memcpy(sWholeModelview, modelview, sizeof(sWholeModelview));
        sWholeViewNoted = true;
    }

    bool pieceFrustum(LLVector3* frust)
    {
        if (!sPiece.active || !sPieceFrustumNoted)
        {
            return false;
        }
        for (S32 i = 0; i < 8; ++i)
        {
            frust[i] = sPieceFrustum[i];
        }
        return true;
    }

    bool finishingPieces()
    {
        return sFinishing;
    }

    bool finishingEightBit()
    {
        return sFinishing && eightBit(sFormat);
    }

    void takePiece(LLRenderTarget* hdr_screen, LLRenderTarget* depth)
    {
        if (!sPiece.active || LuminousPhotoMode::warmingUp() || !sCaptureError.empty())
        {
            return;
        }
        if (sAverage)
        {
            if (!averageFrame(hdr_screen))
            {
                sCaptureError = llformat("no %u x %u float target to average a piece's frames", hdr_screen->getWidth(),
                                         hdr_screen->getHeight());
                return;
            }
            if (sAverageFrame < sAverageFrames - 1)
            {
                return; // only the last frame, the average, is stored
            }
        }
        const PieceStore& p = sPieceStore;
        if (hdr_screen->getWidth() != p.piece_w || hdr_screen->getHeight() != p.piece_h)
        {
            sCaptureError = llformat("a piece came out %u x %u, not %u x %u", hdr_screen->getWidth(), hdr_screen->getHeight(),
                                     p.piece_w, p.piece_h);
            return;
        }
        if (LuminousMetalRender::storePiece(hdr_screen, depth, &sWhole.screen, &sWhole.deferredScreen, p.from_x, p.from_y,
                                            p.to_x, p.to_y, p.width, p.height))
        {
            ++sPiecesStored;
        }
        else
        {
            sCaptureError = "could not store a piece of the render";
        }
    }

    void init()
    {
        // Free starts from Custom's size in the shape before it (at Window
        // size and Double only Free's shape counts, the same), and a shape
        // chosen after Free keeps Free's size (Custom's long side) and its
        // lying or standing.
        if (LLControlVariable* shape = gSavedSettings.getControl("LuminousSnapshotAspect"))
        {
            shape->getSignal()->connect([](LLControlVariable*, const LLSD& now, const LLSD& before)
            {
                const S32 to = now.asInteger();
                const S32 from = before.asInteger();
                if (to == from || (to != SHAPE_FREE && from != SHAPE_FREE))
                {
                    return;
                }
                static LLCachedControl<bool> portrait(gSavedSettings, "LuminousSnapshotPortrait", false);
                static LLCachedControl<U32> scale(gSavedSettings, "LuminousSnapshotScale", 1);
                U32 w, h;
                if (to == SHAPE_FREE)
                {
                    customSizeFor(from, portrait(), w, h);
                    gSavedSettings.setU32("LuminousSnapshotWidth", w);
                    gSavedSettings.setU32("LuminousSnapshotHeight", h);
                    return;
                }
                freeSize(w, h);
                if (scale() == 0)
                {
                    gSavedSettings.setU32("LuminousSnapshotLongSide", llclamp(llmax(w, h), SMALLEST_LONG_SIDE, largestSide()));
                }
                if (w != h)
                {
                    gSavedSettings.setBOOL("LuminousSnapshotPortrait", h > w);
                }
            });
        }
        // Renders left in the temporary folder by a session that ended
        // without closing them (a crash): theirs only, by name.
        const std::string temp = gDirUtilp->getExpandedFilename(LL_PATH_TEMP, "");
        const bool ours = !temp.empty() && temp.find("Luminous") != std::string::npos && LLFile::isdir(temp);
        for (const std::string& name : ours ? gDirUtilp->getFilesInDir(temp) : std::vector<std::string>())
        {
            if (name.rfind("Luminous_", 0) == 0)
            {
                LLFile::remove(gDirUtilp->add(temp, name));
            }
        }
        LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.SaveHDRSnapshot",
            [](LLUICtrl*, const LLSD& param) { save(EXR, param); });
        LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.Save16BitSnapshot",
            [](LLUICtrl*, const LLSD& param) { save(TIFF16, param); });
        LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.SaveLargeSnapshot",
            [](LLUICtrl*, const LLSD& param) { save(PNG8, param); });
        // The Luminous window's one Save button, in the format chosen beside
        // it; with a path (LEAP), only saved there.
        LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.SaveSnapshot",
            [](LLUICtrl*, const LLSD& param)
            {
                if (!param.asString().empty())
                {
                    static LLCachedControl<U32> format(gSavedSettings, "LuminousSnapshotFormat", 0);
                    const EFormat formats[] = { PNG8, TIFF16, EXR, JPEG8, BMP8 };
                    save(formats[llmin((U32)format(), 4U)], param);
                    return;
                }
                renderImage();
            });
        LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.PreviewImage",
            [](LLUICtrl*, const LLSD&) { renderPreview(); });
    }

    namespace
    {
        // A shape of the menu, width over height: landscape as listed,
        // Portrait turns them upright; Free its own width and height; 0 the
        // window's.
        F32 shapeAspect(S32 shape, bool portrait)
        {
            if (shape == SHAPE_FREE)
            {
                U32 w, h;
                freeSize(w, h);
                return (F32)w / (F32)h;
            }
            static const F32 ASPECTS[] = { 0.f, 1.f, 5.f / 4.f, 4.f / 3.f, 3.f / 2.f, 16.f / 9.f, 21.f / 9.f };
            const F32 a = ASPECTS[llclamp(shape, 0, (S32)LL_ARRAY_SIZE(ASPECTS) - 1)];
            return a > 0.f && portrait ? 1.f / a : a;
        }

        // The window's picture at a scale, in a shape (0 the window's): the
        // largest centred part of it in that shape.
        void pictureSizeIn(F32 aspect, F32 scale, U32& width, U32& height)
        {
            const U32 most = (U32)gGLManager.mGLMaxTextureSize;
            const F32 window_w = (F32)gViewerWindow->getWindowWidthRaw() * scale;
            const F32 window_h = (F32)gViewerWindow->getWindowHeightRaw() * scale;
            F32 w = window_w;
            F32 h = window_h;
            if (aspect > 0.f && window_h > 0.f)
            {
                if (aspect < window_w / window_h)
                {
                    w = window_h * aspect; // narrower: the height kept, the sides cut
                }
                else
                {
                    h = window_w / aspect; // wider: the width kept, top and bottom cut
                }
            }
            width = llclamp((U32)ll_round(w), 16U, most);
            height = llclamp((U32)ll_round(h), 16U, most);
        }

        // The Render tab's size as it would be in a shape and lying or
        // standing (chosenSize with those).
        void sizeFor(S32 shape, bool portrait, U32& width, U32& height)
        {
            static LLCachedControl<U32> scale_setting(gSavedSettings, "LuminousSnapshotScale", 1);
            if (scale_setting() != 0)
            {
                pictureSizeIn(shapeAspect(shape, portrait), (F32)llclamp((U32)scale_setting(), 1U, 2U), width, height);
                return;
            }
            customSizeFor(shape, portrait, width, height);
        }

        // Custom's size in a shape and lying or standing.
        void customSizeFor(S32 shape, bool portrait, U32& width, U32& height)
        {
            if (shape == SHAPE_FREE)
            {
                freeSize(width, height);
                return;
            }
            // Custom: the long side in the shape, or the window's; the other
            // side follows it.
            static LLCachedControl<U32> long_side(gSavedSettings, "LuminousSnapshotLongSide", 7680);
            const U32 most = largestSide();
            const F32 side = (F32)llclamp((U32)long_side(), SMALLEST_LONG_SIDE, most);
            F32 aspect = shapeAspect(shape, portrait);
            if (aspect <= 0.f)
            {
                aspect = (F32)gViewerWindow->getWindowWidthRaw() / (F32)llmax(gViewerWindow->getWindowHeightRaw(), 1);
            }
            aspect = llclamp(aspect, 0.05f, 20.f);
            const F32 w = aspect >= 1.f ? side : side * aspect;
            const F32 h = aspect >= 1.f ? side / aspect : side;
            width = llclamp((U32)ll_round(w), 16U, most);
            height = llclamp((U32)ll_round(h), 16U, most);
        }
    }

    void freeSize(U32& width, U32& height)
    {
        static LLCachedControl<U32> width_setting(gSavedSettings, "LuminousSnapshotWidth", 7680);
        static LLCachedControl<U32> height_setting(gSavedSettings, "LuminousSnapshotHeight", 4320);
        const U32 most = largestSide();
        width = llclamp((U32)width_setting(), SMALLEST_SIDE, most);
        height = llclamp((U32)height_setting(), SMALLEST_SIDE, most);
        // no thinner than 1:20: the shorter side raised
        width = llmax(width, (height + 19) / 20);
        height = llmax(height, (width + 19) / 20);
    }

    U32 printFrame()
    {
        static LLCachedControl<U32> chosen(gSavedSettings, "LuminousPrintFrame", 0);
        static LLCachedControl<bool> insta_print(gSavedSettings, "LuminousInstaPrint", false);
        // 0.9.4's Insta print switch counts while no frame is chosen; a frame not made yet lays none
        const U32 frame = chosen() != LuminousPrintFrames::NONE
                              ? (U32)chosen()
                              : (insta_print() ? (U32)LuminousPrintFrames::INSTA_PRINT : (U32)LuminousPrintFrames::NONE);
        return LuminousPrintFrames::built(frame) ? frame : (U32)LuminousPrintFrames::NONE;
    }

    bool shapeStands()
    {
        static LLCachedControl<S32> aspect(gSavedSettings, "LuminousSnapshotAspect", 0);
        static LLCachedControl<bool> portrait(gSavedSettings, "LuminousSnapshotPortrait", false);
        if (aspect() == SHAPE_FREE)
        {
            U32 w, h;
            freeSize(w, h);
            return h > w;
        }
        return portrait();
    }

    S32 frameShape()
    {
        const F32 forced = LuminousPrintFrames::forcedAspect(printFrame());
        if (forced <= 0.f)
        {
            return -1;
        }
        for (S32 shape = SHAPE_SQUARE; shape < SHAPE_FREE; ++shape)
        {
            if (std::fabs(shapeAspect(shape, false) - forced) < 0.001f)
            {
                return shape;
            }
        }
        return -1;
    }

    void framedSize(U32 width, U32 height, U32& whole_w, U32& whole_h)
    {
        const LuminousPrintFrames::Layout l = LuminousPrintFrames::layout(printFrame(), width, height);
        whole_w = l.width;
        whole_h = l.height;
    }

    F32 chosenAspect()
    {
        static LLCachedControl<S32> aspect(gSavedSettings, "LuminousSnapshotAspect", 0);
        static LLCachedControl<bool> portrait(gSavedSettings, "LuminousSnapshotPortrait", false);
        // a frame's own shape (Insta print's square, a slide's 3:2), standing where the Render tab's shape stands and
        // the frame turns
        const U32 frame = printFrame();
        const F32 forced = LuminousPrintFrames::forcedAspect(frame);
        if (forced > 0.f)
        {
            return LuminousPrintFrames::turns(frame) && shapeStands() ? 1.f / forced : forced;
        }
        return shapeAspect(aspect(), portrait());
    }

    F32 customAspect()
    {
        F32 aspect = chosenAspect();
        if (aspect <= 0.f)
        {
            aspect = (F32)gViewerWindow->getWindowWidthRaw() / (F32)llmax(gViewerWindow->getWindowHeightRaw(), 1);
        }
        return llclamp(aspect, 0.05f, 20.f);
    }

    namespace
    {
        // The picture no larger than its frame allows: each side of the whole within the GPU's largest texture
        // (Insta print's square at most 12100 on a 16384 GPU).
        void fitForFrame(U32& width, U32& height)
        {
            LuminousPrintFrames::fit(printFrame(), width, height, largestSide());
        }
    }

    void pictureSize(F32 scale, U32& width, U32& height)
    {
        pictureSizeIn(chosenAspect(), scale, width, height);
        fitForFrame(width, height);
    }

    U32 largestSide()
    {
        return (U32)llmax(gGLManager.mGLMaxTextureSize, (S32)SMALLEST_LONG_SIDE);
    }

    void chosenSize(U32& width, U32& height)
    {
        static LLCachedControl<S32> aspect(gSavedSettings, "LuminousSnapshotAspect", 0);
        static LLCachedControl<bool> portrait(gSavedSettings, "LuminousSnapshotPortrait", false);
        const S32 forced = frameShape();
        if (forced >= 0)
        {
            // the frame's shape (Insta print's square, a slide's 3:2 lying or standing), at Custom the long side
            // (Free's too), the shape setting left as it is
            sizeFor(forced, LuminousPrintFrames::turns(printFrame()) && shapeStands(), width, height);
        }
        else
        {
            sizeFor(aspect(), portrait(), width, height);
        }
        fitForFrame(width, height);
    }

    F32 chosenScale()
    {
        static LLCachedControl<U32> scale_setting(gSavedSettings, "LuminousSnapshotScale", 1);
        if (scale_setting() != 0)
        {
            return (F32)llclamp((U32)scale_setting(), 1U, 2U);
        }
        // the custom size's long side over the window's picture's, the same shape
        U32 w, h, window_w, window_h;
        chosenSize(w, h);
        pictureSize(1.f, window_w, window_h);
        return (F32)llmax(w, h) / (F32)llmax(llmax(window_w, window_h), 1U);
    }

    bool shapedRender()
    {
        return sShapedRender;
    }

    bool frameReadSkipped()
    {
        if (!LuminousMetal::metal() || !sRendering)
        {
            return false;
        }
        // a render in pieces reads its picture once, after the pieces (finishPieces)
        return !eightBit(sFormat) || (sAverage && sAverageFrame < sAverageFrames - 1) || sPiecesDrawing;
    }

    F32 pictureAspect()
    {
        // as takeAndSave sizes the picture
        U32 w, h;
        if (sPreview)
        {
            pictureSize(1.f, w, h);
        }
        else
        {
            chosenSize(w, h);
        }
        // with a frame, the whole's
        U32 whole_w, whole_h;
        framedSize(w, h, whole_w, whole_h);
        return (F32)whole_w / (F32)llmax(whole_h, 1U);
    }

    bool previewing()
    {
        return sPreview;
    }

    void renderPreview()
    {
        if (!LuminousPhotoMode::rendersAvailableOrSay())
        {
            return;
        }
        if (sWaiting)
        {
            report("A snapshot is already being taken.");
            return;
        }
        sPreview = true;
        // JPEG: quick to write, and only shown, never kept
        saveWhenSharp(JPEG8, gDirUtilp->getExpandedFilename(LL_PATH_TEMP, defaultName(JPEG8)), TEMPORARY);
    }

    void endPreview()
    {
        if (sPreviewHold)
        {
            sPreviewHold = false;
            setAnimationTime(sPreviewHeldFactor);
            LLEyeMotion::sHoldGaze = false;
        }
    }

    std::string chosenName()
    {
        return gSavedPerAccountSettings.getString("LuminousRenderName");
    }

    std::string nextNumbered(const std::string& dir, const std::string& name, const std::string& extension)
    {
        const std::string tail = extension.empty() ? std::string() : "." + extension;
        // <name>_<digits><tail>, in any case (macOS's volumes mostly ignore it)
        std::string lower_name = name;
        std::string lower_tail = tail;
        LLStringUtil::toLower(lower_name);
        LLStringUtil::toLower(lower_tail);
        U32 highest = 0;
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        {
            std::string file = it->path().filename().string();
            LLStringUtil::toLower(file);
            const size_t start = lower_name.size() + 1;
            if (file.size() <= start + lower_tail.size()
                || file.compare(0, lower_name.size(), lower_name) != 0 || file[lower_name.size()] != '_'
                || file.compare(file.size() - lower_tail.size(), lower_tail.size(), lower_tail) != 0)
            {
                continue;
            }
            const std::string digits = file.substr(start, file.size() - lower_tail.size() - start);
            if (digits.size() > 9 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                continue;
            }
            highest = llmax(highest, (U32)std::stoul(digits));
        }
        for (U32 number = highest + 1;; ++number)
        {
            const std::string path = gDirUtilp->add(dir, llformat("%s_%03u%s", name.c_str(), number, tail.c_str()));
            if (!LLFile::isfile(path) && !LLFile::isdir(path))
            {
                return path;
            }
        }
    }

    std::string chooseNameAndFolder(const std::string& picked, const std::string& extension)
    {
        const std::string dir = gDirUtilp->getDirName(picked);
        std::string name = gDirUtilp->getBaseFileName(picked, true);
        // a number of its own (_004, as a numbered picture is named): the
        // name of the series it belongs to
        const size_t n = name.size();
        if (n > 4 && name[n - 4] == '_' && std::all_of(name.end() - 3, name.end(), [](char c) { return c >= '0' && c <= '9'; }))
        {
            name.resize(n - 4);
        }
        gSavedPerAccountSettings.setString("SnapshotBaseDir", dir);
        gSavedPerAccountSettings.setString("LuminousRenderName", name);
        LL_INFOS("LuminousHDRSnapshot") << "Pictures saved as " << name << "_001, _002... from now on" << LL_ENDL;
        return nextNumbered(dir, name, extension);
    }

    bool serviceDuringRender()
    {
        LLAppViewer::instance()->pingMainloopTimeout("LuminousHDRSnapshot");
        keepCircuits(false);
        return sProgress && LuminousPictureView::pollStop();
    }

    U64 renderMemoryLimit()
    {
        return memoryLimitFor(footprintBytes(), availableBytes());
    }

    U64 renderFootprint()
    {
        return footprintBytes();
    }

    void renderImage()
    {
        if (!LuminousPhotoMode::rendersAvailableOrSay())
        {
            return;
        }
        static LLCachedControl<U32> format(gSavedSettings, "LuminousSnapshotFormat", 0);
        static LLCachedControl<bool> to_disk(gSavedSettings, "LuminousRenderToDisk", false);
        // The setting's values, which are not in the menu's order.
        const EFormat formats[] = { PNG8, TIFF16, EXR, JPEG8, BMP8 };
        const EFormat chosen = formats[llmin((U32)format(), 4U)];
        // LuminousRTBoardPair: the same held moment twice, untraced then traced, saved side by side
        if (LuminousRT::Life::pairWanted())
        {
            const std::string base_dir = gSavedPerAccountSettings.getString("SnapshotBaseDir");
            const std::string dir = !base_dir.empty() && LLFile::isdir(base_dir) ? base_dir : gDirUtilp->getExpandedFilename(LL_PATH_LOGS, "");
            const std::string stem = gDirUtilp->getBaseFileName(defaultName(chosen), true);
            const std::string extension = extensionOf(chosen);
            const std::string raster = gDirUtilp->add(dir, stem + "-raster." + extension);
            const std::string traced = gDirUtilp->add(dir, stem + "-traced." + extension);
            LL_INFOS("LuminousRT") << "Untraced and traced pair: " << raster << " and " << traced << LL_ENDL;
            LuminousRT::Life::beginPair([chosen, traced]() { saveWhenSharp(chosen, traced, TO_DISK); });
            saveWhenSharp(chosen, raster, TO_DISK);
            return;
        }
        if (to_disk)
        {
            save(chosen, LLSD(), TO_DISK); // into the folder, asked for the first time
            return;
        }
        // Kept only in a temporary file, shown when done, until downloaded
        // or sent on.
        saveWhenSharp(chosen, gDirUtilp->getExpandedFilename(LL_PATH_TEMP, defaultName(chosen)), TEMPORARY);
    }
}
