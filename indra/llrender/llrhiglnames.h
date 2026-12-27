/**
 * @file llrhiglnames.h
 * @brief The GL names the llrender facades keep, which are 0 without a GL backend
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2026, Viewer Lab contributors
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
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#ifndef LL_LLRHIGLNAMES_H
#define LL_LLRHIGLNAMES_H

#include "llrhi.h"

class LLImageGL;

// The facades in llrender (LLImageGL, LLCubeMap, LLCubeMapArray, LLRender, LLRenderTarget, LLVertexBuffer) keep a GL
// name beside each object of the device, and their gated GL code binds, attaches and draws by it. The viewer has no GL
// backend, so an object of the device never has a GL name: these give 0, and the facades' "no GL name" paths are the
// ones that run.
namespace LL::RHI::GLNames
{
/// 0: a buffer of the device has no GL name.
constexpr U32 of(const Buffer*)
{
    return 0;
}

/// 0: a texture of the device has no GL name.
constexpr U32 of(const Texture*)
{
    return 0;
}

/// The GL name LLImageGL keeps for its texture (getTexName), the one way to it outside the class; 0 unless a caller
/// set one with setTexName. In llimagegl.cpp.
U32 of(const LLImageGL* image);
} // namespace LL::RHI::GLNames

#endif // LL_LLRHIGLNAMES_H
