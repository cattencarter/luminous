/**
 * @file luminousrtdrawn.h
 * @brief Traced reflections: Linden trees, grass and particles copied from the vertex buffers the raster draws.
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

#ifndef LUMINOUS_RT_DRAWN_H
#define LUMINOUS_RT_DRAWN_H

#include "luminousrtscene.h"

#include <vector>

namespace LuminousRT
{
/// Linden trees and grass within `reach` metres of origin_agent as the raster draws them now (LLDrawPoolTree's faces,
/// the grass partitions' PASS_GRASS draw infos), copied from the vertex buffers' CPU copies. Nothing while their render
/// type is off. Fills counts.trees and counts.grassPatches.
void captureDrawnPlants(const LLVector3& origin_agent, F32 reach, std::vector<DrawnMesh>& out, CaptureCounts& counts);
/// The particle groups within `reach` as the raster drew them this frame: one DrawnMesh per draw info and glow value.
/// Fills counts.particleGroups.
void captureDrawnParticles(const LLVector3& origin_agent, F32 reach, std::vector<DrawnMesh>& out,
                           CaptureCounts& counts);
}

#endif // LUMINOUS_RT_DRAWN_H
