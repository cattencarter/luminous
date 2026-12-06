/**
 * @file luminousrtdrawn.cpp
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

#include "llviewerprecompiledheaders.h"

#include "luminousrtdrawn.h"

#include "lldrawable.h"
#include "lldrawpool.h"
#include "llface.h"
#include "llprimitive.h"
#include "llspatialpartition.h"
#include "llvertexbuffer.h"
#include "llviewerobject.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llviewertexture.h"
#include "pipeline.h"

#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace
{
using namespace LuminousRT;

constexpr F32 PLANT_CUTOFF = 0.5f; // the tree program's and the grass pass's minimum alpha, drawn and in the shadow pass

/// FNV-1a over a block of bytes, continuing from `hash`
U64 hashBytes(U64 hash, const void* data, size_t bytes)
{
    const U8* p = static_cast<const U8*>(data);
    for (size_t i = 0; i < bytes; ++i)
    {
        hash = (hash ^ p[i]) * 1099511628211ull;
    }
    return hash;
}

U64 hashValue(U64 hash, U64 value)
{
    return hashBytes(hash, &value, sizeof(value));
}

constexpr U64 HASH_START = 14695981039346656037ull;

/// A triangle's texture density for RTTriangle::number bits 24-31, as the scene's own faces have it: q =
/// round((log2(sqrt(uv_area / area)) + 16) * 8), 1-255; 0 (level 0 at hits) where either area is zero
U32 densityBits(const LLVector4a& p0, const LLVector4a& p1, const LLVector4a& p2, const LLVector2& a,
                const LLVector2& b, const LLVector2& c)
{
    LLVector4a e1, e2, n;
    e1.setSub(p1, p0);
    e2.setSub(p2, p0);
    n.setCross3(e1, e2);
    const F32 area = 0.5f * n.getLength3().getF32();
    const F32 uv_area = 0.5f * fabsf((b.mV[0] - a.mV[0]) * (c.mV[1] - a.mV[1]) - (c.mV[0] - a.mV[0]) * (b.mV[1] - a.mV[1]));
    if (!(area > 1.0e-12f) || !(uv_area > 1.0e-12f))
    {
        return 0;
    }
    const F32 q = (0.5f * log2f(uv_area / area) + 16.f) * 8.f;
    if (!std::isfinite(q))
    {
        return 0;
    }
    return U32(llclamp(ll_round(q), 1, 255)) << 24;
}

/// Every role's texture transform the identity: the vertex buffers hold the coordinates the raster samples at
void identityTransforms(RTFaceRecord& record)
{
    for (int role = 0; role < 4; ++role)
    {
        for (int row = 0; row < 2; ++row)
        {
            for (int i = 0; i < 4; ++i)
            {
                record.xform[role][row][i] = (i == row) ? 1.f : 0.f;
            }
        }
    }
}

/// The record of a tree or grass face: deferred legacy, texture times vertex colour, cut at the minimum alpha, no
/// shine, cast in the shadow pass at the same cutoff
RTFaceRecord plantRecord(U32 seed, U32 pass)
{
    RTFaceRecord record{};
    identityTransforms(record);
    for (int i = 0; i < 4; ++i)
    {
        record.baseColor[i] = 1.f;
        record.emissive[i] = 0.f;
        record.specular[i] = 0.f;
    }
    record.roughness = 1.f;
    record.metallic = 0.f;
    record.alphaCutoff = PLANT_CUTOFF;
    record.envIntensity = 0.f;
    record.texBase = record.texNormal = record.texORM = record.texEmissive = RT_STANDIN_WHITE;
    record.texExtra = RT_STANDIN_WHITE;
    record.alphaMode = RT_ALPHA_MASK;
    record.flags = RT_FACE_VERTEX_COLOUR;
    record.seed = seed;
    record.pass = pass;
    record.legacy[0] = 0.f;
    record.legacy[1] = PLANT_CUTOFF;
    record.legacy[2] = 0.f;
    record.legacy[3] = 0.f;
    record.shadeKind = RT_SHADE_DEFERRED_LEGACY;
    record.shadowRule = RT_SHADOW_LEGACY_ALPHA;
    return record;
}

/// The texture the raster binds for a draw: the default diffuse image while textures are switched off
LLViewerTexture* drawnTexture(LLViewerTexture* texture)
{
    if (!LLPipeline::sRenderTextures)
    {
        return LLViewerFetchedTexture::sDefaultDiffuseImagep.get();
    }
    return texture;
}

/// Agent space to scene space through the draw's model matrix (null: the buffer is in agent space already); w 0
LLVector4a toScene(const F32* p, const LLMatrix4* model, const LLVector3& origin_agent)
{
    LLVector3 v(p[0], p[1], p[2]);
    if (model)
    {
        v = v * *model;
    }
    v -= origin_agent;
    LLVector4a out;
    out.set(v.mV[0], v.mV[1], v.mV[2], 0.f);
    return out;
}

/// A normal through the model matrix's 3x3, normalised; (0, 0, 1) where the buffer's is zero
LLVector4a normalToScene(const F32* n, const LLMatrix4* model)
{
    LLVector3 v(n[0], n[1], n[2]);
    if (model)
    {
        const LLMatrix4& m = *model;
        v = LLVector3(v.mV[0] * m.mMatrix[0][0] + v.mV[1] * m.mMatrix[1][0] + v.mV[2] * m.mMatrix[2][0],
                      v.mV[0] * m.mMatrix[0][1] + v.mV[1] * m.mMatrix[1][1] + v.mV[2] * m.mMatrix[2][1],
                      v.mV[0] * m.mMatrix[0][2] + v.mV[1] * m.mMatrix[1][2] + v.mV[2] * m.mMatrix[2][2]);
    }
    if (!(v.normVec() > 0.f) || !v.isFinite())
    {
        v.set(0.f, 0.f, 1.f);
    }
    LLVector4a out;
    out.set(v.mV[0], v.mV[1], v.mV[2], 0.f);
    return out;
}

/// Copies the triangles of indices [first, first + count) of a buffer's CPU copy, which index vertices [start, end],
/// into `mesh` in scene space. `keep`: a triangle is copied only when it returns true for the triangle's first
/// vertex (null: all). False when the buffer has no CPU copy or lacks a stream the copy needs.
template <typename Keep>
bool copyRange(const LLVertexBuffer* buffer, U32 start, U32 end, U32 first, U32 count, const LLMatrix4* model,
               const LLVector3& origin_agent, DrawnMesh& mesh, const Keep& keep)
{
    if (!buffer || !buffer->getMappedData() || !buffer->getMappedIndices() ||
        !buffer->hasDataType(LLVertexBuffer::TYPE_VERTEX) || !buffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD0))
    {
        return false;
    }
    const U32 verts = buffer->getNumVerts();
    if (end >= verts || start > end || first + count > buffer->getNumIndices() ||
        buffer->getIndicesSize() < buffer->getNumIndices() * sizeof(U16) || end - start + 1 > 65536u)
    {
        return false;
    }
    const U8* data = buffer->getMappedData();
    const F32* positions = reinterpret_cast<const F32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_VERTEX));
    const LLVector2* uvs = reinterpret_cast<const LLVector2*>(data + buffer->getOffset(LLVertexBuffer::TYPE_TEXCOORD0));
    const F32* normals = buffer->hasDataType(LLVertexBuffer::TYPE_NORMAL)
                             ? reinterpret_cast<const F32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_NORMAL))
                             : nullptr;
    const U32* colours = buffer->hasDataType(LLVertexBuffer::TYPE_COLOR)
                             ? reinterpret_cast<const U32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_COLOR))
                             : nullptr;
    const U16* indices = reinterpret_cast<const U16*>(buffer->getMappedIndices()) + first;

    // vertices are copied as the kept triangles first use them
    std::unordered_map<U32, U16> remap;
    auto vertex = [&](U32 v) -> U16
    {
        auto it = remap.find(v);
        if (it != remap.end())
        {
            return it->second;
        }
        const U16 at = U16(mesh.positions.size());
        mesh.positions.push_back(toScene(positions + 4 * v, model, origin_agent));
        static const F32 up[3] = { 0.f, 0.f, 1.f };
        mesh.normals.push_back(normalToScene(normals ? normals + 4 * v : up, model));
        mesh.colours.push_back(colours ? colours[v] : 0xFFFFFFFFu);
        remap.emplace(v, at);
        return at;
    };
    for (U32 i = 0; i + 2 < count; i += 3)
    {
        const U32 v0 = indices[i], v1 = indices[i + 1], v2 = indices[i + 2];
        if (v0 < start || v0 > end || v1 < start || v1 > end || v2 < start || v2 > end || v0 == v1 || v1 == v2 ||
            v0 == v2 || !keep(v0))
        {
            continue;
        }
        if (mesh.positions.size() + 3 > 65536u)
        {
            break; // U16 indices: the rest of a very large draw is left out
        }
        const U16 a = vertex(v0), b = vertex(v1), c = vertex(v2);
        mesh.indices.push_back(a);
        mesh.indices.push_back(b);
        mesh.indices.push_back(c);
        RTTriangle tri{};
        tri.uv0[0] = uvs[v0].mV[0]; tri.uv0[1] = uvs[v0].mV[1];
        tri.uv1[0] = uvs[v1].mV[0]; tri.uv1[1] = uvs[v1].mV[1];
        tri.uv2[0] = uvs[v2].mV[0]; tri.uv2[1] = uvs[v2].mV[1];
        tri.face = 0;
        tri.number = (U32(mesh.triangles.size()) & 0xFFFFFFu) |
                     densityBits(mesh.positions[a], mesh.positions[b], mesh.positions[c], uvs[v0], uvs[v1], uvs[v2]);
        mesh.triangles.push_back(tri);
    }
    return true;
}

/// What the copy holds, for DrawnMesh::contentKey: its vertices, indices, corner coordinates and texture
U64 contentHash(const DrawnMesh& mesh, U64 hash)
{
    hash = hashBytes(hash, mesh.positions.data(), mesh.positions.size() * sizeof(LLVector4a));
    hash = hashBytes(hash, mesh.colours.data(), mesh.colours.size() * sizeof(U32));
    hash = hashBytes(hash, mesh.indices.data(), mesh.indices.size() * sizeof(U16));
    hash = hashBytes(hash, mesh.triangles.data(), mesh.triangles.size() * sizeof(RTTriangle));
    return hashValue(hash, reinterpret_cast<uintptr_t>(mesh.textures[RT_ROLE_BASE]));
}

bool withinReach(LLDrawable* drawable, const LLVector3& origin_agent, F32 reach)
{
    const F32 distance = (drawable->getPositionAgent() - origin_agent).length();
    return distance - drawable->getRadius() <= reach; // not a number counts as outside
}

/// The spatial groups of the objects of `pcode` within the reach, each once
std::vector<LLSpatialGroup*> groupsOf(LLPCode pcode, const LLVector3& origin_agent, F32 reach)
{
    std::vector<LLSpatialGroup*> groups;
    std::unordered_set<LLSpatialGroup*> seen;
    for (S32 i = 0, n = gObjectList.getNumObjects(); i < n; ++i)
    {
        LLViewerObject* object = gObjectList.getObject(i);
        if (!object || object->isDead() || object->getPCode() != pcode)
        {
            continue;
        }
        LLDrawable* drawable = object->mDrawable;
        if (!drawable || drawable->isDead() || !withinReach(drawable, origin_agent, reach))
        {
            continue;
        }
        LLSpatialGroup* group = drawable->getSpatialGroup();
        if (group && !group->isDead() && seen.insert(group).second)
        {
            groups.push_back(group);
        }
    }
    return groups;
}

const LLSpatialGroup::drawmap_elem_t* drawInfos(LLSpatialGroup* group, U32 pass)
{
    auto it = group->mDrawMap.find(pass);
    return it == group->mDrawMap.end() ? nullptr : &it->second;
}

/// The record of particles drawn by the alpha pool: blended, lit or full bright as the draw info says, times the
/// vertex colours, glowing by `glow`, cast in no shadow pass
RTFaceRecord particleRecord(bool fullbright, U8 glow)
{
    RTFaceRecord record{};
    identityTransforms(record);
    for (int i = 0; i < 4; ++i)
    {
        record.baseColor[i] = 1.f;
        record.emissive[i] = 0.f;
        record.specular[i] = 0.f;
    }
    record.emissive[3] = F32(glow) / 255.f;
    record.roughness = 1.f;
    record.metallic = 0.f;
    record.alphaCutoff = 0.f;
    record.envIntensity = 0.f;
    record.texBase = record.texNormal = record.texORM = record.texEmissive = RT_STANDIN_WHITE;
    record.texExtra = RT_STANDIN_WHITE;
    record.alphaMode = RT_ALPHA_BLEND;
    record.flags = RT_FACE_VERTEX_COLOUR | RT_FACE_FORWARD | (fullbright ? U32(RT_FACE_FULLBRIGHT) : 0u);
    record.seed = 0;
    record.pass = LLRenderPass::PASS_ALPHA;
    record.legacy[0] = fullbright ? 1.f : 0.f; // emissive brightness, as the alpha pool sets it
    record.legacy[1] = 0.f;
    record.legacy[2] = 0.f;
    record.legacy[3] = 0.f;
    record.shadeKind = fullbright ? RT_SHADE_FULLBRIGHT : RT_SHADE_FORWARD_LEGACY;
    record.shadowRule = RT_SHADOW_NONE;
    return record;
}
}

namespace LuminousRT
{
void captureDrawnPlants(const LLVector3& origin_agent, F32 reach, std::vector<DrawnMesh>& out, CaptureCounts& counts)
{
    // Linden trees: each tree's face 0 holds its whole mesh in region space as LLVOTree::updateMesh made it, drawn by
    // LLDrawPoolTree with the region's render matrix and the pool's texture
    if (gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_TREE))
    {
        for (S32 i = 0, n = gObjectList.getNumObjects(); i < n; ++i)
        {
            LLViewerObject* object = gObjectList.getObject(i);
            if (!object || object->isDead() ||
                (object->getPCode() != LL_PCODE_LEGACY_TREE && object->getPCode() != LL_PCODE_TREE_NEW))
            {
                continue;
            }
            LLDrawable* drawable = object->mDrawable;
            LLViewerRegion* region = object->getRegion();
            if (!drawable || drawable->isDead() || !region || drawable->getNumFaces() < 1 ||
                !withinReach(drawable, origin_agent, reach))
            {
                continue;
            }
            LLFace* face = drawable->getFace(0);
            LLVertexBuffer* buffer = face ? face->getVertexBuffer() : nullptr;
            LLFacePool* pool = face ? face->getPool() : nullptr;
            if (!buffer || !pool || pool->getType() != LLDrawPool::POOL_TREE || buffer->getNumIndices() < 3)
            {
                continue;
            }
            DrawnMesh mesh;
            mesh.source = DrawnMesh::Source::Tree;
            mesh.objectId = object->getID();
            const U32 seed = object->getID().getCRC32();
            mesh.key = hashValue(hashValue(HASH_START, U64(DrawnMesh::Source::Tree)), seed) ^
                       hashBytes(HASH_START, object->getID().mData, UUID_BYTES);
            if (!copyRange(buffer, 0, buffer->getNumVerts() - 1, 0, buffer->getNumIndices(), &region->mRenderMatrix,
                           origin_agent, mesh, [](U32) { return true; }) ||
                mesh.triangles.empty())
            {
                continue;
            }
            mesh.kind = RT_KIND_SOLID;
            mesh.alpha = LL::RHI::RayTrace::Alpha::Masked;
            mesh.record = plantRecord(seed, 0);
            mesh.textures[RT_ROLE_BASE] = drawnTexture(pool->getTexture());
            mesh.contentKey = contentHash(mesh, mesh.key);
            mesh.note = "Linden tree " + object->getID().asString();
            out.push_back(std::move(mesh));
            ++counts.trees;
        }
    }

    // Grass: the grass partitions' PASS_GRASS draw infos, in agent space, drawn at the minimum alpha 0.5
    if (gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_GRASS))
    {
        for (LLSpatialGroup* group : groupsOf(LL_PCODE_LEGACY_GRASS, origin_agent, reach))
        {
            const LLSpatialGroup::drawmap_elem_t* infos = drawInfos(group, LLRenderPass::PASS_GRASS);
            if (!infos)
            {
                continue;
            }
            for (const LLPointer<LLDrawInfo>& info : *infos)
            {
                if (info.isNull() || info->mVertexBuffer.isNull() || info->mCount < 3)
                {
                    continue;
                }
                DrawnMesh mesh;
                mesh.source = DrawnMesh::Source::Grass;
                mesh.key = hashValue(hashValue(hashValue(HASH_START, U64(DrawnMesh::Source::Grass)),
                                               reinterpret_cast<uintptr_t>(group)),
                                     U64(info->mOffset));
                if (!copyRange(info->mVertexBuffer.get(), info->mStart, info->mEnd, info->mOffset, info->mCount,
                               info->mModelMatrix, origin_agent, mesh, [](U32) { return true; }) ||
                    mesh.triangles.empty())
                {
                    continue;
                }
                mesh.kind = RT_KIND_SOLID;
                mesh.alpha = LL::RHI::RayTrace::Alpha::Masked;
                mesh.record = plantRecord(U32(mesh.key ^ (mesh.key >> 32)), LLRenderPass::PASS_GRASS);
                mesh.textures[RT_ROLE_BASE] = drawnTexture(info->mTexture.get());
                mesh.contentKey = contentHash(mesh, mesh.key);
                mesh.note = "grass";
                out.push_back(std::move(mesh));
                ++counts.grassPatches;
            }
        }
    }
}

void captureDrawnParticles(const LLVector3& origin_agent, F32 reach, std::vector<DrawnMesh>& out,
                           CaptureCounts& counts)
{
    // The particle partitions' alpha draw infos as LLParticlePartition::getGeometry made them for this frame: quads in
    // agent space facing the drawn camera, a glow byte per vertex (the emissive stream's alpha, renderEmissives). A
    // group's quads are current while it is in this frame's view, or while nothing has marked it for a rebuild since
    // it was last built: the simulation marks every group each update, so a group left out of view goes stale at once,
    // and while the scene is paused nothing moves. The visibility stamp alone misses the groups during a render's
    // frames, which the capture and the frame walks see before the frame's cull stamps them.
    if (!gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_PARTICLES))
    {
        return;
    }
    for (LLSpatialGroup* group : groupsOf(LLViewerObject::LL_VO_PART_GROUP, origin_agent, reach))
    {
        const LLSpatialGroup::drawmap_elem_t* infos = drawInfos(group, LLRenderPass::PASS_ALPHA);
        if (!infos || !(group->isVisible() || !group->hasState(LLSpatialGroup::GEOM_DIRTY)))
        {
            continue;
        }
        bool copied = false;
        for (const LLPointer<LLDrawInfo>& info : *infos)
        {
            LLVertexBuffer* buffer = info.notNull() ? info->mVertexBuffer.get() : nullptr;
            if (!buffer || info->mCount < 3 || !buffer->getMappedData() || !buffer->getMappedIndices() ||
                info->mOffset + info->mCount > buffer->getNumIndices() || info->mEnd >= buffer->getNumVerts())
            {
                continue;
            }
            // the glow of each triangle's first vertex; none when the draw has no glow
            const U8* glow_stream = info->mHasGlow && buffer->hasDataType(LLVertexBuffer::TYPE_EMISSIVE)
                                        ? buffer->getMappedData() + buffer->getOffset(LLVertexBuffer::TYPE_EMISSIVE)
                                        : nullptr;
            auto glow_of = [glow_stream](U32 v) -> U8 { return glow_stream ? glow_stream[4 * v + 3] : U8(0); };
            const U16* indices = reinterpret_cast<const U16*>(buffer->getMappedIndices()) + info->mOffset;
            bool glows[256] = {};
            for (U32 i = 0; i + 2 < info->mCount; i += 3)
            {
                if (indices[i] >= info->mStart && indices[i] <= info->mEnd)
                {
                    glows[glow_of(indices[i])] = true;
                }
            }
            for (U32 g = 0; g < 256; ++g)
            {
                if (!glows[g])
                {
                    continue;
                }
                DrawnMesh mesh;
                mesh.source = DrawnMesh::Source::Particles;
                if (!copyRange(buffer, info->mStart, info->mEnd, info->mOffset, info->mCount, info->mModelMatrix,
                               origin_agent, mesh, [&glow_of, g](U32 v) { return glow_of(v) == g; }) ||
                    mesh.triangles.empty())
                {
                    continue;
                }
                mesh.kind = RT_KIND_BLENDED_DOUBLE_SIDED; // rays from a mirror meet the quads from behind
                mesh.alpha = LL::RHI::RayTrace::Alpha::Blended;
                mesh.record = particleRecord(info->mFullbright, U8(g));
                mesh.textures[RT_ROLE_BASE] = drawnTexture(info->mTexture.get());
                mesh.contentKey = contentHash(mesh, hashValue(HASH_START, U64(DrawnMesh::Source::Particles)));
                mesh.note = "particles";
                out.push_back(std::move(mesh));
                copied = true;
            }
        }
        if (copied)
        {
            ++counts.particleGroups;
        }
    }
}
}
