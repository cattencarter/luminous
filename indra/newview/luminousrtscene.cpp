/**
 * @file luminousrtscene.cpp
 * @brief Traced reflections: the scene captured for ray tracing as the raster draws it.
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

#include "luminousrtscene.h"

#include "llagentcamera.h"
#include "llcontrolavatar.h"
#include "lldrawable.h"
#include "lldrawpool.h"
#include "lldrawpoolavatar.h"
#include "lldrawpoolbump.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llface.h"
#include "llfetchedgltfmaterial.h"
#include "llimage.h"
#include "llimagegl.h"
#include "llmaterial.h"
#include "llmeshrepository.h"
#include "llskinningutil.h"
#include "llspatialpartition.h"
#include "llsurface.h"
#include "llsurfacepatch.h"
#include "lltextureentry.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llviewerjoint.h"
#include "llviewerjointmesh.h"
#include "llviewertexture.h"
#include "llviewertexturelist.h"
#include "llvoavatar.h"
#include "llvolume.h"
#include "llvovolume.h"
#include "llworld.h"
#include "lldrawpoolterrain.h"
#include "llvlcomposition.h"
#include "noise.h"
#include "llagent.h"
#include "llavatarnamecache.h"
#include "llvoavatarself.h"
#include "luminousrtlife.h"
#include "luminousrtdrawn.h"
#include "pipeline.h"
#include "lltimer.h"
#include "lluri.h"
#include "llviewernetwork.h"
#include "m4math.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>

namespace LuminousRT
{
namespace
{
    using LL::RHI::RayTrace::Alpha;
    using LL::RHI::RayTrace::Geometry;
    using LL::RHI::RayTrace::IndexType;
    using LL::RHI::RayTrace::Instance;
    using LL::RHI::RayTrace::Mesh;
    using LL::RHI::RayTrace::MeshChange;
    using LL::RHI::RayTrace::MeshUpdate;
    using LL::RHI::RayTrace::SceneDesc;
    using LL::RHI::RayTrace::Standin;
    using LL::RHI::RayTrace::TextureRef;

    /// LuminousRTLeaveOut: what a traced render leaves out (RT_LEAVE_*), for comparison renders.
    U32 leaveOut()
    {
        static LLCachedControl<U32> leave_out(gSavedSettings, "LuminousRTLeaveOut", 0);
        return leave_out;
    }

    // ---- texture coordinates as the raster's ----------------------------------------------------------------

    /// u' = a[0][0] u + a[0][1] v + a[0][2], v' = a[1][0] u + a[1][1] v + a[1][2].
    struct Affine
    {
        F32 a[2][3] = { { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f } };
    };

    Affine compose(const Affine& outer, const Affine& inner)
    {
        Affine r;
        for (int i = 0; i < 2; ++i)
        {
            for (int j = 0; j < 3; ++j)
            {
                r.a[i][j] = outer.a[i][0] * inner.a[0][j] + outer.a[i][1] * inner.a[1][j] + (j == 2 ? outer.a[i][2] : 0.f);
            }
        }
        return r;
    }

    /// The legacy transform about the face's centre (llface.cpp's xform): rotation, then scale, then offset.
    Affine legacyTransform(F32 rotation, F32 offset_s, F32 offset_t, F32 scale_s, F32 scale_t)
    {
        const F32 c = cosf(rotation);
        const F32 s = sinf(rotation);
        Affine r;
        r.a[0][0] = scale_s * c;
        r.a[0][1] = scale_s * s;
        r.a[0][2] = scale_s * (-0.5f * c - 0.5f * s) + offset_s + 0.5f;
        r.a[1][0] = -scale_t * s;
        r.a[1][1] = scale_t * c;
        r.a[1][2] = scale_t * (0.5f * s - 0.5f * c) + offset_t + 0.5f;
        return r;
    }

    /// A texture animation's matrix as the vertex shader applies it to (u, v, 0, 1).
    Affine animationTransform(const LLMatrix4& m)
    {
        Affine r;
        r.a[0][0] = m.mMatrix[0][0];
        r.a[0][1] = m.mMatrix[1][0];
        r.a[0][2] = m.mMatrix[3][0];
        r.a[1][0] = m.mMatrix[0][1];
        r.a[1][1] = m.mMatrix[1][1];
        r.a[1][2] = m.mMatrix[3][1];
        return r;
    }

    /// textureUtilV.glsl's texture_transform: the animation, then KHR_texture_transform between two flips of v.
    Affine gltfTransform(const LLGLTFMaterial::TextureTransform& t, const Affine& animation)
    {
        Affine flip;
        flip.a[1][1] = -1.f;
        flip.a[1][2] = 1.f;
        const F32 c = cosf(t.mRotation);
        const F32 s = sinf(t.mRotation);
        Affine khr;
        khr.a[0][0] = c * t.mScale.mV[0];
        khr.a[0][1] = s * t.mScale.mV[1];
        khr.a[0][2] = t.mOffset.mV[0];
        khr.a[1][0] = -s * t.mScale.mV[0];
        khr.a[1][1] = c * t.mScale.mV[1];
        khr.a[1][2] = t.mOffset.mV[1];
        return compose(flip, compose(khr, compose(flip, animation)));
    }

    void storeTransform(RTFaceRecord& record, U32 role, const Affine& t)
    {
        for (int row = 0; row < 2; ++row)
        {
            record.xform[role][row][0] = t.a[row][0];
            record.xform[role][row][1] = t.a[row][1];
            record.xform[role][row][2] = t.a[row][2];
            record.xform[role][row][3] = 0.f;
        }
    }

    /// llface.cpp's planarProjection, with the position already multiplied by the object's scale.
    /// A triangle's texture density for RTTriangle::number bits 24-31: q = round((log2(sqrt(uv_area / area)) + 16)
    /// * 8), clamped to 1-255, with the area in the structure's own space; 0 (the kernels then read level 0) where
    /// either area is zero or no number.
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

    LLVector2 planarCoordinates(const LLVector4a& normal, const LLVector4a& scaled_position)
    {
        LLVector4a binormal;
        const F32 d = normal[0];
        if (d >= 0.5f || d <= -0.5f)
        {
            binormal.set(0.f, d < 0.f ? -1.f : 1.f, 0.f);
        }
        else
        {
            binormal.set(normal[1] > 0.f ? -1.f : 1.f, 0.f, 0.f);
        }
        LLVector4a tangent;
        tangent.setCross3(binormal, normal);
        return LLVector2(1.0f + (binormal.dot3(scaled_position).getF32() * 2.f - 0.5f),
                         -(tangent.dot3(scaled_position).getF32() * 2.f - 0.5f));
    }

    // ---- the raster's passes --------------------------------------------------------------------------------

    /// The pass a rigged pass key is the twin of; the rigged twin of each pass is its key + 1 (PASS_GRASS has none).
    U32 basePass(U32 key, bool& rigged)
    {
        static const U32 with_twins[] = {
            LLRenderPass::PASS_SIMPLE, LLRenderPass::PASS_FULLBRIGHT, LLRenderPass::PASS_INVISIBLE,
            LLRenderPass::PASS_INVISI_SHINY, LLRenderPass::PASS_FULLBRIGHT_SHINY, LLRenderPass::PASS_SHINY,
            LLRenderPass::PASS_BUMP, LLRenderPass::PASS_POST_BUMP, LLRenderPass::PASS_MATERIAL,
            LLRenderPass::PASS_MATERIAL_ALPHA, LLRenderPass::PASS_MATERIAL_ALPHA_MASK,
            LLRenderPass::PASS_MATERIAL_ALPHA_EMISSIVE, LLRenderPass::PASS_SPECMAP, LLRenderPass::PASS_SPECMAP_BLEND,
            LLRenderPass::PASS_SPECMAP_MASK, LLRenderPass::PASS_SPECMAP_EMISSIVE, LLRenderPass::PASS_NORMMAP,
            LLRenderPass::PASS_NORMMAP_BLEND, LLRenderPass::PASS_NORMMAP_MASK, LLRenderPass::PASS_NORMMAP_EMISSIVE,
            LLRenderPass::PASS_NORMSPEC, LLRenderPass::PASS_NORMSPEC_BLEND, LLRenderPass::PASS_NORMSPEC_MASK,
            LLRenderPass::PASS_NORMSPEC_EMISSIVE, LLRenderPass::PASS_GLOW, LLRenderPass::PASS_GLTF_GLOW,
            LLRenderPass::PASS_ALPHA, LLRenderPass::PASS_ALPHA_MASK, LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK,
            LLRenderPass::PASS_ALPHA_INVISIBLE, LLRenderPass::PASS_GLTF_PBR, LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK,
        };
        for (U32 base : with_twins)
        {
            if (key == base + 1)
            {
                rigged = true;
                return base;
            }
        }
        rigged = false;
        return key;
    }

    /// What the raster's passes for one face say.
    struct Passes
    {
        bool drawn = false;     // a pass that draws the face's surface
        bool blended = false;
        bool masked = false;
        bool emissiveMask = false;
        bool forward = false;   // drawn after the deferred lighting
        bool fullbright = false;
        bool rigged = false;
        F32 cutoff = 0.f;
        U32 pass = 0;           // the deciding pass's key
        const LLDrawInfo* info = nullptr;
    };

    void notePass(Passes& p, U32 key, const LLDrawInfo* info)
    {
        bool rigged = false;
        const U32 base = basePass(key, rigged);
        int rank = 0; // 0 opaque, 1 masked, 2 blended: the strongest decides
        switch (base)
        {
        case LLRenderPass::PASS_GLOW:
        case LLRenderPass::PASS_GLTF_GLOW:
        case LLRenderPass::PASS_INVISIBLE:
        case LLRenderPass::PASS_INVISI_SHINY:
        case LLRenderPass::PASS_ALPHA_INVISIBLE:
            return; // glow over a face drawn elsewhere, or a surface that writes no colour
        case LLRenderPass::PASS_ALPHA:
        case LLRenderPass::PASS_MATERIAL_ALPHA:
        case LLRenderPass::PASS_SPECMAP_BLEND:
        case LLRenderPass::PASS_NORMMAP_BLEND:
        case LLRenderPass::PASS_NORMSPEC_BLEND:
            rank = 2;
            p.forward = true;
            break;
        case LLRenderPass::PASS_ALPHA_MASK:
        case LLRenderPass::PASS_MATERIAL_ALPHA_MASK:
        case LLRenderPass::PASS_SPECMAP_MASK:
        case LLRenderPass::PASS_NORMMAP_MASK:
        case LLRenderPass::PASS_NORMSPEC_MASK:
        case LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK:
        case LLRenderPass::PASS_GRASS:
            rank = 1;
            break;
        case LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK:
            rank = 1;
            p.forward = true;
            p.fullbright = true;
            break;
        case LLRenderPass::PASS_FULLBRIGHT:
        case LLRenderPass::PASS_FULLBRIGHT_SHINY:
        case LLRenderPass::PASS_POST_BUMP:
            p.forward = true;
            p.fullbright = true;
            break;
        case LLRenderPass::PASS_BUMP:
            // the deferred bump shader (bumpF.glsl) discards where the base texture's alpha is under the draw's
            // cutoff (0.33, or a legacy material's own); a base texture without an alpha channel passes everywhere
            if (info && info->mAlphaMaskCutoff > 0.f && info->mTexture.notNull() &&
                (info->mTexture->getComponents() == 2 || info->mTexture->getComponents() == 4))
            {
                rank = 1;
            }
            break;
        case LLRenderPass::PASS_MATERIAL_ALPHA_EMISSIVE:
        case LLRenderPass::PASS_SPECMAP_EMISSIVE:
        case LLRenderPass::PASS_NORMMAP_EMISSIVE:
        case LLRenderPass::PASS_NORMSPEC_EMISSIVE:
            p.emissiveMask = true;
            break;
        default:
            break;
        }
        const int had = p.blended ? 2 : (p.masked ? 1 : 0);
        p.rigged = p.rigged || rigged;
        if (!p.drawn || rank > had)
        {
            p.pass = key;
            p.info = info;
            p.cutoff = info->mAlphaMaskCutoff;
        }
        p.drawn = true;
        p.blended = p.blended || rank == 2;
        p.masked = (p.masked || rank == 1) && !p.blended;
    }

    /// One spatial group's draw infos by vertex buffer, made once a group.
    using GroupIndex = std::unordered_map<const LLVertexBuffer*, std::vector<std::pair<U32, const LLDrawInfo*>>>;

    Passes passesOf(const LLFace* face, const GroupIndex& index)
    {
        Passes p;
        const LLVertexBuffer* buffer = face->getVertexBuffer();
        const auto found = buffer ? index.find(buffer) : index.end();
        if (found == index.end())
        {
            return p;
        }
        const U32 start = U32(face->getIndicesStart());
        const U32 end = start + face->getIndicesCount();
        for (const auto& [key, info] : found->second)
        {
            if (info->mOffset <= start && end <= info->mOffset + info->mCount)
            {
                notePass(p, key, info);
            }
        }
        return p;
    }

    // ---- matrices -------------------------------------------------------------------------------------------

    /// Row-vector LLMatrix4 a times b, as the raster applies its volume's then its model matrix.
    void multiply(const LLMatrix4& a, const LLMatrix4& b, F32 out[4][4])
    {
        for (int i = 0; i < 4; ++i)
        {
            for (int j = 0; j < 4; ++j)
            {
                out[i][j] = a.mMatrix[i][0] * b.mMatrix[0][j] + a.mMatrix[i][1] * b.mMatrix[1][j] +
                            a.mMatrix[i][2] * b.mMatrix[2][j] + a.mMatrix[i][3] * b.mMatrix[3][j];
            }
        }
    }

    /// Column-major 4x3 from a row-vector 4x4: column c holds row c of the LLMatrix4 convention.
    void toColumns(const F32 m[4][4], F32 columns[12])
    {
        for (int c = 0; c < 4; ++c)
        {
            for (int r = 0; r < 3; ++r)
            {
                columns[c * 3 + r] = m[c][r];
            }
        }
    }

    F32 linear(const F32 columns[12], int row, int column) { return columns[column * 3 + row]; }

    /// Object space to agent space as the raster draws a rigid volume: its model matrix times the transform its
    /// vertices were built with. A part that moves within its linkset (ANIMATED_CHILD) is built with its scale
    /// alone (rebuildGeom's updateRelativeXform(true)) and drawn by its world matrix, which holds no scale; any
    /// other part is built with its relative transform.
    void rigidToAgent(LLVOVolume* object, LLDrawable* drawable, const LLMatrix4& model, F32 columns[12])
    {
        LLMatrix4 relative = object->getRelativeXform();
        if (drawable->isState(LLDrawable::ANIMATED_CHILD))
        {
            const LLVector3& s = drawable->getScale();
            relative.initRows(LLVector4(s.mV[VX], 0.f, 0.f, 0.f), LLVector4(0.f, s.mV[VY], 0.f, 0.f),
                              LLVector4(0.f, 0.f, s.mV[VZ], 0.f), LLVector4(0.f, 0.f, 0.f, 1.f));
        }
        F32 m[4][4];
        multiply(relative, model, m);
        toColumns(m, columns);
    }

    /// The model matrix the raster draws a rigid volume with now (as registerFace chooses it)
    const LLMatrix4& modelNow(LLDrawable* drawable)
    {
        return drawable->isState(LLDrawable::ANIMATED_CHILD) ? drawable->getWorldMatrix()
               : drawable->isActive() ? drawable->getRenderMatrix() : drawable->getRegion()->mRenderMatrix;
    }

    F32 determinant(const F32 c[12])
    {
        return linear(c, 0, 0) * (linear(c, 1, 1) * linear(c, 2, 2) - linear(c, 1, 2) * linear(c, 2, 1)) -
               linear(c, 0, 1) * (linear(c, 1, 0) * linear(c, 2, 2) - linear(c, 1, 2) * linear(c, 2, 0)) +
               linear(c, 0, 2) * (linear(c, 1, 0) * linear(c, 2, 1) - linear(c, 1, 1) * linear(c, 2, 0));
    }

    /// The inverse transpose of the linear part, as rows (the cofactor matrix over the determinant).
    void normalRows(const F32 c[12], F32 rows[3][3])
    {
        const F32 det = determinant(c);
        const F32 inv = fabsf(det) > 1e-20f ? 1.f / det : 0.f;
        for (int r = 0; r < 3; ++r)
        {
            for (int k = 0; k < 3; ++k)
            {
                const int r1 = (r + 1) % 3, r2 = (r + 2) % 3, k1 = (k + 1) % 3, k2 = (k + 2) % 3;
                rows[r][k] = (linear(c, r1, k1) * linear(c, r2, k2) - linear(c, r1, k2) * linear(c, r2, k1)) * inv;
            }
        }
    }

    void transformPoint(const F32 c[12], const LLVector4a& p, const LLVector3& origin, LLVector4a& out)
    {
        F32 v[3];
        for (int r = 0; r < 3; ++r)
        {
            v[r] = linear(c, r, 0) * p[0] + linear(c, r, 1) * p[1] + linear(c, r, 2) * p[2] + c[9 + r] - origin.mV[r];
        }
        out.set(v[0], v[1], v[2], 0.f);
    }

    void transformNormal(const F32 rows[3][3], const LLVector4a& n, LLVector4a& out)
    {
        out.set(rows[0][0] * n[0] + rows[0][1] * n[1] + rows[0][2] * n[2],
                rows[1][0] * n[0] + rows[1][1] * n[1] + rows[1][2] * n[2],
                rows[2][0] * n[0] + rows[2][1] * n[1] + rows[2][2] * n[2], 0.f);
        if (out.dot3(out).getF32() > 1e-12f)
        {
            out.normalize3fast();
        }
    }

    bool finite(const F32* values, int count)
    {
        for (int i = 0; i < count; ++i)
        {
            if (!std::isfinite(values[i]))
            {
                return false;
            }
        }
        return true;
    }

    /// A face the structures can take: triangles, and no index past its vertices.
    bool usable(const LLVolumeFace& face)
    {
        if (face.mNumVertices <= 0 || face.mNumIndices < 3 || face.mNumIndices % 3 != 0 || !face.mPositions ||
            !face.mIndices || !face.mTexCoords)
        {
            return false;
        }
        for (S32 i = 0; i < face.mNumIndices; ++i)
        {
            if (face.mIndices[i] >= face.mNumVertices)
            {
                return false;
            }
        }
        return true;
    }

    /// One line on a worn face for the capture's face list in the log.
    std::string faceNote(LLVOVolume* object, S32 f, const Passes& passes, const RTFaceRecord& record,
                         LLViewerTexture* base, const LLVolumeFace& vf, bool rigged)
    {
        LLVector4a lo, hi;
        lo = vf.mExtents[0];
        hi = vf.mExtents[1];
        return llformat("object %s te %d, %s, pass %u, %s cutoff %.2f, colour alpha %.2f, base %s (%dx%d), %d vertices, "
                        "%s, shadow rule %u, extents (%.3f %.3f %.3f)-(%.3f %.3f %.3f)",
                        object->getID().asString().c_str(), f, rigged ? "rigged" : "rigid", passes.pass,
                        passes.blended ? "blended" : passes.masked ? "masked" : "opaque", record.alphaCutoff,
                        record.baseColor[3], base ? base->getID().asString().c_str() : "none",
                        base ? base->getWidth() : 0, base ? base->getHeight() : 0, vf.mNumVertices,
                        (record.flags & RT_FACE_DOUBLE_SIDED) != 0 ? "double-sided" : "one-sided", record.shadowRule,
                        lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
    }

    U32 kindOf(bool blended, bool double_sided)
    {
        return blended ? (double_sided ? U32(RT_KIND_BLENDED_DOUBLE_SIDED) : U32(RT_KIND_BLENDED))
                       : (double_sided ? U32(RT_KIND_SOLID_DOUBLE_SIDED) : U32(RT_KIND_SOLID));
    }

    // ---- the texture list -----------------------------------------------------------------------------------

    class TextureList
    {
    public:
        U32 slot(LLViewerTexture* texture, Standin standin)
        {
            if (!texture)
            {
                return standin == Standin::FlatNormal ? U32(RT_STANDIN_FLAT_NORMAL)
                     : standin == Standin::Clear      ? U32(RT_STANDIN_CLEAR)
                                                      : U32(RT_STANDIN_WHITE);
            }
            const auto [it, added] = mSlots.try_emplace(texture, U32(mTextures.size()));
            if (added)
            {
                mTextures.emplace_back(texture);
                mStandins.push_back(standin);
            }
            return U32(RT_FIRST_TEXTURE_SLOT) + it->second;
        }

        /// Each texture's RHI texture now: the viewer replaces them during a render.
        void refs(std::vector<TextureRef>& out) const
        {
            out.resize(mTextures.size());
            for (size_t i = 0; i < mTextures.size(); ++i)
            {
                LLImageGL* image = mTextures[i].notNull() ? mTextures[i]->getGLTexture() : nullptr;
                out[i].texture = image ? image->getRHITexture() : nullptr;
                out[i].standin = mStandins[i];
            }
        }

        size_t size() const { return mTextures.size(); }

        /// The CPU bytes the list holds: its vectors by capacity, the map's nodes by their entry and links.
        U64 bytes() const
        {
            return U64(mTextures.capacity()) * sizeof(LLPointer<LLViewerTexture>) + U64(mStandins.capacity()) * sizeof(Standin) +
                   U64(mSlots.size()) * (sizeof(std::pair<const LLViewerTexture* const, U32>) + 2 * sizeof(void*)) +
                   U64(mSlots.bucket_count()) * sizeof(void*);
        }

    private:
        std::unordered_map<const LLViewerTexture*, U32> mSlots;
        std::vector<LLPointer<LLViewerTexture>> mTextures;
        std::vector<Standin> mStandins;
    };

    void assignSlots(RTFaceRecord& record, LLViewerTexture* const textures[4], TextureList& list)
    {
        record.texBase = list.slot(textures[RT_ROLE_BASE], Standin::White);
        record.texNormal = list.slot(textures[RT_ROLE_NORMAL], Standin::FlatNormal);
        record.texORM = list.slot(textures[RT_ROLE_ORM], Standin::White);
        record.texEmissive = list.slot(textures[RT_ROLE_EMISSIVE], Standin::White);
    }

    // ---- shape parts ----------------------------------------------------------------------------------------

    /// What an instance is, for the log.
    enum InfoKind : U32 { INFO_SHAPE, INFO_AVATAR, INFO_ANIMATED, INFO_TERRAIN, INFO_PHANTOM, INFO_TREE, INFO_GRASS,
                          INFO_PARTICLES };
    struct InstanceInfo
    {
        U32 kind = INFO_SHAPE;
        LLUUID id;
        std::string name;
        LLVector3 positionAgent;   // avatars: where the avatar stands (their instances are identities)
        bool self = false;
        bool hasPosition = false;
    };

    /// An instance's identity from frame to frame: its object's (or avatar's) id and its kind; an avatar's kinds count
    /// from AVATAR_KEY, the terrain's regions and the test box from FIXED_KEY in the capture's order; a drawn mesh's
    /// key and DRAWN_KEY plus its source.
    using InstanceKey = std::pair<LLUUID, U32>;
    constexpr U32 DRAWN_KEY = 8;
    constexpr U32 AVATAR_KEY = 16;
    constexpr U32 FIXED_KEY = 32;

    /// One mesh of the built scene, by its index: what it is and what its geometry was made from, so that a frame
    /// tells a part the scene holds from a new one, and new geometry of the same part from the old.
    struct MeshSlot
    {
        std::string identity;        // a shape part's key; an avatar's id and kind; a region's number; the test box
        std::vector<U64> content;    // per geometry: a shape part's volume face arrays and counts (a sculpt's level
                                     // first); an avatar face's source, counts and alpha (what a refit must find
                                     // again)
        LLPointer<LLVolume> volume;  // a shape part's volume, held so that no other volume takes its address
        bool refittable = false;
    };

    /// A terrain region or the test box: placed every frame as the capture placed it.
    struct FixedInstance
    {
        Instance instance;
        RTInstanceRecord record{};
        std::vector<RTFaceRecord> faces; // the instance's faces from its first
        InstanceInfo info;
        bool phantom = false;
    };

    /// The meshes of the built scene and what the frames place as captured; kept from the capture to the render's end.
    struct MeshTable
    {
        std::vector<MeshSlot> slots;                 // by mesh index, appends included
        std::unordered_map<std::string, U32> index;  // identity -> mesh index
        std::vector<FixedInstance> fixed;
        std::unordered_map<LLUUID, U32> owners;      // an avatar captured whole -> its owner number for the render
        U32 nextOwner = 0;
    };

    /// The heap bytes a string holds beyond itself.
    U64 heapBytes(const std::string& s)
    {
        return s.capacity() >= sizeof(std::string) ? U64(s.capacity()) + 1 : 0;
    }

    /// The bytes an avatar face's own arrays hold.
    U64 faceBytes(const CapturedAvatarFace& f)
    {
        return U64(f.positions.capacity() + f.normals.capacity()) * sizeof(LLVector4a) + U64(f.indices.capacity()) * sizeof(U16) +
               U64(f.triangles.capacity()) * sizeof(RTTriangle) + heapBytes(f.note);
    }

    class ShapeLayout : public SceneLayout
    {
    public:
        /// textures: the list the layout's texture slots come from; null: its own.
        ShapeLayout(const LLVector3& origin, CaptureCounts& counts, TextureList* textures = nullptr)
            : mOrigin(origin), mCounts(counts), mTextures(textures ? *textures : mOwnTextures) {}

        void addFace(const CapturedFace& face) override
        {
            const auto key = std::make_pair(face.objectKey, face.kind);
            auto found = mGroupIndex.find(key);
            if (found == mGroupIndex.end())
            {
                found = mGroupIndex.emplace(key, mGroups.size()).first;
                mGroups.emplace_back();
            }
            mGroups[found->second].push_back(face);
        }

        void addAvatar(const CapturedAvatar& avatar) override { mAvatars.push_back(avatar); }

        void addTerrain(const CapturedTerrain& region) override { mTerrain.push_back(region); }

        void addDrawn(const DrawnMesh& mesh) override { mDrawn.push_back(mesh); }

        void emit(SceneDesc& desc, std::vector<TextureRef>& textures) override
        {
            MeshTable table;
            layout(desc, table, nullptr, 0);
            mTextures.refs(textures);
        }

        /// Places every face, avatar and region. updates null (the capture): each part becomes the next mesh of desc
        /// and the table learns it. updates given (a traced frame): desc gets the instances and their records only; a
        /// shape part the table holds keeps its index and goes to updates (Rebuild) only when its geometry is no
        /// longer what it was built from; an avatar's part the table holds goes to updates every frame, Refit when its
        /// faces are the ones built, else Rebuild; anything else is appended at the next index; the regions and the
        /// test box are placed as the capture placed them. walk: the walk's number (a deforming face's content).
        void layout(SceneDesc& desc, MeshTable& table, std::vector<MeshUpdate>* updates, U32 walk)
        {
            desc = SceneDesc();
            mInstanceRecords.clear();
            mFaceRecords.clear();
            mInfos.clear();
            mKeys.clear();
            mAvatarIds.clear();
            mAvatarCosts.clear();
            mShapesMade = 0;
            mPhantomInstance = U32(-1);
            const bool frame = updates != nullptr;
            std::unordered_map<U32, bool> judged; // shape meshes this call made or changed already
            std::unordered_map<const void*, bool> volumes;
            for (auto& faces : mGroups)
            {
                std::sort(faces.begin(), faces.end(),
                          [](const CapturedFace& a, const CapturedFace& b) { return a.volumeFace < b.volumeFace; });
                const CapturedFace& first = faces.front();
                std::string key;
                auto put = [&key](const void* bytes, size_t n) { key.append(static_cast<const char*>(bytes), n); };
                put(&first.volume, sizeof(first.volume));
                put(&first.lod, sizeof(first.lod));
                put(&first.kind, sizeof(first.kind));
                bool planar = false;
                std::vector<U64> content;
                LLVolume* volume = static_cast<LLVolume*>(const_cast<void*>(first.volume));
                if (volume && volume->getParams().isSculpt() && !volume->getParams().isMeshSculpt())
                {
                    // A sculpt made again from a finer level of its texture may reuse its faces' addresses and
                    // counts: the level tells the new shape from the old
                    content.push_back(U64(U32(volume->getSculptLevel())));
                }
                U64 triangles = 0;
                for (const CapturedFace& f : faces)
                {
                    put(&f.volumeFace, sizeof(f.volumeFace));
                    put(&f.alpha, sizeof(f.alpha));
                    planar = planar || f.planar;
                    const LLVolumeFace& vf = *f.source;
                    content.push_back(U64(reinterpret_cast<uintptr_t>(vf.mPositions)));
                    content.push_back(U64(reinterpret_cast<uintptr_t>(vf.mIndices)));
                    content.push_back((U64(U32(vf.mNumVertices)) << 32) | U64(U32(vf.mNumIndices)));
                    if (f.deforms)
                    {
                        content.push_back(U64(walk)); // new vertices every walk: made again every frame
                    }
                    triangles += U64(vf.mNumIndices / 3);
                }
                if (planar)
                {
                    put(first.planarScale, sizeof(first.planarScale));
                }
                volumes[first.volume] = true;
                bool append = false;
                bool differs = false;
                const U32 mesh = slotFor(table, key, content, volume, false, append, differs);
                if (append)
                {
                    putMesh(desc, updates, mesh, MeshChange::Append, staticMesh(faces));
                    judged.emplace(mesh, true);
                    ++mCounts.shapeParts;
                    ++mShapesMade;
                }
                else if (frame && differs && judged.emplace(mesh, true).second)
                {
                    putMesh(desc, updates, mesh, MeshChange::Rebuild, staticMesh(faces));
                    ++mShapesMade;
                }
                place(desc, mesh, U32(faces.size()), first.objectToAgent, first.kind, 0, 0);
                mInfos.push_back({ INFO_SHAPE, first.objectId });
                mKeys.emplace_back(first.objectId, first.kind);
                for (const CapturedFace& f : faces)
                {
                    RTFaceRecord record = f.record;
                    assignSlots(record, f.textures, mTextures);
                    mFaceRecords.push_back(record);
                }
                mCounts.placedTriangles += triangles;
                ++mCounts.copies;
            }
            mCounts.shapes = U32(volumes.size());

            static const F32 identity[12] = { 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f };
            for (CapturedAvatar& avatar : mAvatars)
            {
                mAvatarIds.push_back(avatar.id);
                AvatarCost cost;
                cost.owner = avatar.owner;
                cost.distance = avatar.distance;
                cost.cpuBytes = sizeof(CapturedAvatar) + heapBytes(avatar.name) +
                                U64(avatar.faces.capacity()) * sizeof(CapturedAvatarFace);
                for (const CapturedAvatarFace& f : avatar.faces)
                {
                    cost.cpuBytes += faceBytes(f);
                }
                for (U32 kind = 0; kind < 4; ++kind)
                {
                    Mesh mesh;
                    std::vector<const CapturedAvatarFace*> faces;
                    std::vector<U64> content;
                    for (CapturedAvatarFace& f : avatar.faces)
                    {
                        if (f.kind != kind)
                        {
                            continue;
                        }
                        for (RTTriangle& t : f.triangles)
                        {
                            t.face = U32(faces.size());
                        }
                        faces.push_back(&f);
                        Geometry g;
                        g.positions = f.positions.front().getF32ptr();
                        g.vertexCount = U32(f.positions.size());
                        g.normals = f.normals.size() == f.positions.size() ? f.normals.front().getF32ptr() : nullptr;
                        g.indices = f.indices.data();
                        g.indexType = IndexType::U16;
                        g.indexCount = U32(f.indices.size());
                        g.triangleData = f.triangles.data();
                        g.alpha = f.alpha;
                        mesh.geometries.push_back(g);
                        content.push_back(f.source);
                        content.push_back((U64(g.vertexCount) << 32) | U64(g.indexCount));
                        content.push_back(U64(f.alpha) | (g.normals ? 0x100ull : 0ull));
                    }
                    if (faces.empty())
                    {
                        continue;
                    }
                    mesh.label = llformat("avatar %u kind %u", avatar.owner, kind);
                    mesh.refittable = true;
                    const U64 triangles = triangleCount(mesh);
                    mCounts.uniqueTriangles += triangles;
                    mCounts.placedTriangles += triangles;
                    const U32 face_count = U32(mesh.geometries.size());
                    cost.cpuBytes += sizeof(Mesh) + U64(mesh.geometries.capacity()) * sizeof(Geometry) + heapBytes(mesh.label) +
                                     U64(face_count) * sizeof(RTFaceRecord) + sizeof(Instance) + sizeof(RTInstanceRecord) +
                                     sizeof(InstanceInfo) + sizeof(InstanceKey);
                    bool append = false;
                    bool differs = false;
                    const U32 index = slotFor(table, "avatar " + avatar.id.asString() + llformat(" kind %u", kind), content,
                                              nullptr, true, append, differs);
                    if (append || frame)
                    {
                        putMesh(desc, updates, index,
                                append ? MeshChange::Append : (differs ? MeshChange::Rebuild : MeshChange::Refit),
                                std::move(mesh));
                    }
                    cost.meshes.push_back(index);
                    place(desc, index, face_count, identity, kind, avatar.owner,
                          RT_INST_AVATAR | (avatar.rigged ? U32(RT_INST_RIGGED) : 0U), true);
                    mInfos.push_back({ avatar.animated ? INFO_ANIMATED : INFO_AVATAR, avatar.id, avatar.name,
                                       avatar.positionAgent, avatar.self, true });
                    mKeys.emplace_back(avatar.id, AVATAR_KEY + kind);
                    for (const CapturedAvatarFace* f : faces)
                    {
                        RTFaceRecord record = f->record;
                        assignSlots(record, f->textures, mTextures);
                        mFaceRecords.push_back(record);
                    }
                }
                mAvatarCosts.emplace_back(avatar.id, std::move(cost));
            }

            // Linden trees and grass: a structure each under an identity instance, built again when their copied
            // vertices may differ; the particles: one refittable structure, a geometry each, posed again every frame
            std::unordered_map<U64, bool> drawn_keys;
            std::vector<DrawnMesh*> particles;
            for (DrawnMesh& d : mDrawn)
            {
                if (!drawnUsable(d))
                {
                    continue;
                }
                if (d.source == DrawnMesh::Source::Particles)
                {
                    particles.push_back(&d);
                    continue;
                }
                if (!drawn_keys.emplace(d.key, true).second)
                {
                    continue;
                }
                for (RTTriangle& t : d.triangles)
                {
                    t.face = 0;
                }
                Mesh mesh;
                mesh.geometries.push_back(drawnGeometry(d));
                mesh.label = d.source == DrawnMesh::Source::Tree ? "tree" : "grass";
                std::vector<U64> content = { d.contentKey, (U64(d.positions.size()) << 32) | U64(d.indices.size()),
                                             U64(d.alpha) };
                bool append = false;
                bool differs = false;
                const U32 index = slotFor(table, llformat("drawn %u %016llx", U32(d.source), (unsigned long long)d.key),
                                          content, nullptr, false, append, differs);
                if (append || (frame && differs))
                {
                    putMesh(desc, updates, index, append ? MeshChange::Append : MeshChange::Rebuild, std::move(mesh));
                    ++mShapesMade;
                }
                const U64 triangles = U64(d.indices.size() / 3);
                mCounts.uniqueTriangles += triangles;
                mCounts.placedTriangles += triangles;
                place(desc, index, 1, identity, d.kind, 0, 0, true);
                InstanceInfo info{ d.source == DrawnMesh::Source::Tree ? INFO_TREE : INFO_GRASS, d.objectId };
                info.positionAgent = LLVector3(d.positions.front().getF32ptr()) + mOrigin;
                info.hasPosition = true;
                mInfos.push_back(info);
                mKeys.emplace_back(drawnId(d.key), DRAWN_KEY + U32(d.source));
                RTFaceRecord record = d.record;
                assignSlots(record, d.textures, mTextures);
                mFaceRecords.push_back(record);
            }
            if (!particles.empty())
            {
                Mesh mesh;
                std::vector<U64> content;
                U64 triangles = 0;
                for (size_t i = 0; i < particles.size(); ++i)
                {
                    DrawnMesh& d = *particles[i];
                    for (RTTriangle& t : d.triangles)
                    {
                        t.face = U32(i);
                    }
                    mesh.geometries.push_back(drawnGeometry(d));
                    content.push_back((U64(d.positions.size()) << 32) | U64(d.indices.size()));
                    content.push_back(U64(d.alpha) | (d.colours.size() == d.positions.size() ? 0x100ull : 0ull));
                    triangles += U64(d.indices.size() / 3);
                }
                mesh.label = "particles";
                mesh.refittable = true;
                mCounts.uniqueTriangles += triangles;
                mCounts.placedTriangles += triangles;
                bool append = false;
                bool differs = false;
                const U32 index = slotFor(table, "particles", content, nullptr, true, append, differs);
                if (append || frame)
                {
                    putMesh(desc, updates, index,
                            append ? MeshChange::Append : (differs ? MeshChange::Rebuild : MeshChange::Refit),
                            std::move(mesh));
                }
                place(desc, index, U32(particles.size()), identity, particles.front()->kind, 0, 0, true);
                mInfos.push_back({ INFO_PARTICLES });
                mKeys.emplace_back(LLUUID::null, DRAWN_KEY + U32(DrawnMesh::Source::Particles));
                for (const DrawnMesh* d : particles)
                {
                    RTFaceRecord record = d->record;
                    assignSlots(record, d->textures, mTextures);
                    mFaceRecords.push_back(record);
                }
            }

            if (frame)
            {
                // the regions and the test box as captured, in the capture's order
                for (size_t i = 0; i < table.fixed.size(); ++i)
                {
                    const FixedInstance& f = table.fixed[i];
                    RTInstanceRecord record = f.record;
                    record.firstFace = U32(mFaceRecords.size());
                    if (f.phantom)
                    {
                        mPhantomInstance = U32(desc.instances.size());
                    }
                    desc.instances.push_back(f.instance);
                    mInstanceRecords.push_back(record);
                    mFaceRecords.insert(mFaceRecords.end(), f.faces.begin(), f.faces.end());
                    mInfos.push_back(f.info);
                    mKeys.emplace_back(LLUUID::null, FIXED_KEY + U32(i));
                }
            }

            for (size_t r = 0; !frame && r < mTerrain.size(); ++r)
            {
                CapturedTerrain& region = mTerrain[r];
                Mesh mesh;
                Geometry g;
                g.positions = region.positions.front().getF32ptr();
                g.vertexCount = U32(region.positions.size());
                g.normals = region.normals.size() == region.positions.size() ? region.normals.front().getF32ptr() : nullptr;
                g.indices = region.indices.data();
                g.indexType = IndexType::U32;
                g.indexCount = U32(region.indices.size());
                g.triangleData = region.triangles.data();
                g.alpha = Alpha::Opaque;
                mesh.geometries.push_back(g);
                mesh.label = "terrain";
                std::vector<U64> content;
                bool append = false;
                bool differs = false;
                const U32 index = slotFor(table, llformat("terrain %u", U32(r)), content, nullptr, false, append, differs);
                putMesh(desc, nullptr, index, MeshChange::Append, std::move(mesh));
                const U64 triangles = U64(region.indices.size() / 3);
                mCounts.uniqueTriangles += triangles;
                mCounts.placedTriangles += triangles;
                place(desc, index, region.pbr ? 5 : 1, identity, RT_KIND_TERRAIN, 0, RT_INST_TERRAIN, true);
                mInfos.push_back({ INFO_TERRAIN });
                RTFaceRecord record = region.record;
                if (region.pbr)
                {
                    // the alpha ramp; the four materials follow as the instance's faces 1-4
                    record.texExtra = mTextures.slot(region.textures[4], Standin::White);
                }
                else if (record.flags & RT_FACE_TERRAIN)
                {
                    // the four detail textures in the four roles' slots, mixed by the alpha ramp
                    record.texBase = mTextures.slot(region.textures[0], Standin::White);
                    record.texNormal = mTextures.slot(region.textures[1], Standin::White);
                    record.texORM = mTextures.slot(region.textures[2], Standin::White);
                    record.texEmissive = mTextures.slot(region.textures[3], Standin::White);
                    record.texExtra = mTextures.slot(region.textures[4], Standin::White);
                }
                mFaceRecords.push_back(record);
                for (size_t m = 0; region.pbr && m < region.materials.size(); ++m)
                {
                    RTFaceRecord material = region.materials[m];
                    assignSlots(material, region.materialTextures[m].data(), mTextures);
                    mFaceRecords.push_back(material);
                }
                fix(desc, table, false);
            }

            if (mPhantom && !frame)
            {
                // A unit box about the origin, placed each frame by the caller: present in the capture only
                static const F32 corners[8][3] = { { -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f },
                                                   { -0.5f, 0.5f, -0.5f }, { -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f },
                                                   { 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f } };
                static const U16 sides[36] = { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4,
                                               1, 2, 6, 1, 6, 5, 2, 3, 7, 2, 7, 6, 3, 0, 4, 3, 4, 7 };
                mPhantomPositions.resize(8);
                for (int i = 0; i < 8; ++i)
                {
                    mPhantomPositions[size_t(i)].set(corners[i][0], corners[i][1], corners[i][2], 0.f);
                }
                mPhantomIndices.assign(sides, sides + 36);
                mPhantomTriangles.assign(12, RTTriangle{});
                for (U32 t = 0; t < 12; ++t)
                {
                    mPhantomTriangles[t].number = t;
                }
                Mesh mesh;
                Geometry g;
                g.positions = mPhantomPositions.front().getF32ptr();
                g.vertexCount = 8;
                g.indices = mPhantomIndices.data();
                g.indexType = IndexType::U16;
                g.indexCount = 36;
                g.triangleData = mPhantomTriangles.data();
                g.alpha = Alpha::Opaque;
                mesh.geometries.push_back(g);
                mesh.label = "phantom";
                std::vector<U64> content;
                bool append = false;
                bool differs = false;
                const U32 index = slotFor(table, "phantom", content, nullptr, false, append, differs);
                putMesh(desc, nullptr, index, MeshChange::Append, std::move(mesh));
                place(desc, index, 1, identity, RT_KIND_SOLID_DOUBLE_SIDED, 0, 0, true);
                mInfos.push_back({ INFO_PHANTOM });
                mPhantomInstance = U32(desc.instances.size() - 1);
                RTFaceRecord record{};
                record.flags = RT_FACE_PBR | RT_FACE_DOUBLE_SIDED;
                record.alphaMode = RT_ALPHA_OPAQUE;
                record.shadeKind = RT_SHADE_DEFERRED_PBR;
                record.shadowRule = RT_SHADOW_OPAQUE;
                for (U32 role = 0; role < 4; ++role)
                {
                    storeTransform(record, role, Affine());
                }
                record.baseColor[0] = record.baseColor[1] = record.baseColor[2] = record.baseColor[3] = 1.f;
                record.roughness = 1.f;
                record.texBase = record.texORM = record.texEmissive = RT_STANDIN_WHITE;
                record.texNormal = RT_STANDIN_FLAT_NORMAL;
                mFaceRecords.push_back(record);
                fix(desc, table, true);
            }

            desc.instanceRecords = std::as_bytes(std::span<const RTInstanceRecord>(mInstanceRecords));
            desc.faceRecords = std::as_bytes(std::span<const RTFaceRecord>(mFaceRecords));
        }

        const TextureList& textureList() const { return mTextures; }
        TextureList& textureList() { return mTextures; }
        const std::vector<RTInstanceRecord>& instanceRecords() const { return mInstanceRecords; }
        const std::vector<RTFaceRecord>& faceRecords() const { return mFaceRecords; }
        const std::vector<InstanceInfo>& infos() const { return mInfos; }
        /// Per instance of the last layout, in its order.
        const std::vector<InstanceKey>& keys() const { return mKeys; }
        /// The avatars placed whole by the last layout, nearest first.
        const std::vector<LLUUID>& avatarIds() const { return mAvatarIds; }
        /// Per avatar placed whole, nearest first: its meshes and the CPU bytes its faces and records hold here.
        const std::vector<std::pair<LLUUID, AvatarCost>>& avatarCosts() const { return mAvatarCosts; }
        /// Shape parts the last layout made: appended, or rebuilt in a frame.
        U32 shapesMade() const { return mShapesMade; }

        /// A box present in the capture only, placed by the frames (a test of the depth check).
        void addPhantom() { mPhantom = true; }
        U32 phantomInstance() const { return mPhantomInstance; }

        /// Each masked or blended face as captured, before emit, with its geometry's alpha to change.
        template <typename Visit>
        void forEachAlphaFace(const Visit& visit)
        {
            for (auto& faces : mGroups)
            {
                for (CapturedFace& f : faces)
                {
                    if (f.alpha != Alpha::Opaque)
                    {
                        visit(f.alpha, f.record, f.textures[RT_ROLE_BASE]);
                    }
                }
            }
            for (CapturedAvatar& avatar : mAvatars)
            {
                for (CapturedAvatarFace& f : avatar.faces)
                {
                    if (f.alpha != Alpha::Opaque)
                    {
                        visit(f.alpha, f.record, f.textures[RT_ROLE_BASE]);
                    }
                }
            }
            // trees and grass whose vertex colours are all opaque: their texture alone decides; particles never
            for (DrawnMesh& d : mDrawn)
            {
                if (d.alpha == Alpha::Opaque || d.source == DrawnMesh::Source::Particles)
                {
                    continue;
                }
                bool opaque_colours = true;
                for (const U32 c : d.colours)
                {
                    opaque_colours = opaque_colours && (c >> 24) == 0xFFu;
                }
                if (opaque_colours)
                {
                    visit(d.alpha, d.record, d.textures[RT_ROLE_BASE]);
                }
            }
        }

        /// The CPU bytes the layout holds: every vector by its capacity, map nodes by their entry and links.
        U64 cpuBytes() const
        {
            U64 bytes = U64(mFaceRecords.capacity()) * sizeof(RTFaceRecord) +
                        U64(mInstanceRecords.capacity()) * sizeof(RTInstanceRecord) +
                        U64(mInfos.capacity()) * sizeof(InstanceInfo) + U64(mKeys.capacity()) * sizeof(InstanceKey) +
                        U64(mAvatarIds.capacity()) * sizeof(LLUUID) +
                        U64(mAvatarCosts.capacity()) * sizeof(std::pair<LLUUID, AvatarCost>) +
                        U64(mGroups.capacity()) * sizeof(std::vector<CapturedFace>) +
                        U64(mTriangles.capacity()) * sizeof(std::vector<RTTriangle>) +
                        U64(mAvatars.capacity()) * sizeof(CapturedAvatar) + U64(mTerrain.capacity()) * sizeof(CapturedTerrain) +
                        U64(mGroupIndex.size()) * (sizeof(std::pair<const std::pair<U64, U32>, size_t>) + 4 * sizeof(void*)) +
                        U64(mPhantomPositions.capacity()) * sizeof(LLVector4a) + U64(mPhantomIndices.capacity()) * sizeof(U16) +
                        U64(mPhantomTriangles.capacity()) * sizeof(RTTriangle);
            for (const InstanceInfo& info : mInfos)
            {
                bytes += heapBytes(info.name);
            }
            for (const auto& entry : mAvatarCosts)
            {
                bytes += U64(entry.second.meshes.capacity()) * sizeof(U32);
            }
            for (const auto& faces : mGroups)
            {
                bytes += U64(faces.capacity()) * sizeof(CapturedFace);
            }
            for (const auto& triangles : mTriangles)
            {
                bytes += U64(triangles.capacity()) * sizeof(RTTriangle);
            }
            for (const CapturedAvatar& avatar : mAvatars)
            {
                bytes += U64(avatar.faces.capacity()) * sizeof(CapturedAvatarFace) + heapBytes(avatar.name);
                for (const CapturedAvatarFace& f : avatar.faces)
                {
                    bytes += faceBytes(f);
                }
            }
            for (const CapturedTerrain& region : mTerrain)
            {
                bytes += U64(region.positions.capacity() + region.normals.capacity()) * sizeof(LLVector4a) +
                         U64(region.indices.capacity()) * sizeof(U32) + U64(region.triangles.capacity()) * sizeof(RTTriangle);
            }
            bytes += U64(mDrawn.capacity()) * sizeof(DrawnMesh);
            for (const DrawnMesh& d : mDrawn)
            {
                bytes += U64(d.positions.capacity() + d.normals.capacity()) * sizeof(LLVector4a) +
                         U64(d.colours.capacity()) * sizeof(U32) + U64(d.indices.capacity()) * sizeof(U16) +
                         U64(d.triangles.capacity()) * sizeof(RTTriangle) + heapBytes(d.note);
            }
            if (&mTextures == &mOwnTextures)
            {
                bytes += mOwnTextures.bytes();
            }
            return bytes;
        }

        /// Each drawn mesh as captured, before emit.
        std::vector<DrawnMesh>& drawnMeshes() { return mDrawn; }

    private:
        /// A drawn mesh with triangles whose indices lie within its vertices and whose arrays agree.
        static bool drawnUsable(const DrawnMesh& d)
        {
            if (d.indices.size() < 3 || d.positions.empty() || d.positions.size() > 65536 ||
                d.triangles.size() != d.indices.size() / 3)
            {
                return false;
            }
            for (const U16 i : d.indices)
            {
                if (size_t(i) >= d.positions.size())
                {
                    return false;
                }
            }
            return true;
        }

        static Geometry drawnGeometry(const DrawnMesh& d)
        {
            Geometry g;
            g.positions = d.positions.front().getF32ptr();
            g.vertexCount = U32(d.positions.size());
            g.normals = d.normals.size() == d.positions.size() ? d.normals.front().getF32ptr() : nullptr;
            g.colors = d.colours.size() == d.positions.size() ? reinterpret_cast<const U8*>(d.colours.data()) : nullptr;
            g.indices = d.indices.data();
            g.indexType = IndexType::U16;
            g.indexCount = U32((d.indices.size() / 3) * 3);
            g.triangleData = d.triangles.data();
            g.alpha = d.alpha;
            return g;
        }

        /// A drawn mesh's key as an instance's identity.
        static LLUUID drawnId(U64 key)
        {
            LLUUID id;
            memcpy(id.mData, &key, sizeof(key));
            return id;
        }

        static U64 triangleCount(const Mesh& mesh)
        {
            U64 n = 0;
            for (const Geometry& g : mesh.geometries)
            {
                n += g.indexCount / 3;
            }
            return n;
        }

        /// The table's mesh for `identity`: a known one keeps its index (differs: its content is not the one kept,
        /// which it then becomes); an unknown one takes the next index and the table learns it (append).
        static U32 slotFor(MeshTable& table, const std::string& identity, std::vector<U64>& content, LLVolume* volume,
                           bool refittable, bool& append, bool& differs)
        {
            const auto [it, added] = table.index.try_emplace(identity, U32(table.slots.size()));
            append = added;
            differs = false;
            if (added)
            {
                MeshSlot slot;
                slot.identity = identity;
                slot.content = std::move(content);
                slot.volume = volume;
                slot.refittable = refittable;
                table.slots.push_back(std::move(slot));
                return it->second;
            }
            MeshSlot& slot = table.slots[it->second];
            differs = slot.content != content;
            if (differs)
            {
                slot.content = std::move(content);
            }
            return it->second;
        }

        /// A mesh made: into desc in the capture (its index is desc's next), into updates in a frame.
        static void putMesh(SceneDesc& desc, std::vector<MeshUpdate>* updates, U32 index, MeshChange change, Mesh&& mesh)
        {
            if (updates)
            {
                MeshUpdate update;
                update.mesh = index;
                update.change = change;
                update.desc = std::move(mesh);
                updates->push_back(std::move(update));
            }
            else
            {
                desc.meshes.push_back(std::move(mesh));
            }
        }

        /// The instance just placed is a region or the test box: the frames place it as it is now.
        void fix(const SceneDesc& desc, MeshTable& table, bool phantom)
        {
            FixedInstance f;
            f.instance = desc.instances.back();
            f.record = mInstanceRecords.back();
            const size_t faces = llclamp(size_t(f.record.faceCount), size_t(1), mFaceRecords.size());
            f.faces.assign(mFaceRecords.end() - std::ptrdiff_t(faces), mFaceRecords.end());
            f.info = mInfos.back();
            f.phantom = phantom;
            mKeys.emplace_back(LLUUID::null, FIXED_KEY + U32(table.fixed.size()));
            table.fixed.push_back(std::move(f));
        }

        /// One structure for a copy's faces of one kind: the volume's faces as they are, UVs as the raster's.
        Mesh staticMesh(const std::vector<CapturedFace>& faces)
        {
            Mesh mesh;
            for (size_t i = 0; i < faces.size(); ++i)
            {
                const CapturedFace& f = faces[i];
                const LLVolumeFace& vf = *f.source;
                std::vector<RTTriangle>& triangles = mTriangles.emplace_back(size_t(vf.mNumIndices / 3));
                LLVector4a scale;
                scale.set(f.planarScale[0], f.planarScale[1], f.planarScale[2], 1.f);
                auto uv = [&](U16 index) -> LLVector2
                {
                    if (f.planar && vf.mNormals)
                    {
                        LLVector4a p;
                        p.setMul(vf.mPositions[index], scale);
                        return planarCoordinates(vf.mNormals[index], p);
                    }
                    return vf.mTexCoords[index];
                };
                for (size_t t = 0; t < triangles.size(); ++t)
                {
                    RTTriangle& tri = triangles[t];
                    const U16 i0 = vf.mIndices[t * 3], i1 = vf.mIndices[t * 3 + 1], i2 = vf.mIndices[t * 3 + 2];
                    const LLVector2 a = uv(i0), b = uv(i1), c = uv(i2);
                    tri.uv0[0] = a.mV[0]; tri.uv0[1] = a.mV[1];
                    tri.uv1[0] = b.mV[0]; tri.uv1[1] = b.mV[1];
                    tri.uv2[0] = c.mV[0]; tri.uv2[1] = c.mV[1];
                    tri.face = U32(i);
                    tri.number = (U32(t) & 0xFFFFFFu) |
                                 densityBits(vf.mPositions[i0], vf.mPositions[i1], vf.mPositions[i2], a, b, c);
                }
                Geometry g;
                g.positions = vf.mPositions[0].getF32ptr();
                g.vertexCount = U32(vf.mNumVertices);
                g.normals = vf.mNormals ? vf.mNormals[0].getF32ptr() : nullptr;
                g.indices = vf.mIndices;
                g.indexType = IndexType::U16;
                g.indexCount = U32(vf.mNumIndices);
                g.triangleData = triangles.data();
                g.alpha = f.alpha;
                mesh.geometries.push_back(g);
                mCounts.uniqueTriangles += U64(vf.mNumIndices / 3);
            }
            mesh.label = "shape";
            return mesh;
        }

        void place(SceneDesc& desc, U32 mesh, U32 face_count, const F32 columns_agent[12], U32 kind, U32 owner, U32 flags,
                   bool scene_space = false)
        {
            Instance instance;
            instance.mesh = mesh;
            const bool blended = kind == RT_KIND_BLENDED || kind == RT_KIND_BLENDED_DOUBLE_SIDED;
            const bool avatar = (flags & RT_INST_AVATAR) != 0;
            instance.mask = U8(kind == RT_KIND_TERRAIN ? RT_MASK_TERRAIN
                               : avatar ? (blended ? RT_MASK_AVATAR_BLENDED : RT_MASK_AVATAR)
                                        : (blended ? RT_MASK_STATIC_BLENDED : RT_MASK_STATIC));
            instance.doubleSided = kind == RT_KIND_SOLID_DOUBLE_SIDED || kind == RT_KIND_BLENDED_DOUBLE_SIDED;
            instance.flipFacing = false;
            for (int i = 0; i < 12; ++i)
            {
                instance.columns[i] = columns_agent[i];
            }
            if (!scene_space)
            {
                for (int r = 0; r < 3; ++r)
                {
                    instance.columns[9 + r] -= mOrigin.mV[r];
                }
            }
            RTInstanceRecord record{};
            F32 normals[3][3];
            normalRows(instance.columns, normals);
            for (int r = 0; r < 3; ++r)
            {
                for (int c = 0; c < 4; ++c)
                {
                    record.objectToScene[r][c] = instance.columns[c * 3 + r];
                }
                for (int c = 0; c < 3; ++c)
                {
                    record.normalToScene[r][c] = normals[r][c];
                }
                record.normalToScene[r][3] = 0.f;
            }
            record.firstFace = U32(mFaceRecords.size());
            record.mesh = mesh;
            record.flags = flags | (blended ? U32(RT_INST_BLENDED) : 0U) | (instance.doubleSided ? U32(RT_INST_DOUBLE_SIDED) : 0U) |
                           (determinant(instance.columns) < 0.f ? U32(RT_INST_MIRRORED) : 0U);
            record.owner = owner;
            record.faceCount = face_count;
            record.kind = kind;
            desc.instances.push_back(instance);
            mInstanceRecords.push_back(record);
        }

        LLVector3 mOrigin;
        CaptureCounts& mCounts;
        TextureList mOwnTextures;
        TextureList& mTextures;
        std::map<std::pair<U64, U32>, size_t> mGroupIndex;
        std::vector<std::vector<CapturedFace>> mGroups;
        std::vector<CapturedAvatar> mAvatars;
        std::vector<CapturedTerrain> mTerrain;
        std::vector<DrawnMesh> mDrawn;
        std::vector<std::vector<RTTriangle>> mTriangles;
        std::vector<RTInstanceRecord> mInstanceRecords;
        std::vector<RTFaceRecord> mFaceRecords;
        std::vector<InstanceInfo> mInfos;
        std::vector<InstanceKey> mKeys;
        std::vector<LLUUID> mAvatarIds;
        std::vector<std::pair<LLUUID, AvatarCost>> mAvatarCosts;
        U32 mShapesMade = 0;
        bool mPhantom = false;
        U32 mPhantomInstance = U32(-1);
        std::vector<LLVector4a> mPhantomPositions;
        std::vector<U16> mPhantomIndices;
        std::vector<RTTriangle> mPhantomTriangles;
    };

    // ---- the face record ------------------------------------------------------------------------------------

    /// The face record from what the raster's shaders read for this face, and the textures of its four roles.
    void fillRecord(LLFace* face, LLVOVolume* object, const Passes& passes, bool planar, RTFaceRecord& record,
                    LLViewerTexture* textures[4])
    {
        const LLTextureEntry* te = face->getTextureEntry();
        const LLDrawInfo* info = passes.info;
        record = RTFaceRecord{};
        const bool animated = face->isState(LLFace::TEXTURE_ANIM) && face->mTextureMatrix;
        const Affine animation = animated ? animationTransform(*face->mTextureMatrix) : Affine();
        LLFetchedGLTFMaterial* gltf = info ? info->mGLTFMaterial.get() : nullptr;
        if (!gltf && te && te->getGLTFRenderMaterial())
        {
            gltf = dynamic_cast<LLFetchedGLTFMaterial*>(te->getGLTFRenderMaterial());
        }
        const bool media = face->hasMedia();
        U32 flags = 0;
        if (gltf)
        {
            flags |= RT_FACE_PBR;
            for (U32 role = 0; role < 4; ++role)
            {
                storeTransform(record, role, gltfTransform(gltf->mTextureTransform[role], animation));
            }
            for (int i = 0; i < 4; ++i)
            {
                record.baseColor[i] = gltf->mBaseColor.mV[i];
            }
            for (int i = 0; i < 3; ++i)
            {
                record.emissive[i] = gltf->mEmissiveColor.mV[i];
            }
            record.roughness = gltf->mRoughnessFactor;
            record.metallic = gltf->mMetallicFactor;
            if (gltf->mDoubleSided)
            {
                flags |= RT_FACE_DOUBLE_SIDED;
            }
            textures[RT_ROLE_BASE] = media ? face->getTexture() : gltf->mBaseColorTexture.get();
            textures[RT_ROLE_NORMAL] = gltf->mNormalTexture.get();
            textures[RT_ROLE_ORM] = gltf->mMetallicRoughnessTexture.get();
            textures[RT_ROLE_EMISSIVE] = gltf->mEmissiveTexture.get();
        }
        else
        {
            const LLMaterial* material = te ? te->getMaterialParams().get() : nullptr;
            F32 os = 0.f, ot = 0.f, ms = 1.f, mt = 1.f;
            F32 r = 0.f;
            if (te)
            {
                r = te->getRotation();
                te->getOffset(&os, &ot);
                te->getScale(&ms, &mt);
            }
            const Affine base = animated ? animation : legacyTransform(r, os, ot, ms, mt);
            storeTransform(record, RT_ROLE_BASE, base);
            storeTransform(record, RT_ROLE_EMISSIVE, base);
            Affine normal = base;
            Affine specular = base;
            if (material && !(object && object->mTextureAnimp))
            {
                material->getNormalOffset(os, ot);
                material->getNormalRepeat(ms, mt);
                normal = legacyTransform(material->getNormalRotation(), os, ot, ms, mt);
                material->getSpecularOffset(os, ot);
                material->getSpecularRepeat(ms, mt);
                specular = legacyTransform(material->getSpecularRotation(), os, ot, ms, mt);
            }
            storeTransform(record, RT_ROLE_NORMAL, normal);
            storeTransform(record, RT_ROLE_ORM, specular);
            if (te)
            {
                const LLColor4& colour = te->getColor();
                for (int i = 0; i < 4; ++i)
                {
                    record.baseColor[i] = colour.mV[i];
                }
            }
            if (info)
            {
                for (int i = 0; i < 4; ++i)
                {
                    record.specular[i] = info->mSpecColor.mV[i];
                }
                record.envIntensity = info->mEnvIntensity;
            }
            if (material)
            {
                flags |= RT_FACE_LEGACY_MATERIAL;
            }
            if (te && te->getFullbright())
            {
                flags |= RT_FACE_FULLBRIGHT;
            }
            textures[RT_ROLE_BASE] = face->getTexture(LLRender::DIFFUSE_MAP);
            textures[RT_ROLE_NORMAL] = material ? face->getTexture(LLRender::NORMAL_MAP) : nullptr;
            textures[RT_ROLE_ORM] = material ? face->getTexture(LLRender::SPECULAR_MAP) : nullptr;
            textures[RT_ROLE_EMISSIVE] = nullptr;
        }
        record.emissive[3] = te ? te->getGlow() : 0.f;
        record.alphaCutoff = passes.masked ? passes.cutoff : 0.f;
        record.alphaMode = passes.blended ? RT_ALPHA_BLEND : (passes.masked ? RT_ALPHA_MASK : RT_ALPHA_OPAQUE);
        if (passes.fullbright)
        {
            flags |= RT_FACE_FULLBRIGHT;
        }
        if (passes.emissiveMask)
        {
            flags |= RT_FACE_EMISSIVE_MASK;
        }
        if (passes.forward)
        {
            flags |= RT_FACE_FORWARD;
        }
        if (passes.rigged)
        {
            flags |= RT_FACE_RIGGED;
        }
        if (media)
        {
            flags |= RT_FACE_MEDIA;
        }
        if (planar)
        {
            flags |= RT_FACE_PLANAR;
        }
        if (animated)
        {
            flags |= RT_FACE_ANIMATED;
        }
        record.flags = flags;
        record.seed = (object ? object->getID().getCRC32() : 0U) ^ (U32(face->getTEOffset()) * 0x9E3779B9u);
        record.pass = passes.pass;

        bool rigged_key = false;
        const U32 base_pass = basePass(passes.pass, rigged_key);
        // A legacy face drawn in a pass whose program writes no shine (the legacy masks, grass, full bright, the
        // emboss overlay) has none, whatever its draw info holds
        if (!gltf && (base_pass == LLRenderPass::PASS_ALPHA_MASK || base_pass == LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK ||
                      base_pass == LLRenderPass::PASS_GRASS || base_pass == LLRenderPass::PASS_FULLBRIGHT ||
                      base_pass == LLRenderPass::PASS_POST_BUMP))
        {
            record.specular[0] = record.specular[1] = record.specular[2] = record.specular[3] = 0.f;
            record.envIntensity = 0.f;
        }
        // A legacy bump without a material (bumpF): the image LLDrawPoolBump::bindBumpMap binds as the normal map at
        // the base transform, and the shine the vertex alpha carries (LLFace's shininess in alpha) as its specular and
        // environment
        if (!gltf && base_pass == LLRenderPass::PASS_BUMP && te && te->getMaterialParams().isNull())
        {
            const U8 code = te->getBumpmap();
            LLViewerFetchedTexture* diffuse = LLViewerTextureManager::staticCastToFetchedTexture(textures[RT_ROLE_BASE]);
            LLViewerTexture* bump = nullptr;
            if (diffuse && (code == BE_BRIGHTNESS || code == BE_DARKNESS))
            {
                bump = gBumpImageList.getBrightnessDarknessImage(diffuse, code);
            }
            else if (diffuse && code != BE_NO_BUMP && code < LLStandardBumpmap::sStandardBumpmapCount)
            {
                bump = gStandardBumpmapList[code].mImage.get();
            }
            if (bump)
            {
                textures[RT_ROLE_NORMAL] = bump;
                for (int row = 0; row < 2; ++row)
                {
                    for (int c = 0; c < 4; ++c)
                    {
                        record.xform[RT_ROLE_NORMAL][row][c] = record.xform[RT_ROLE_BASE][row][c];
                    }
                }
                record.flags |= RT_FACE_LEGACY_BUMP;
                static const F32 shine_to_alpha[4] = { 0.f, 0.25f, 0.5f, 0.75f };
                const F32 a = F32(U8(shine_to_alpha[llmin(U32(te->getShiny()), 3U)] * 255)) / 255.f;
                record.specular[0] = record.specular[1] = record.specular[2] = record.specular[3] = a;
                record.envIntensity = a;
            }
        }
        // The program that draws the face: blended faces by the alpha pool's choice, the others by their pass
        if (passes.blended)
        {
            record.shadeKind = gltf ? U32(RT_SHADE_FORWARD_PBR)
                             : (flags & RT_FACE_FULLBRIGHT) ? U32(RT_SHADE_FULLBRIGHT)
                             : (flags & RT_FACE_LEGACY_MATERIAL) ? U32(RT_SHADE_FORWARD_MATERIAL)
                                                                 : U32(RT_SHADE_FORWARD_LEGACY);
        }
        else if (passes.fullbright)
        {
            record.shadeKind = base_pass == LLRenderPass::PASS_FULLBRIGHT_SHINY ? U32(RT_SHADE_FULLBRIGHT_SHINY)
                                                                               : U32(RT_SHADE_FULLBRIGHT);
        }
        else
        {
            record.shadeKind = gltf ? U32(RT_SHADE_DEFERRED_PBR) : U32(RT_SHADE_DEFERRED_LEGACY);
        }
        // The shadow pass that draws the face (LLPipeline::renderShadow): the opaque list casts solid; the legacy
        // masks at the draw's own cutoff (pushMaskBatches) with the half band; the material masks under the tree
        // shadow program, at the draw's own cutoff too but solid above it (the mask rule; their face alpha is 1,
        // a lower one sends the face to the alpha pool); blended faces at ALPHA_BLEND_CUTOFF; PBR masks at the
        // material's cutoff
        constexpr F32 SHADOW_BLEND_CUTOFF = 0.598f; // pipeline.cpp's ALPHA_BLEND_CUTOFF
        F32 shadow_cutoff = 0.f;
        U32 shadow_rule = RT_SHADOW_OPAQUE;
        switch (base_pass)
        {
        case LLRenderPass::PASS_ALPHA_MASK:
        case LLRenderPass::PASS_FULLBRIGHT_ALPHA_MASK:
            shadow_rule = RT_SHADOW_LEGACY_ALPHA;
            shadow_cutoff = info ? info->mAlphaMaskCutoff : passes.cutoff;
            break;
        case LLRenderPass::PASS_MATERIAL_ALPHA_MASK:
        case LLRenderPass::PASS_SPECMAP_MASK:
        case LLRenderPass::PASS_NORMMAP_MASK:
        case LLRenderPass::PASS_NORMSPEC_MASK:
            shadow_rule = RT_SHADOW_PBR_MASK;
            shadow_cutoff = info ? info->mAlphaMaskCutoff : passes.cutoff;
            break;
        case LLRenderPass::PASS_GLTF_PBR_ALPHA_MASK:
            shadow_rule = RT_SHADOW_PBR_MASK;
            shadow_cutoff = gltf ? gltf->mAlphaCutoff : passes.cutoff;
            break;
        case LLRenderPass::PASS_POST_BUMP:
            shadow_rule = RT_SHADOW_NONE; // not in the shadow pass's lists
            break;
        default:
            if (passes.blended)
            {
                shadow_rule = gltf ? U32(RT_SHADOW_PBR_BLEND) : U32(RT_SHADOW_LEGACY_ALPHA);
                shadow_cutoff = SHADOW_BLEND_CUTOFF;
            }
            break;
        }
        record.shadowRule = shadow_rule;
        record.legacy[0] = (!gltf && info && info->mFullbright) ? 1.f : 0.f; // emissive_brightness, as the pools set it
        record.legacy[1] = shadow_cutoff;
        record.legacy[2] = 0.f;
        record.legacy[3] = 0.f;
    }

    // ---- avatars --------------------------------------------------------------------------------------------

    /// Turns each posed vertex's normal by the bind shape matrix's inverse transpose and its weighted joint matrix,
    /// as the raster's vertex buffer and vertex shader do, into the posed volume.
    void skinNormals(LLRiggedVolume& pose, const LLVolume& source, const LLMeshSkinInfo* skin, LLVOAvatar* avatar)
    {
        LLMatrix4a joints[LL_MAX_JOINTS_PER_MESH_OBJECT];
        LLSkinningUtil::initSkinningMatrixPalette(joints, LLSkinningUtil::getMeshJointCount(skin), skin, avatar);
        // normals take the bind shape matrix's inverse transpose, as the raster's vertex buffers have them
        // (LLFace::getGeometryVolume); a bind shape that scales unevenly turns them otherwise
        glm::mat4 bind_normal_m = glm::make_mat4((F32*)skin->mBindShapeMatrix.getF32ptr());
        bind_normal_m = glm::transpose(glm::inverse(bind_normal_m));
        LLMatrix4a bind_shape;
        bind_shape.loadu(glm::value_ptr(bind_normal_m));
        const U32 max_joints = LLSkinningUtil::getMaxJointCount();
        const S32 count = llmin(pose.getNumVolumeFaces(), source.getNumVolumeFaces());
        for (S32 i = 0; i < count; ++i)
        {
            const LLVolumeFace& from = source.getVolumeFace(i);
            LLVolumeFace& to = pose.getVolumeFace(i);
            if (!from.mWeights || !from.mNormals || !to.mNormals || from.mNumVertices != to.mNumVertices)
            {
                continue;
            }
            for (S32 j = 0; j < to.mNumVertices; ++j)
            {
                LLMatrix4a skinned;
                FSSkinningUtil::getPerVertexSkinMatrixSSE(from.mWeights[j], joints, false, skinned, max_joints);
                LLVector4a shaped;
                LLVector4a turned;
                bind_shape.rotate(from.mNormals[j], shaped);
                skinned.rotate(shaped, turned);
                if (turned.dot3(turned).getF32() > 1.0e-12f)
                {
                    turned.normalize3fast();
                    to.mNormals[j] = turned;
                }
            }
        }
    }

    /// An avatar (or an animated object's control avatar) as it is met in the walk.
    struct AvatarGather
    {
        LLVOAvatar* avatar = nullptr;
        F32 distance = 0.f;
        U32 drawnFaces = 0;
        bool loading = false;
        bool rigged = false;
        std::vector<CapturedAvatarFace> faces;
        U64 poseBytes = 0;   // its rigged objects' posed copies
    };

    /// An avatar face's source for CapturedAvatarFace::source: its object and volume face.
    U64 faceSource(const LLUUID& object, S32 volume_face)
    {
        U64 a = 0;
        U64 b = 0;
        memcpy(&a, object.mData, sizeof(a));
        memcpy(&b, object.mData + sizeof(a), sizeof(b));
        return (a ^ (b * 0x9E3779B97F4A7C15ull)) + U64(U32(volume_face)) * 0xC2B2AE3D27D4EB4Full;
    }

    void copyTriangles(CapturedAvatarFace& out, const LLVolumeFace& source, bool planar, const LLVector3& scale)
    {
        out.indices.assign(source.mIndices, source.mIndices + source.mNumIndices);
        out.triangles.resize(size_t(source.mNumIndices / 3));
        LLVector4a s;
        s.set(scale.mV[0], scale.mV[1], scale.mV[2], 1.f);
        auto uv = [&](U16 index) -> LLVector2
        {
            if (planar && source.mNormals)
            {
                LLVector4a p;
                p.setMul(source.mPositions[index], s);
                return planarCoordinates(source.mNormals[index], p);
            }
            return source.mTexCoords[index];
        };
        for (size_t t = 0; t < out.triangles.size(); ++t)
        {
            RTTriangle& tri = out.triangles[t];
            const U16 i0 = source.mIndices[t * 3], i1 = source.mIndices[t * 3 + 1], i2 = source.mIndices[t * 3 + 2];
            const LLVector2 a = uv(i0), b = uv(i1), c = uv(i2);
            tri.uv0[0] = a.mV[0]; tri.uv0[1] = a.mV[1];
            tri.uv1[0] = b.mV[0]; tri.uv1[1] = b.mV[1];
            tri.uv2[0] = c.mV[0]; tri.uv2[1] = c.mV[1];
            tri.face = 0;
            tri.number = U32(t) & 0xFFFFFFu;
            if (size_t(std::max({ i0, i1, i2 })) < out.positions.size()) // posed already, in the scene's space
            {
                tri.number |= densityBits(out.positions[i0], out.positions[i1], out.positions[i2], a, b, c);
            }
        }
    }

    /// Whether the raster draws this avatar's attachments at all: not muted to a jelly doll, loaded, not dead.
    bool attachmentsDrawn(LLVOAvatar* avatar)
    {
        return avatar && !avatar->isDead() && avatar->mDrawable.notNull() && avatar->isFullyLoaded() &&
               !avatar->isVisuallyMuted() && gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_AVATAR);
    }

    /// Whether LLViewerJoint::render draws a joint mesh under this joint: the joint's own shape where it is valid and
    /// drawShape would draw it (visible, built, with triangles), then its children, each where the pixel area reaches
    /// its level of detail, stopping after the first with a level of its own.
    bool jointDraws(LLAvatarJoint* joint, F32 pixel_area, LLViewerJointMesh** drawn = nullptr)
    {
        if (joint->getValid())
        {
            LLViewerJointMesh* mesh = dynamic_cast<LLViewerJointMesh*>(joint);
            LLViewerJointMesh::LuminousMotionDraw draw;
            if (mesh && mesh->luminousMotionDraw(draw) && draw.count > 0)
            {
                if (drawn)
                {
                    *drawn = mesh;
                }
                return true;
            }
        }
        for (LLJoint* child : joint->mChildren)
        {
            LLAvatarJoint* child_joint = static_cast<LLAvatarJoint*>(child);
            const F32 lod = child_joint->getLOD();
            if (pixel_area >= lod || LLAvatarJoint::sDisableLOD)
            {
                if (jointDraws(child_joint, pixel_area, drawn))
                {
                    return true;
                }
                if (lod != DEFAULT_AVATAR_JOINT_LOD)
                {
                    break;
                }
            }
        }
        return false;
    }

    /// The highest alpha of a classic part's bake, 0 to 255, read once a texture from its own pixels (the fetched
    /// image kept on the CPU); -1 while they cannot be read: then the raw image is asked for.
    std::unordered_map<LLUUID, U8>& bakesMade()
    {
        static std::unordered_map<LLUUID, U8> made;
        return made;
    }

    // ---- texture alpha as the GPU holds it ------------------------------------------------------------------

    /// A texture's alpha range is cached by its id and its level-0 width on the GPU: a texture refined to a larger
    /// level is read again.
    struct AlphaKey
    {
        LLUUID id;
        U32 width = 0;
        bool operator==(const AlphaKey& other) const { return id == other.id && width == other.width; }
    };
    struct AlphaKeyHash
    {
        size_t operator()(const AlphaKey& key) const { return size_t(key.id.getCRC32()) * 0x9E3779B1u ^ key.width; }
    };
    struct AlphaRead
    {
        LL::RHI::RayTrace::AlphaRange range;
        F64 when = 0.0; // seconds
    };
    using AlphaCache = std::unordered_map<AlphaKey, AlphaRead, AlphaKeyHash>;
    AlphaCache& alphaCache()
    {
        static AlphaCache cache;
        return cache;
    }
    /// Each texture's last read by its id alone, whatever its width on the GPU then: what a frame (which reads no
    /// texture) keeps for a face whose texture changed its size on the GPU since the capture.
    std::unordered_map<LLUUID, AlphaRead>& alphaById()
    {
        static std::unordered_map<LLUUID, AlphaRead> last;
        return last;
    }
    /// The viewer's own composites change under one id: their reads are kept this long.
    constexpr F64 COMPOSITE_READ_SECONDS = 30.0;

    /// The RHI texture the GPU holds for a viewer texture now and its level-0 width; null when there is none.
    LL::RHI::Texture* gpuTexture(LLGLTexture* texture, U32& width)
    {
        LLImageGL* image = texture ? texture->getGLTexture() : nullptr;
        LL::RHI::Texture* rhi = image ? image->getRHITexture() : nullptr;
        width = rhi ? rhi->desc().width : 0;
        return rhi;
    }

    using AlphaWanted = std::vector<std::pair<AlphaKey, LL::RHI::Texture*>>;

    void wantAlpha(AlphaWanted& wanted, const AlphaKey& key, LL::RHI::Texture* texture)
    {
        for (const auto& entry : wanted)
        {
            if (entry.first == key)
            {
                return;
            }
        }
        wanted.emplace_back(key, texture);
    }

    /// Reads the alpha ranges of `wanted` in one Tracer::alphaRanges call into the cache; `read` counts the ranges
    /// the GPU gave. False when the tracer or its kernels are not ready, or the call failed.
    bool readAlphaRanges(const AlphaWanted& wanted, U32& read)
    {
        read = 0;
        if (wanted.empty())
        {
            return true;
        }
        LL::RHI::RayTrace::Tracer* tracer = Life::tracer();
        if (!tracer || tracer->kernelStatus() != LL::RHI::CompileStatus::Ready)
        {
            return false;
        }
        std::vector<LL::RHI::Texture*> textures;
        textures.reserve(wanted.size());
        for (const auto& entry : wanted)
        {
            textures.push_back(entry.second);
        }
        std::vector<LL::RHI::RayTrace::AlphaRange> out(wanted.size());
        std::string why;
        if (!tracer->alphaRanges(textures, out, why))
        {
            LL_WARNS("LuminousRT") << "Texture alpha read on the GPU failed for " << wanted.size() << " textures: " << why
                                   << LL_ENDL;
            return false;
        }
        const F64 now = LLTimer::getTotalSeconds();
        for (size_t i = 0; i < wanted.size(); ++i)
        {
            if (out[i].valid)
            {
                alphaCache()[wanted[i].first] = AlphaRead{ out[i], now };
                alphaById()[wanted[i].first.id] = AlphaRead{ out[i], now };
                ++read;
            }
        }
        return true;
    }

    /// The highest alpha (0-255) of a classic part's bake: this viewer's note first (not while
    /// LuminousRTTestBakeFetched forces the fetched route), else the GPU read cached for the texture's id and its
    /// width on the GPU now; 255 for the default image; -1 while it is not on the GPU or not read yet.
    S32 bakeMaxAlpha(LLGLTexture* texture, bool composite)
    {
        if (!texture)
        {
            return 255; // the default image
        }
        static LLCachedControl<bool> fetched_route(gSavedSettings, "LuminousRTTestBakeFetched", false);
        const LLUUID& id = texture->getID();
        if (!fetched_route)
        {
            const auto made = bakesMade().find(id);
            if (made != bakesMade().end())
            {
                return made->second;
            }
        }
        U32 width = 0;
        if (!gpuTexture(texture, width))
        {
            return -1;
        }
        const auto found = alphaCache().find(AlphaKey{ id, width });
        if (found == alphaCache().end() ||
            (composite && LLTimer::getTotalSeconds() - found->second.when > COMPOSITE_READ_SECONDS))
        {
            return -1;
        }
        return found->second.range.maxAlpha;
    }

    /// Each classic part renderSkinned and renderRigid draw of this avatar (a joint mesh under it drawn), with the
    /// texture it is drawn with and whether that is this viewer's own composite.
    template <typename Visit>
    void forEachDrawnPart(LLVOAvatar* avatar, const Visit& visit)
    {
        std::vector<LLViewerJoint*> parts;
        const F32 pixel_area = avatar->luminousMotionParts(parts);
        for (LLViewerJoint* part : parts)
        {
            LLViewerJointMesh* mesh = nullptr;
            if (!jointDraws(part, pixel_area, &mesh) || !mesh)
            {
                continue;
            }
            bool composite = false;
            LLGLTexture* texture = mesh->luminousDrawnTexture(composite);
            visit(part, texture, composite);
        }
    }

    /// Each avatar the capture may take within the reach round the camera: not an animated object's, not an
    /// impostor, its attachments drawn.
    template <typename Visit>
    void forEachBakeAvatar(const Visit& visit)
    {
        static LLCachedControl<F32> reach_setting(gSavedSettings, "LuminousRTReach", 128.f);
        const F32 reach = llclamp((F32)reach_setting, 1.f, llmax(gAgentCamera.mDrawDistance, 1.f));
        const LLVector3 eye = LLViewerCamera::getInstance()->getOrigin();
        for (LLCharacter* character : LLCharacter::sInstances)
        {
            LLVOAvatar* avatar = static_cast<LLVOAvatar*>(character);
            if (!avatar || avatar->isDead() || avatar->isControlAvatar() || avatar->isImpostor() || !attachmentsDrawn(avatar))
            {
                continue;
            }
            if (!(dist_vec(avatar->getPositionAgent(), eye) <= reach))
            {
                continue;
            }
            visit(avatar);
        }
    }

    enum class Body { Hidden, Shows, Unread };

    /// The classic body, hair, eyes or skirt the raster draws of this avatar: the parts
    /// renderSkinned and renderRigid pick, each kept where a joint mesh under it is drawn and its bake has a pixel
    /// at or above the avatar pass's alpha cutoff, so a part hidden by an alpha wearable (a bake of alpha 0) or by a
    /// worn mesh that takes its bake is not counted. Unread: a drawn part's bake cannot be read yet. Each drawn
    /// part with its bake and the bake's highest alpha goes to `which` when it is given. `by_default`, when given, is
    /// set where every part that shows is drawn with the default image (its bake not there yet).
    Body systemBody(LLVOAvatar* avatar, std::string* which = nullptr, bool* by_default = nullptr)
    {
        if (!avatar || avatar->isControlAvatar())
        {
            return Body::Hidden;
        }
        const F32 cutoff = LLDrawPoolAvatar::sMinimumAlpha;
        bool shows = false;
        bool unread = false;
        bool shows_baked = false;
        forEachDrawnPart(avatar, [&](LLViewerJoint* part, LLGLTexture* texture, bool composite)
        {
            const S32 most = bakeMaxAlpha(texture, composite);
            const bool part_shows = most >= 0 && F32(most) / 255.f >= cutoff;
            shows = shows || part_shows;
            shows_baked = shows_baked || (part_shows && texture);
            unread = unread || most < 0;
            if (which)
            {
                *which += llformat("%s%s (%s %s, highest alpha %s, cutoff %.2f: %s)", which->empty() ? "" : "; ",
                                   part->getName().c_str(), composite ? "composite" : "bake",
                                   texture ? texture->getID().asString().c_str() : "default",
                                   most < 0 ? "not read yet" : llformat("%d", most).c_str(), cutoff,
                                   most < 0 ? "unknown" : (part_shows ? "shown" : "hidden"));
            }
        });
        if (by_default)
        {
            *by_default = shows && !shows_baked;
        }
        return shows ? Body::Shows : (unread ? Body::Unread : Body::Hidden);
    }

    /// The classic parts of this avatar that show (as systemBody judges them), in a user's words, comma-separated:
    /// "system body", "system head", "system eyes", "system hair", "system skirt".
    std::string shownPartWords(LLVOAvatar* avatar)
    {
        static const char* const words[] = { "system body", "system head", "system eyes", "system hair", "system skirt" };
        const F32 cutoff = LLDrawPoolAvatar::sMinimumAlpha;
        U32 shown = 0;
        forEachDrawnPart(avatar, [&](LLViewerJoint* part, LLGLTexture* texture, bool composite)
        {
            const S32 most = bakeMaxAlpha(texture, composite);
            if (most < 0 || F32(most) / 255.f < cutoff)
            {
                return;
            }
            const std::string& name = part->getName();
            shown |= name == "headMesh" || name == "eyelashMesh" ? 2U
                   : name == "eyeBallLeftMesh" || name == "eyeBallRightMesh" ? 4U
                   : name == "hairMesh" ? 8U
                   : name == "skirtMesh" ? 16U
                                         : 1U; // upperBodyMesh, lowerBodyMesh
        });
        std::string out;
        for (U32 i = 0; i < 5; ++i)
        {
            if (shown & (1U << i))
            {
                out += (out.empty() ? "" : ", ") + std::string(words[i]);
            }
        }
        return out.empty() ? std::string(words[0]) : out;
    }

    /// An avatar's name as the viewer shows it: its display name when the name cache holds it, else its full name;
    /// empty when neither is known yet.
    std::string shownName(LLVOAvatar* avatar)
    {
        LLAvatarName name;
        if (LLAvatarNameCache::get(avatar->getID(), &name) && !name.getDisplayName().empty())
        {
            return name.getDisplayName();
        }
        return avatar->getFullname();
    }

    // ---- the classic body -----------------------------------------------------------------------------------

    /// A classic part's place in the avatar's drawing: renderSkinned's opaque parts (0-2), renderTransparent's (3-5)
    /// or renderRigid's eyes (6-7).
    bool classicPart(const std::string& name, U32& index)
    {
        static const char* const names[] = { "headMesh", "upperBodyMesh", "lowerBodyMesh", "skirtMesh", "eyelashMesh",
                                             "hairMesh", "eyeBallLeftMesh", "eyeBallRightMesh" };
        for (U32 i = 0; i < 8; ++i)
        {
            if (name == names[i])
            {
                index = i;
                return true;
            }
        }
        return false;
    }

    enum class Classic { Posed, Loading, Unposed };

    /// The classic parts the raster draws of this avatar and that show (their bake has a pixel at or above the avatar
    /// pass's cutoff), posed as drawn, in scene space: renderSkinned's parts masked at that cutoff and shaded deferred,
    /// renderTransparent's (skirt, eyelashes, hair) blended and shaded forward, the eyes as renderRigid places them,
    /// masked. Every skinned part is posed with its own mesh's matrices: LLViewerJoint::render draws each level of
    /// detail mesh as a first pass, so each uploads the palette its weights index. Loading: a part is drawn with the
    /// default image while its bake loads, or its bake is not read yet (a frame takes the bake's last read). Unposed:
    /// a drawn part cannot be posed. Only Posed adds faces.
    Classic poseClassic(LLVOAvatar* avatar, const LLVector3& origin, bool frame, std::vector<CapturedAvatarFace>& out)
    {
        const F32 cutoff = LLDrawPoolAvatar::sMinimumAlpha;
        std::vector<LLViewerJoint*> parts;
        const F32 pixel_area = avatar->luminousMotionParts(parts);
        std::vector<CapturedAvatarFace> faces;
        static F32 matrices[LLViewerJointMesh::LUMINOUS_JOINT_FLOATS];
        LLVector4a offset;
        offset.load3(origin.mV);
        for (LLViewerJoint* part : parts)
        {
            LLViewerJointMesh* mesh = nullptr;
            U32 index = 0;
            if (!jointDraws(part, pixel_area, &mesh) || !mesh || !classicPart(part->getName(), index))
            {
                continue;
            }
            bool composite = false;
            LLGLTexture* texture = mesh->luminousDrawnTexture(composite);
            if (!texture)
            {
                return Classic::Loading;
            }
            S32 most = bakeMaxAlpha(texture, composite);
            if (most < 0 && frame)
            {
                const auto last = alphaById().find(texture->getID());
                most = last != alphaById().end() ? S32(last->second.range.maxAlpha) : -1;
            }
            if (most < 0)
            {
                return Classic::Loading;
            }
            if (F32(most) / 255.f < cutoff)
            {
                continue; // hidden by an alpha wearable or a worn mesh that takes its bake
            }
            // the palette this mesh's own drawShape uploads (the rigid eyes read none)
            mesh->luminousJointMatrices(matrices);
            CapturedAvatarFace f;
            std::vector<LLVector2> uvs;
            LLColor4 colour;
            if (!mesh->luminousPose(matrices, f.positions, f.normals, uvs, f.indices, colour) ||
                !finite(f.positions.front().getF32ptr(), 3))
            {
                return Classic::Unposed;
            }
            for (LLVector4a& p : f.positions)
            {
                p.sub(offset);
                if (!p.isFinite3())
                {
                    return Classic::Unposed;
                }
            }
            for (LLVector4a& n : f.normals)
            {
                if (!n.isFinite3())
                {
                    n.set(0.f, 0.f, 1.f, 0.f);
                }
            }
            f.triangles.resize(f.indices.size() / 3);
            for (size_t t = 0; t < f.triangles.size(); ++t)
            {
                RTTriangle& tri = f.triangles[t];
                const U16 i0 = f.indices[t * 3], i1 = f.indices[t * 3 + 1], i2 = f.indices[t * 3 + 2];
                const LLVector2& a = uvs[i0];
                const LLVector2& b = uvs[i1];
                const LLVector2& c = uvs[i2];
                tri.uv0[0] = a.mV[0]; tri.uv0[1] = a.mV[1];
                tri.uv1[0] = b.mV[0]; tri.uv1[1] = b.mV[1];
                tri.uv2[0] = c.mV[0]; tri.uv2[1] = c.mV[1];
                tri.face = 0;
                tri.number = (U32(t) & 0xFFFFFFu) | densityBits(f.positions[i0], f.positions[i1], f.positions[i2], a, b, c);
            }
            const bool blended = index >= 3 && index < 6;
            RTFaceRecord& record = f.record;
            for (U32 role = 0; role < 4; ++role)
            {
                storeTransform(record, role, Affine());
            }
            for (int i = 0; i < 4; ++i)
            {
                record.baseColor[i] = colour.mV[i];
            }
            record.alphaMode = blended ? RT_ALPHA_BLEND : RT_ALPHA_MASK;
            record.alphaCutoff = blended ? 0.f : cutoff;
            record.flags = RT_FACE_RIGGED | (blended ? U32(RT_FACE_FORWARD) : 0U);
            record.shadeKind = blended ? RT_SHADE_FORWARD_LEGACY : RT_SHADE_DEFERRED_LEGACY;
            // the avatar shadow passes: nothing below the avatar cutoff, solid above it
            record.shadowRule = RT_SHADOW_LEGACY_ALPHA;
            record.legacy[1] = cutoff;
            record.seed = avatar->getID().getCRC32() ^ ((index + 1) * 0x9E3779B9u);
            f.kind = blended ? U32(RT_KIND_BLENDED) : U32(RT_KIND_SOLID);
            f.alpha = blended ? Alpha::Blended : Alpha::Masked;
            f.textures[RT_ROLE_BASE] = dynamic_cast<LLViewerTexture*>(texture);
            f.note = llformat("classic %s, %s %s", part->getName().c_str(), composite ? "composite" : "bake",
                              texture->getID().asString().c_str());
            f.source = faceSource(avatar->getID(), S32(0x10000 + index));
            faces.push_back(std::move(f));
        }
        for (CapturedAvatarFace& f : faces)
        {
            out.push_back(std::move(f));
        }
        return Classic::Posed;
    }

    // ---- opaque marking -------------------------------------------------------------------------------------

    /// Masked and blended faces whose base texture's lowest alpha (as the GPU holds it) times the face alpha is
    /// always drawn and always casts solid become opaque geometry, so no intersection function runs for them:
    /// masked faces at their cutoff and the shadow pass's, blended faces at 255. One Tracer::alphaRanges call for
    /// the textures not read yet (read_new false: none, the cache only); a texture without an RHI texture or a read keeps
    /// its face as it is.
    void markOpaque(ShapeLayout& layout, CaptureCounts& counts, bool quiet, bool read_new)
    {
        AlphaWanted wanted;
        std::unordered_map<AlphaKey, bool, AlphaKeyHash> asked;
        layout.forEachAlphaFace([&](Alpha&, const RTFaceRecord& record, LLViewerTexture* base)
        {
            U32 width = 0;
            if (!read_new)
            {
                return;
            }
            LL::RHI::Texture* rhi = record.shadowRule != RT_SHADOW_NONE ? gpuTexture(base, width) : nullptr;
            if (!rhi)
            {
                return;
            }
            const AlphaKey key{ base->getID(), width };
            if (!alphaCache().count(key) && asked.emplace(key, true).second)
            {
                wanted.emplace_back(key, rhi);
            }
        });
        U32 read = 0;
        const bool ready = readAlphaRanges(wanted, read);
        layout.forEachAlphaFace([&](Alpha& alpha, const RTFaceRecord& record, LLViewerTexture* base)
        {
            U32 width = 0;
            if (record.shadowRule == RT_SHADOW_NONE || !gpuTexture(base, width))
            {
                return;
            }
            const AlphaRead* found = nullptr;
            const auto exact = alphaCache().find(AlphaKey{ base->getID(), width });
            if (exact != alphaCache().end())
            {
                found = &exact->second;
            }
            else if (!read_new)
            {
                // a frame reads no texture: one whose size on the GPU changed keeps its last read, so its faces keep
                // the alpha they were captured with and their parts are not made again
                const auto last = alphaById().find(base->getID());
                found = last != alphaById().end() ? &last->second : nullptr;
            }
            if (!found || !found->range.valid)
            {
                ++counts.alphaUnread;
                return;
            }
            ++counts.alphaRead;
            const F32 lowest = F32(found->range.minAlpha) / 255.f;
            const F32 face_alpha = record.baseColor[3];
            const F32 a = lowest * face_alpha;
            bool opaque = false;
            if (alpha == Alpha::Masked)
            {
                opaque = a >= record.alphaCutoff;
                const F32 shadow_cutoff = record.legacy[1];
                switch (record.shadowRule)
                {
                case RT_SHADOW_LEGACY_ALPHA: opaque = opaque && lowest >= shadow_cutoff && a >= 0.88f; break;
                case RT_SHADOW_PBR_MASK:     opaque = opaque && a >= shadow_cutoff; break;
                case RT_SHADOW_PBR_BLEND:    opaque = opaque && a >= 0.88f; break;
                default: break;
                }
            }
            else
            {
                opaque = found->range.minAlpha == 255 && face_alpha >= 1.f;
            }
            if (opaque)
            {
                alpha = Alpha::Opaque;
                ++counts.markedOpaque;
            }
        });
        if (!ready && !wanted.empty() && !quiet)
        {
            LL_INFOS("LuminousRT") << "Capture: " << wanted.size() << " masked or blended textures not read on the GPU "
                                   << "(kernels not ready): their faces keep their alpha tests" << LL_ENDL;
        }
    }

    // ---- local lights ---------------------------------------------------------------------------------------

    /// The local lights a hit is lit by, scene space: the RTLight table, the grid's bytes, the projectors.
    struct Lights
    {
        std::vector<RTLight> lights;
        std::vector<std::byte> grid;
        std::vector<RTProjector> projectors;
        U32 forward = 0;
    };

    constexpr F32 LIGHT_FALLOFF_SCALE = 0.5f;      // pipeline.cpp's DEFERRED_LIGHT_FALLOFF
    constexpr F32 LIGHT_SIZE_PER_RADIUS = 1.5f;    // the deferred pass lights to 1.5 radii
    constexpr U32 FORWARD_LOCAL_LIGHTS = 6;        // setupHWLights: local lights in units 2-7
    constexpr F32 LIGHT_CELL_METRES = 4.f;         // a cell's side; it doubles until the grid fits
    constexpr U64 LIGHT_GRID_CELLS_MAX = 1ull << 18;

    /// calc_light_dist (pipeline.cpp): a light's distance for the nearby list. Without intensity it is at the
    /// limit, selected at 0, moving a quarter of its radius nearer.
    F32 nearbyDistance(LLVOVolume* light, const LLVector3& eye, F32 max_distance)
    {
        if (light->getLightIntensity() < .001f)
        {
            return max_distance;
        }
        if (light->isSelected())
        {
            return 0.f;
        }
        const F32 radius = light->getLightRadius();
        F32 distance = llmax(dist_vec(light->getRenderPosition(), eye) - radius, 0.f);
        if (light->mDrawable.notNull() && light->mDrawable->isState(LLDrawable::ACTIVE))
        {
            distance = llmax(distance - radius * 0.25f, 0.f);
        }
        return distance;
    }

    bool finiteMatrix(const glm::mat4& m)
    {
        const F32* values = glm::value_ptr(m);
        for (int i = 0; i < 16; ++i)
        {
            if (!std::isfinite(values[i]))
            {
                return false;
            }
        }
        return true;
    }

    void put3(rt_float4& out, const glm::vec3& v, F32 w)
    {
        out[0] = v.x;
        out[1] = v.y;
        out[2] = v.z;
        out[3] = w;
    }

    /// LLPipeline::setupSpotLight's frustum and values with scene space (agent space less the origin) for eye
    /// space. False when the prim's size or field of view gives no frustum.
    bool fillProjector(RTProjector& p, RTLight& light, LLDrawable* drawable, LLVOVolume* volume, const LLVector3& origin,
                       TextureList& list)
    {
        const LLVector3 params = volume->getSpotLightParams();
        const F32 fov = params.mV[0];
        const F32 focus = params.mV[1];
        const LLVector3 pos = drawable->getPositionAgent();
        const LLQuaternion quat = volume->getRenderRotation();
        const LLVector3 scale = volume->getScale();

        LLVector3 at_axis(0.f, 0.f, -scale.mV[VZ] * 0.5f); // the near clip plane
        at_axis *= quat;
        const LLVector3 np = pos + at_axis;
        at_axis.normVec();
        const F32 dist = (scale.mV[VY] * 0.5f) / tanf(fov * 0.5f); // the origin that gives the field of view
        const LLVector3 light_origin = np - at_axis * dist;
        LLMatrix4 light_mat(quat, LLVector4(light_origin - origin, 1.f));
        const glm::mat4 light_to_scene(glm::make_mat4((F32*)light_mat.mMatrix));

        const F32 s = volume->getLightRadius() * LIGHT_SIZE_PER_RADIUS;
        const F32 near_clip = dist;
        const F32 far_clip = s + dist - scale.mV[VZ];
        const F32 aspect = scale.mV[VX] / scale.mV[VY];
        if (!std::isfinite(near_clip) || !std::isfinite(aspect) || !(near_clip > 0.f) || !(aspect > 0.f) ||
            !(far_clip > near_clip))
        {
            return false;
        }
        const glm::mat4 trans(0.5f, 0.f, 0.f, 0.f,
                              0.f, 0.5f, 0.f, 0.f,
                              0.f, 0.f, 0.5f, 0.f,
                              0.5f, 0.5f, 0.5f, 1.f);
        const glm::vec3 p1(light_to_scene * glm::vec4(0.f, 0.f, -(near_clip + 0.01f), 1.f));
        const glm::vec3 p2(light_to_scene * glm::vec4(0.f, 0.f, -(near_clip + 1.f), 1.f));
        const glm::vec3 scene_origin(light_to_scene * glm::vec4(0.f, 0.f, 0.f, 1.f));
        const glm::vec3 n = glm::normalize(p2 - p1);
        const glm::mat4 scene_to_projector =
            trans * glm::perspective(fov, aspect, near_clip, far_clip) * glm::inverse(light_to_scene);
        if (!finiteMatrix(scene_to_projector) || !std::isfinite(n.x + n.y + n.z))
        {
            return false;
        }
        static_assert(sizeof(p.sceneToProjector) == sizeof(scene_to_projector), "four columns of four floats");
        memcpy(&p.sceneToProjector, glm::value_ptr(scene_to_projector), sizeof(p.sceneToProjector));
        put3(p.nearP, p1, near_clip);
        put3(p.normalRange, n, far_clip - near_clip);
        put3(p.originFocus, scene_origin, focus);
        put3(light.axis, n, 0.f);
        p.ambiance = params.mV[2];
        // the texture as the viewer holds it now, the white image's levels when it has none (as setupSpotLight)
        LLViewerTexture* image = volume->getLightTexture();
        LLViewerTexture* levels = image ? image : LLViewerFetchedTexture::sWhiteImagep.get();
        p.lod = levels && levels->getWidth() > 0 ? logf((F32)levels->getWidth()) / logf(2.f) : 0.f;
        p.texture = list.slot(image, Standin::White);
        return true;
    }

    /// The grid's bytes: RTLightGrid, then (first, count) a cell, then the cells' light indices. A light is listed
    /// in each cell its sphere touches, in the table's order.
    void lightGrid(Lights& out, CaptureCounts& counts)
    {
        RTLightGrid head{};
        head.origin[3] = LIGHT_CELL_METRES;
        head.lightCount = U32(out.lights.size());
        std::vector<U32> words(sizeof(RTLightGrid) / sizeof(U32), 0U);
        if (!out.lights.empty())
        {
            F32 lo[3] = { F32_MAX, F32_MAX, F32_MAX };
            F32 hi[3] = { -F32_MAX, -F32_MAX, -F32_MAX };
            for (const RTLight& light : out.lights)
            {
                for (int a = 0; a < 3; ++a)
                {
                    lo[a] = llmin(lo[a], light.centreSize[a] - light.centreSize[3]);
                    hi[a] = llmax(hi[a], light.centreSize[a] + light.centreSize[3]);
                }
            }
            F32 cell = LIGHT_CELL_METRES;
            U32 n[3] = { 1U, 1U, 1U };
            for (;;)
            {
                for (int a = 0; a < 3; ++a)
                {
                    n[a] = U32(llmax(ceilf((hi[a] - lo[a]) / cell), 1.f));
                }
                if (U64(n[0]) * U64(n[1]) * U64(n[2]) <= LIGHT_GRID_CELLS_MAX)
                {
                    break;
                }
                cell *= 2.f;
            }
            const U32 cells = n[0] * n[1] * n[2];
            auto each_cell = [&](const RTLight& light, const auto& visit)
            {
                const F32 size = light.centreSize[3];
                U32 first[3];
                U32 last[3];
                for (int a = 0; a < 3; ++a)
                {
                    first[a] = U32(llclamp(floorf((light.centreSize[a] - size - lo[a]) / cell), 0.f, F32(n[a] - 1U)));
                    last[a] = U32(llclamp(floorf((light.centreSize[a] + size - lo[a]) / cell), 0.f, F32(n[a] - 1U)));
                }
                for (U32 z = first[2]; z <= last[2]; ++z)
                {
                    for (U32 y = first[1]; y <= last[1]; ++y)
                    {
                        for (U32 x = first[0]; x <= last[0]; ++x)
                        {
                            const U32 at[3] = { x, y, z };
                            F32 distance2 = 0.f; // from the light's centre to the cell's nearest point
                            for (int a = 0; a < 3; ++a)
                            {
                                const F32 low = lo[a] + F32(at[a]) * cell;
                                const F32 d = llclamp(light.centreSize[a], low, low + cell) - light.centreSize[a];
                                distance2 += d * d;
                            }
                            if (distance2 <= size * size)
                            {
                                visit((z * n[1] + y) * n[0] + x);
                            }
                        }
                    }
                }
            };
            const size_t head_words = words.size();
            words.resize(head_words + size_t(cells) * 2U, 0U);
            for (const RTLight& light : out.lights)
            {
                each_cell(light, [&](U32 index) { ++words[head_words + size_t(index) * 2U + 1U]; });
            }
            U32 entries = 0;
            for (U32 index = 0; index < cells; ++index)
            {
                U32* cell_words = &words[head_words + size_t(index) * 2U];
                cell_words[0] = entries;
                entries += cell_words[1];
                cell_words[1] = 0;
            }
            const size_t lists = words.size();
            words.resize(lists + entries, 0U);
            for (U32 number = 0; number < U32(out.lights.size()); ++number)
            {
                each_cell(out.lights[number], [&](U32 index)
                {
                    U32* cell_words = &words[head_words + size_t(index) * 2U];
                    words[lists + cell_words[0] + cell_words[1]] = number;
                    ++cell_words[1];
                });
            }
            for (int a = 0; a < 3; ++a)
            {
                head.origin[a] = lo[a];
                head.dims[a] = n[a];
            }
            head.origin[3] = cell;
            counts.lightCells = cells;
            counts.lightEntries = entries;
        }
        memcpy(words.data(), &head, sizeof(head));
        out.grid.resize(words.size() * sizeof(U32));
        memcpy(out.grid.data(), words.data(), out.grid.size());
    }

    /// The lights LLPipeline::calcNearbyLights keeps (every light that is no HUD attachment, no attachment while
    /// attached lights are off, on no avatar too complex, muted or too slow, nearer than the far clip), by its
    /// distance from the camera and not by the frustum, cut at RenderLocalLightCount; each as the deferred loop
    /// sends it (size 1.5 radii, linear colour, falloff x 0.5; none at most a millimetre or next to black), the
    /// projectors with setupSpotLight's values; the first ones as setupHWLights takes them marked forward.
    void gatherLights(Lights& out, const LLVector3& origin, TextureList& list, CaptureCounts& counts)
    {
        static LLCachedControl<S32> local_light_count(gSavedSettings, "RenderLocalLightCount", 256);
        struct Near
        {
            F32 distance;
            LLDrawable* drawable;
            LLVOVolume* volume;
        };
        std::vector<Near> nearby;
        if (local_light_count >= 1)
        {
            const LLVector3 eye = LLViewerCamera::getInstance()->getOrigin();
            const F32 max_distance = LLPipeline::RenderFarClip;
            for (S32 i = 0; i < gObjectList.getNumObjects(); ++i)
            {
                LLViewerObject* object = gObjectList.getObject(i);
                if (!object || object->isDead() || object->getPCode() != LL_PCODE_VOLUME)
                {
                    continue;
                }
                LLDrawable* drawable = object->mDrawable;
                if (!drawable || drawable->isDead() || !drawable->isState(LLDrawable::LIGHT))
                {
                    continue;
                }
                LLVOVolume* light = drawable->getVOVolume();
                if (!light || light->isHUDAttachment() || (!LLPipeline::sRenderAttachedLights && light->isAttachment()))
                {
                    continue;
                }
                LLVOAvatar* avatar = light->getAvatar();
                if (avatar && (avatar->isTooComplex() || avatar->isInMuteList() || avatar->isTooSlow()))
                {
                    continue;
                }
                const F32 distance = nearbyDistance(light, eye, max_distance);
                if (distance < max_distance)
                {
                    nearby.push_back({ distance, drawable, light });
                }
            }
            std::sort(nearby.begin(), nearby.end(), [](const Near& a, const Near& b)
                      { return a.distance != b.distance ? a.distance < b.distance : a.drawable < b.drawable; });
            if (nearby.size() > size_t(S32(local_light_count)))
            {
                nearby.resize(size_t(S32(local_light_count)));
            }
        }
        for (const Near& near : nearby)
        {
            LLVOVolume* volume = near.volume;
            const F32 size = volume->getLightRadius() * LIGHT_SIZE_PER_RADIUS;
            const LLColor3 colour = volume->getLightLinearColor(); // the light scale is 1 outside cube snapshots
            const LLVector3 centre = near.drawable->getPositionAgent() - origin;
            if (!(size > 0.001f) || !(colour.magVecSquared() >= 0.001f) || !std::isfinite(size) || !centre.isFinite() ||
                !std::isfinite(colour.mV[0] + colour.mV[1] + colour.mV[2]))
            {
                ++counts.lightsLeftOut;
                continue;
            }
            RTLight light{};
            put3(light.centreSize, glm::vec3(centre.mV[VX], centre.mV[VY], centre.mV[VZ]), size);
            put3(light.colourFalloff, glm::vec3(colour.mV[0], colour.mV[1], colour.mV[2]),
                 volume->getLightFalloff(LIGHT_FALLOFF_SCALE));
            light.projector = RT_NO_PROJECTOR;
            light.shadowSlot = RT_NO_SHADOW_SLOT;
            light.shadowFade = 0.f;
            if (volume->isLightSpotlight())
            {
                RTProjector projector{};
                if (!fillProjector(projector, light, near.drawable, volume, origin, list))
                {
                    ++counts.lightsLeftOut;
                    continue;
                }
                light.projector = U32(out.projectors.size());
                out.projectors.push_back(projector);
                // one of the two projectors the raster draws shadows for, with its fade
                for (U32 slot = 0; LLPipeline::RenderShadowDetail > 1 && slot < 2; ++slot)
                {
                    if (gPipeline.mShadowSpotLight[slot].notNull() && gPipeline.mShadowSpotLight[slot].get() == near.drawable)
                    {
                        light.shadowSlot = slot;
                        light.shadowFade = llclamp(gPipeline.mSpotLightFade[slot], 0.f, 1.f);
                        break;
                    }
                }
            }
            if (out.forward < FORWARD_LOCAL_LIGHTS)
            {
                light.flags |= RT_LIGHT_FORWARD;
                ++out.forward;
            }
            out.lights.push_back(light);
        }
        lightGrid(out, counts);
        counts.lights = U32(out.lights.size());
        counts.projectors = U32(out.projectors.size());
        counts.forwardLights = out.forward;
    }


    // ---- terrain (the patches' own triangles at their strides, edge strips included) --------------------------

    void addPatchTriangles(std::vector<U32>& indices, U32 origin, U32 row, U32 size, U32 stride, U32 north, U32 east)
    {
        const auto at = [origin, row](U32 x, U32 y) { return origin + x + y * row; };
        const auto triangle = [&indices](U32 a, U32 b, U32 c)
        {
            indices.push_back(a);
            indices.push_back(b);
            indices.push_back(c);
        };
        const U32 length = size / stride;
        const U32 last = size - stride; // the patch's own last row and column
        for (U32 j = 0; j + 1 < length; ++j)
        {
            for (U32 i = 0; i + 1 < length; ++i)
            {
                const U32 x = i * stride;
                const U32 y = j * stride;
                triangle(at(x, y), at(x + stride, y + stride), at(x, y + stride));
                triangle(at(x, y), at(x + stride, y), at(x + stride, y + stride));
            }
        }
        if (north == stride)
        {
            for (U32 i = 0; i < length; ++i)
            {
                const U32 x = i * stride;
                triangle(at(x, last), at(x + stride, size), at(x, size));
                if (i + 1 != length)
                {
                    triangle(at(x, last), at(x + stride, last), at(x + stride, size));
                }
            }
        }
        else if (north > stride)
        {
            for (U32 i = 0; i + 1 < length; ++i)
            {
                const U32 x = i * stride;
                if (i % 2 == 0)
                {
                    triangle(at(x, last), at(x + stride, last), at(x, size));
                    triangle(at(x + stride, last), at(x + 2 * stride, size), at(x, size));
                }
                else
                {
                    triangle(at(x, last), at(x + stride, last), at(x + stride, size));
                }
            }
        }
        else
        {
            const U32 count = size / north;
            for (U32 i = 0; i < count; ++i)
            {
                const U32 x = i * north;
                if (i % 2 == 0)
                {
                    triangle(at(x, size), at(x, last), at(x + north, size));
                }
                else if (i + 2 < count)
                {
                    triangle(at(x, size), at(x - north, last), at(x + north, last));
                    triangle(at(x, size), at(x + north, last), at(x + north, size));
                }
                else
                {
                    triangle(at(x, size), at(x - north, last), at(x + north, size));
                }
            }
        }
        if (east == stride)
        {
            for (U32 i = 0; i < length; ++i)
            {
                const U32 y = i * stride;
                triangle(at(last, y), at(size, y), at(size, y + stride));
                if (i + 1 != length)
                {
                    triangle(at(last, y), at(size, y + stride), at(last, y + stride));
                }
            }
        }
        else if (east > stride)
        {
            for (U32 i = 0; i + 1 < length; ++i)
            {
                const U32 y = i * stride;
                if (i % 2 == 0)
                {
                    triangle(at(last, y), at(size, y), at(last, y + stride));
                    triangle(at(last, y + stride), at(size, y), at(size, y + 2 * stride));
                }
                else
                {
                    triangle(at(last, y), at(size, y + stride), at(last, y + stride));
                }
            }
        }
        else
        {
            const U32 count = size / east;
            for (U32 i = 0; i < count; ++i)
            {
                const U32 y = i * east;
                if (i % 2 == 0)
                {
                    triangle(at(size, y), at(size, y + east), at(last, y));
                }
                else if (i + 2 < count)
                {
                    triangle(at(size, y), at(last, y + east), at(last, y - east));
                    triangle(at(size, y), at(size, y + east), at(last, y + east));
                }
                else
                {
                    triangle(at(size, y), at(size, y + east), at(last, y - east));
                }
            }
        }
    }

    U32 patchStride(const LLSurfacePatch* patch, U32 size, U32 fallback)
    {
        const U32 stride = patch ? patch->getRenderStride() : 0;
        return (stride >= 1 && stride <= size && (stride & (stride - 1)) == 0) ? stride : fallback;
    }

    /// A region's ground that blocks rays and gives no answer.
    RTFaceRecord terrainBlocker()
    {
        RTFaceRecord record{};
        record.flags = RT_FACE_NO_ANSWER;
        record.alphaMode = RT_ALPHA_OPAQUE;
        record.shadeKind = RT_SHADE_NONE;
        record.shadowRule = RT_SHADOW_OPAQUE; // the ground casts in the raster's shadow pass
        for (U32 role = 0; role < 4; ++role)
        {
            storeTransform(record, role, Affine());
        }
        record.baseColor[0] = record.baseColor[1] = record.baseColor[2] = record.baseColor[3] = 1.f;
        record.texBase = record.texORM = record.texEmissive = RT_STANDIN_WHITE;
        record.texNormal = RT_STANDIN_FLAT_NORMAL;
        record.texExtra = RT_STANDIN_WHITE;
        return record;
    }

    /// A region's ground as LLDrawPoolTerrain::renderFullShaderTextures draws it: the four detail textures at the
    /// detail scale and the agent region's offset, mixed by the alpha ramp at the composition value and noise
    /// (terrainV, terrainF); legacy shading without specular, environment or emissive.
    void texturedTerrain(CapturedTerrain& ground, LLVLComposition* composition, const LLVector3& origin,
                         const LLVector3& corner)
    {
        RTFaceRecord& record = ground.record;
        record = terrainBlocker();
        record.flags = RT_FACE_TERRAIN;
        record.shadeKind = RT_SHADE_DEFERRED_LEGACY;
        const F32 scale = LLDrawPoolTerrain::sDetailScale;
        LLViewerRegion* agent_region = gAgent.getRegion();
        const LLVector3d global = agent_region ? agent_region->getOriginGlobal() : LLVector3d();
        const F32 offset_x = scale > 0.f ? (F32)fmod(global.mdV[VX], 1.0 / (F64)scale) * scale : 0.f;
        const F32 offset_y = scale > 0.f ? (F32)fmod(global.mdV[VY], 1.0 / (F64)scale) * scale : 0.f;
        Affine detail;
        detail.a[0][0] = scale;
        detail.a[0][1] = 0.f;
        detail.a[0][2] = scale * (origin.mV[VX] - corner.mV[VX]) + offset_x;
        detail.a[1][0] = 0.f;
        detail.a[1][1] = scale;
        detail.a[1][2] = scale * (origin.mV[VY] - corner.mV[VY]) + offset_y;
        storeTransform(record, RT_ROLE_BASE, detail);
        for (U32 i = 0; i < 4; ++i)
        {
            // the composition's detail texture is the texture list's one of its id
            const LLUUID id = composition->getDetailAssetID(S32(i));
            ground.textures[i] = !LLPipeline::sRenderTextures ? LLViewerFetchedTexture::sDefaultDiffuseImagep.get()
                               : id.notNull() ? LLViewerTextureManager::findFetchedTexture(id, TEX_LIST_STANDARD)
                                              : nullptr;
        }
        ground.textures[4] = LLViewerTextureManager::getFetchedTexture(IMG_ALPHA_GRAD_2D);
    }

    /// The render materials of a set of terrain materials (a region's composition or the local override), as
    /// LLDrawPoolTerrain::renderFullShaderPBR binds them. The member is protected; it is read through a pointer to
    /// member named by this derived class.
    struct TerrainMaterialsReader : LLTerrainMaterials
    {
        static const LLFetchedGLTFMaterial* material(LLTerrainMaterials& materials, S32 asset)
        {
            return (materials.*(&TerrainMaterialsReader::mDetailRenderMaterials))[asset].get();
        }
    };

    /// One terrain material as renderFullShaderPBR binds it and pbrterrainF.glsl reads it at one planar sample:
    /// the base colour's texture transform for all four textures, its scale times sPBRDetailScale, applied to the
    /// region's own x, y with v turned round it (terrain_texture_transform), here from scene x, y; the factors; the
    /// textures and factors the drawn detail level reads (sPBRDetailMode). A missing material is the default one with
    /// stand-in textures, as the raster binds it. Texture slots are filled by the layout.
    RTFaceRecord pbrTerrainMaterial(const LLFetchedGLTFMaterial* fetched, const LLVector3& origin, const LLVector3& corner,
                                    LLViewerTexture* textures[4])
    {
        const LLGLTFMaterial* material = fetched ? static_cast<const LLGLTFMaterial*>(fetched) : &LLGLTFMaterial::sDefault;
        const S32 detail = LLDrawPoolTerrain::sPBRDetailMode;
        RTFaceRecord record{};
        record.flags = RT_FACE_PBR;
        record.alphaMode = RT_ALPHA_OPAQUE;
        record.shadeKind = RT_SHADE_DEFERRED_PBR;
        record.shadowRule = RT_SHADOW_OPAQUE;
        LLGLTFMaterial::TextureTransform transform;
        if (fetched)
        {
            transform = fetched->mTextureTransform[LLGLTFMaterial::GLTF_TEXTURE_INFO_BASE_COLOR];
        }
        // u = cos sx x - sin sy y + offset u, v = sin sx x + cos sy y - offset v, x and y from the region's corner
        const F32 sx = transform.mScale.mV[VX] * LLDrawPoolTerrain::sPBRDetailScale;
        const F32 sy = transform.mScale.mV[VY] * LLDrawPoolTerrain::sPBRDetailScale;
        const F32 c = cosf(transform.mRotation);
        const F32 s = sinf(transform.mRotation);
        const F32 dx = origin.mV[VX] - corner.mV[VX];
        const F32 dy = origin.mV[VY] - corner.mV[VY];
        Affine uv;
        uv.a[0][0] = c * sx;
        uv.a[0][1] = -s * sy;
        uv.a[0][2] = c * sx * dx - s * sy * dy + transform.mOffset.mV[VX];
        uv.a[1][0] = s * sx;
        uv.a[1][1] = c * sy;
        uv.a[1][2] = s * sx * dx + c * sy * dy - transform.mOffset.mV[VY];
        for (U32 role = 0; role < 4; ++role)
        {
            storeTransform(record, role, uv);
        }
        for (int i = 0; i < 4; ++i)
        {
            record.baseColor[i] = material->mBaseColor.mV[i];
        }
        const bool reads_emissive = detail >= TERRAIN_PBR_DETAIL_EMISSIVE;
        const bool reads_orm = detail >= TERRAIN_PBR_DETAIL_METALLIC_ROUGHNESS;
        for (int i = 0; i < 3; ++i)
        {
            record.emissive[i] = reads_emissive ? material->mEmissiveColor.mV[i] : 0.f;
        }
        // below the metallic-roughness detail the ground is matte: roughness 1, metal 0
        record.roughness = reads_orm ? material->mRoughnessFactor : 1.f;
        record.metallic = reads_orm ? material->mMetallicFactor : 0.f;
        // the raster's minimum alpha: a masked material's cutoff over its base colour's alpha, else none
        F32 minimum = 0.f;
        if (material->mAlphaMode == LLGLTFMaterial::ALPHA_MODE_MASK)
        {
            minimum = material->mAlphaCutoff / material->mBaseColor.mV[VW];
            minimum = std::isfinite(minimum) ? minimum : 1.0e30f;
        }
        record.alphaCutoff = minimum;
        record.texBase = record.texORM = record.texEmissive = RT_STANDIN_WHITE;
        record.texNormal = RT_STANDIN_FLAT_NORMAL;
        record.texExtra = RT_STANDIN_WHITE;
        textures[RT_ROLE_BASE] = fetched ? fetched->mBaseColorTexture.get() : nullptr;
        textures[RT_ROLE_NORMAL] = fetched && detail >= TERRAIN_PBR_DETAIL_NORMAL ? fetched->mNormalTexture.get() : nullptr;
        textures[RT_ROLE_ORM] = fetched && reads_orm ? fetched->mMetallicRoughnessTexture.get() : nullptr;
        textures[RT_ROLE_EMISSIVE] = fetched && reads_emissive ? fetched->mEmissiveTexture.get() : nullptr;
        return record;
    }

    /// A region's ground as renderFullShaderPBR draws it with the height-and-noise mix: face 0 marks the ground
    /// (RT_FACE_TERRAIN_PBR, the alpha ramp in texExtra; legacy.z 1 where the drawn detail reads the normal maps,
    /// legacy.w 1 where it reads their occlusion), the four materials follow as faces 1-4.
    void pbrTerrain(CapturedTerrain& ground, LLTerrainMaterials& materials, const LLVector3& origin, const LLVector3& corner)
    {
        RTFaceRecord& record = ground.record;
        record = terrainBlocker();
        record.flags = RT_FACE_TERRAIN | RT_FACE_TERRAIN_PBR;
        record.shadeKind = RT_SHADE_DEFERRED_PBR;
        const S32 detail = LLDrawPoolTerrain::sPBRDetailMode;
        record.legacy[2] = detail >= TERRAIN_PBR_DETAIL_NORMAL ? 1.f : 0.f;
        record.legacy[3] = detail >= TERRAIN_PBR_DETAIL_OCCLUSION ? 1.f : 0.f;
        ground.pbr = true;
        for (S32 i = 0; i < 4; ++i)
        {
            ground.materials[size_t(i)] = pbrTerrainMaterial(TerrainMaterialsReader::material(materials, i), origin, corner,
                                                             ground.materialTextures[size_t(i)].data());
            ground.textures[i] = nullptr;
        }
        ground.textures[4] = LLViewerTextureManager::getFetchedTexture(IMG_ALPHA_GRAD_2D);
    }

    /// Each region's ground within `reach` of the origin, shaded as the raster draws it unless `shade` is false:
    /// with its detail textures, or with terrain materials mixed by height and noise (the local override's for every
    /// region when it is ready, as renderFullShader takes it). Terrain materials mixed by a paint map, terrain
    /// materials under LuminousRTLeaveOut 128, and every region when `shade` is false block and give no answer;
    /// the counts say which.
    void captureTerrain(SceneLayout& layout, const LLVector3& origin, F32 reach, bool shade, CaptureCounts& counts)
    {
        if (!gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_TERRAIN))
        {
            return;
        }
        // the raster's own choice of textures or materials (renderFullShader)
        const bool local_materials = shade && gLocalTerrainMaterials.makeMaterialsReady(true, false);
        for (LLViewerRegion* region : LLWorld::getInstance()->getRegionList())
        {
            if (!region)
            {
                continue;
            }
            const LLVector3 corner = region->getOriginAgent();
            const F32 width = region->getWidth();
            const F32 dx = llmax(0.f, llmax(corner.mV[VX] - origin.mV[VX], origin.mV[VX] - (corner.mV[VX] + width)));
            const F32 dy = llmax(0.f, llmax(corner.mV[VY] - origin.mV[VY], origin.mV[VY] - (corner.mV[VY] + width)));
            if (sqrtf(dx * dx + dy * dy) > reach)
            {
                continue;
            }
            LLSurface& land = region->getLand();
            const S32 edge = land.getGridsPerEdge();
            const F32 step = land.getMetersPerGrid();
            if (edge < 2 || !(step > 0.f))
            {
                continue;
            }
            const U32 n = U32(edge);
            CapturedTerrain ground;
            ground.positions.resize(size_t(n) * n);
            for (U32 y = 0; y < n; ++y)
            {
                for (U32 x = 0; x < n; ++x)
                {
                    ground.positions[size_t(y) * n + x].set(corner.mV[VX] + F32(x) * step - origin.mV[VX],
                                                             corner.mV[VY] + F32(y) * step - origin.mV[VY],
                                                             land.getZ(S32(x), S32(y)) - origin.mV[VZ], 0.f);
                }
            }
            const U32 size = U32(llmax(land.getGridsPerPatchEdge(), 0));
            const U32 patches = U32(llmax(land.getPatchesPerEdge(), 0));
            const bool patched = size >= 1 && (size & (size - 1)) == 0 && patches >= 1 && patches * size + 1 == n;
            if (patched)
            {
                for (U32 py = 0; py < patches; ++py)
                {
                    for (U32 px = 0; px < patches; ++px)
                    {
                        const LLSurfacePatch* patch = land.getPatch(S32(px), S32(py));
                        const U32 stride = patchStride(patch, size, 1);
                        const U32 north = patch ? patchStride(patch->getNeighborPatch(NORTH), size, stride) : stride;
                        const U32 east = patch ? patchStride(patch->getNeighborPatch(EAST), size, stride) : stride;
                        addPatchTriangles(ground.indices, px * size + py * size * n, n, size, stride, north, east);
                    }
                }
            }
            else
            {
                addPatchTriangles(ground.indices, 0, n, n - 1, 1, 1, 1);
            }
            if (ground.indices.empty())
            {
                continue;
            }
            ground.triangles.resize(ground.indices.size() / 3);
            for (size_t t = 0; t < ground.triangles.size(); ++t)
            {
                ground.triangles[t] = RTTriangle{};
                ground.triangles[t].number = U32(t) & 0xFFFFFFu;
            }
            LLVLComposition* composition = region->getComposition();
            // the raster's choice (renderFullShader): the detail textures, else the materials of the local override
            // or the region, mixed by height and noise or by a paint map
            const bool textured = shade && composition && patched && !local_materials &&
                                  composition->getMaterialType() == LLTerrainMaterials::Type::TEXTURE;
            LLTerrainMaterials* materials = local_materials ? static_cast<LLTerrainMaterials*>(&gLocalTerrainMaterials)
                                                            : static_cast<LLTerrainMaterials*>(composition);
            const bool pbr = shade && composition && patched && !textured && materials;
            const bool pbr_left_out = pbr && (leaveOut() & RT_LEAVE_TERRAIN_PBR) != 0;
            const bool paint_map = pbr && materials->getPaintType() != TERRAIN_PAINT_TYPE_HEIGHTMAP_WITH_NOISE;
            const bool pbr_shaded = pbr && !pbr_left_out && !paint_map;
            if (textured || pbr_shaded)
            {
                // per grid point as LLSurfacePatch::eval: the patch's normal, the composition value and the noise
                ground.normals.resize(ground.positions.size());
                std::vector<LLVector2> mix(ground.positions.size());
                const F32 xy_scale_inv = (1.f / (4.9215f * 7.f)) * 0.2222222222f;
                for (U32 y = 0; y < n; ++y)
                {
                    const U32 py = llmin(y / size, patches - 1);
                    for (U32 x = 0; x < n; ++x)
                    {
                        const U32 px = llmin(x / size, patches - 1);
                        const LLSurfacePatch* patch = land.getPatch(S32(px), S32(py));
                        const U32 lx = x - px * size;
                        const U32 ly = y - py * size;
                        const size_t v = size_t(y) * n + x;
                        LLVector3 normal(0.f, 0.f, 1.f);
                        LLVector3d patch_global = region->getOriginGlobal();
                        patch_global.mdV[VX] += F64(px * size) * step;
                        patch_global.mdV[VY] += F64(py * size) * step;
                        if (patch)
                        {
                            normal = patch->getNormal(lx, ly);
                            patch_global = patch->getOriginGlobal();
                        }
                        ground.normals[v].load3(normal.mV);
                        ground.normals[v].normalize3fast();
                        if (!ground.normals[v].isFinite3())
                        {
                            ground.normals[v].set(0.f, 0.f, 1.f, 0.f);
                        }
                        mix[v].mV[0] = region->getCompositionXY(llfloor(F32(px * size) * step) + S32(lx),
                                                                llfloor(F32(py * size) * step) + S32(ly));
                        F32 vec[3] = { (F32)fmod((F32)(patch_global.mdV[VX] + lx) * xy_scale_inv, 256.f),
                                       (F32)fmod((F32)(patch_global.mdV[VY] + ly) * xy_scale_inv, 256.f), 0.f };
                        mix[v].mV[1] = llclamp(noise2(vec) * 0.75f + 0.5f, 0.f, 1.f);
                    }
                }
                const F32 scale = LLDrawPoolTerrain::sDetailScale;
                const F32 q = (log2f(llmax(scale, 1.0e-6f)) + 16.f) * 8.f;
                const U32 density = std::isfinite(q) ? U32(llclamp(ll_round(q), 1, 255)) << 24 : 0U;
                for (size_t t = 0; t < ground.triangles.size(); ++t)
                {
                    RTTriangle& tri = ground.triangles[t];
                    const LLVector2& a = mix[ground.indices[t * 3]];
                    const LLVector2& b = mix[ground.indices[t * 3 + 1]];
                    const LLVector2& c = mix[ground.indices[t * 3 + 2]];
                    tri.uv0[0] = a.mV[0]; tri.uv0[1] = a.mV[1];
                    tri.uv1[0] = b.mV[0]; tri.uv1[1] = b.mV[1];
                    tri.uv2[0] = c.mV[0]; tri.uv2[1] = c.mV[1];
                    tri.number |= density;
                }
                if (textured)
                {
                    texturedTerrain(ground, composition, origin, corner);
                }
                else
                {
                    pbrTerrain(ground, *materials, origin, corner);
                    ++counts.terrainPbr;
                }
                ++counts.terrainShaded;
            }
            else
            {
                ground.record = terrainBlocker();
                counts.terrainLeftOut += shade ? 0 : 1;
                counts.terrainPbrLeftOut += pbr_left_out ? 1 : 0;
                counts.terrainPaintMap += pbr && !pbr_left_out && paint_map ? 1 : 0;
            }
            layout.addTerrain(ground);
            ++counts.terrainRegions;
        }
    }
}

// ---- Capture ------------------------------------------------------------------------------------------------

namespace
{
    /// An instance as the scene holds it now: where its face records start, how many, and its transform.
    struct Placed
    {
        U32 firstFace = 0;
        U32 faceCount = 0;
        F32 columns[12] = {};
    };

    /// A rigged object's posed copy, kept from frame to frame; walk: the last walk that posed it.
    struct KeptPose
    {
        LLPointer<LLRiggedVolume> pose;
        U32 walk = 0;
    };
}

struct Capture::Store
{
    LLVector3 origin;
    CaptureLimits limits;                       // the capture's, for the frames' walks
    CaptureCounts counts;
    SceneDesc desc;
    std::unique_ptr<ShapeLayout> layout;
    std::vector<LLPointer<LLVolume>> volumes;   // what the structures point into, until freeGeometry
    struct Traced                               // a rigid object as traced, for the check after the render
    {
        LLPointer<LLViewerObject> object;
        const LLVolume* volume = nullptr;       // compared by address only
        S32 lod = 0;
        S32 vertices = 0;                       // its volume faces' vertices then
        F32 columns[12] = {};                   // object to agent then
    };
    std::vector<Traced> traced;                 // as the capture or the last frame traced them
    std::vector<Instance> instances;            // the frames' copies, kept after freeGeometry
    std::vector<std::byte> records;
    TextureList textures;                       // every layout's slots: a texture keeps its slot for the render
    U32 avatars = 0;
    Lights lights;                              // the local lights' table, grid and projectors
    std::vector<InstanceInfo> infos;            // per instance, for the log
    std::vector<InstanceKey> keys;              // per instance: its object (or avatar) and kind
    std::unordered_set<LLUUID> checkLeftOut;    // objects and avatars the depth check left out of the rays' scene
    U32 checkLeftOutAvatars = 0;                // of them, the avatars
    bool checkLeftOutSelf = false;              // the own avatar among them
    U32 phantom = U32(-1);                      // the depth check's test box, when asked for
    U32 selfOwner = 0;                          // the own avatar's owner number, 0 when not captured
    F32 mutationCentre[3] = { 0.f, 0.f, 0.f };  // the scaled instance's centre in its own space

    // Kept from the capture to the render's end: the signatures and the posing state
    MeshTable table;                            // the scene's meshes by index, what each was made from
    std::unordered_map<LLUUID, KeptPose> poses; // rigged objects' posed copies, by object
    U32 walks = 0;
    std::vector<RTFaceRecord> faces;            // the face table the scene holds now
    std::map<InstanceKey, Placed> placed;       // the instances the scene holds now, by object or avatar and kind
    std::unordered_map<LLUUID, bool> lastAvatars; // the avatars placed whole in the last capture or frame
    std::vector<AvatarCost> avatarCosts;        // the capture's, nearest first
    std::vector<LeftOutAvatar> leftOut;         // the last walk's, nearest first
    std::unordered_map<LLUUID, bool> limitedAtCapture; // the avatars the capture left out by the avatar limit
    std::unordered_map<LLUUID, U64> poseBytes;  // during the capture: a whole avatar's posed copies' bytes

    // A traced frame's own, until the next frameUpdate or freeGeometry
    std::unique_ptr<ShapeLayout> frame;
    std::vector<LLPointer<LLVolume>> frameVolumes;
    CaptureCounts frameCounts;
};

namespace
{
    /// Map nodes by their entry and links; an unordered map's buckets besides.
    template <typename M>
    U64 nodeBytes(const M& m)
    {
        if constexpr (requires { m.bucket_count(); })
        {
            return U64(m.size()) * (sizeof(typename M::value_type) + 2 * sizeof(void*)) + U64(m.bucket_count()) * sizeof(void*);
        }
        else
        {
            return U64(m.size()) * (sizeof(typename M::value_type) + 4 * sizeof(void*));
        }
    }

    /// A posed copy's arrays, by their allocated counts.
    U64 volumeBytes(const LLVolume& volume)
    {
        U64 bytes = 0;
        for (S32 i = 0; i < volume.getNumVolumeFaces(); ++i)
        {
            const LLVolumeFace& f = volume.getVolumeFace(i);
            const U64 vertices = U64(llmax(f.mNumAllocatedVertices, f.mNumVertices));
            bytes += sizeof(LLVolumeFace) + vertices * (2 * sizeof(LLVector4a) + sizeof(LLVector2)) +
                     U64(f.mNumIndices) * sizeof(U16) + 2 * sizeof(LLVector4a);
            if (f.mTangents)
            {
                bytes += vertices * sizeof(LLVector4a);
            }
            if (f.mWeights)
            {
                bytes += vertices * sizeof(LLVector4a);
            }
        }
        return bytes;
    }

    /// Every CPU byte the capture holds now: each vector by its capacity, map nodes by their entry and links, the
    /// posed copies by their arrays. The viewer's own volumes it holds are not counted.
    U64 storeBytes(const Capture::Store& s)
    {
        U64 bytes = sizeof(Capture::Store);
        bytes += s.layout ? s.layout->cpuBytes() + sizeof(ShapeLayout) : 0;
        bytes += s.frame ? s.frame->cpuBytes() + sizeof(ShapeLayout) : 0;
        bytes += U64(s.desc.meshes.capacity()) * sizeof(Mesh) + U64(s.desc.instances.capacity()) * sizeof(Instance);
        for (const Mesh& mesh : s.desc.meshes)
        {
            bytes += U64(mesh.geometries.capacity()) * sizeof(Geometry) + heapBytes(mesh.label);
        }
        bytes += U64(s.volumes.capacity() + s.frameVolumes.capacity()) * sizeof(LLPointer<LLVolume>);
        bytes += U64(s.traced.capacity()) * sizeof(Capture::Store::Traced);
        bytes += U64(s.instances.capacity()) * sizeof(Instance) + U64(s.records.capacity());
        bytes += s.textures.bytes();
        bytes += U64(s.lights.lights.capacity()) * sizeof(RTLight) + U64(s.lights.grid.capacity()) +
                 U64(s.lights.projectors.capacity()) * sizeof(RTProjector);
        bytes += U64(s.infos.capacity()) * sizeof(InstanceInfo) + U64(s.keys.capacity()) * sizeof(InstanceKey) +
                 nodeBytes(s.checkLeftOut);
        for (const InstanceInfo& info : s.infos)
        {
            bytes += heapBytes(info.name);
        }
        bytes += U64(s.table.slots.capacity()) * sizeof(MeshSlot) + nodeBytes(s.table.index) +
                 U64(s.table.fixed.capacity()) * sizeof(FixedInstance) + nodeBytes(s.table.owners);
        for (const FixedInstance& f : s.table.fixed)
        {
            bytes += U64(f.faces.capacity()) * sizeof(RTFaceRecord);
        }
        for (const MeshSlot& slot : s.table.slots)
        {
            bytes += heapBytes(slot.identity) + U64(slot.content.capacity()) * sizeof(U64);
        }
        for (const auto& entry : s.table.index)
        {
            bytes += heapBytes(entry.first);
        }
        bytes += nodeBytes(s.poses);
        for (const auto& entry : s.poses)
        {
            bytes += entry.second.pose.notNull() ? sizeof(LLRiggedVolume) + volumeBytes(*entry.second.pose) : 0;
        }
        bytes += U64(s.faces.capacity()) * sizeof(RTFaceRecord) + nodeBytes(s.placed) + nodeBytes(s.lastAvatars) +
                 nodeBytes(s.limitedAtCapture) +
                 nodeBytes(s.poseBytes);
        bytes += U64(s.avatarCosts.capacity()) * sizeof(AvatarCost);
        for (const AvatarCost& cost : s.avatarCosts)
        {
            bytes += U64(cost.meshes.capacity()) * sizeof(U32);
        }
        bytes += U64(s.leftOut.capacity()) * sizeof(LeftOutAvatar);
        for (const LeftOutAvatar& avatar : s.leftOut)
        {
            bytes += heapBytes(avatar.name) + heapBytes(avatar.parts);
        }
        return bytes;
    }
}

namespace
{
    /// The bakes noted, oldest first: at most BAKES_KEPT, the oldest note dropped first
    constexpr size_t BAKES_KEPT = 64;
    bool sBakesMissed = false; // a bake was made while the option was off (noteBakeMissed)
    std::deque<LLUUID>& bakeOrder()
    {
        static std::deque<LLUUID> order;
        return order;
    }

    void keepBake(const LLUUID& id, U8 most)
    {
        auto& made = bakesMade();
        if (made.insert_or_assign(id, most).second)
        {
            bakeOrder().push_back(id);
        }
        while (bakeOrder().size() > BAKES_KEPT)
        {
            made.erase(bakeOrder().front());
            bakeOrder().pop_front();
        }
    }

    /// The own avatar's bakes asked again: pending until each asked bake's upload is renamed, or the settle time.
    struct Rebake
    {
        bool active = false;
        U32 asked = 0;
        U32 back = 0;
        LLTimer clock;
    };
    Rebake& rebake()
    {
        static Rebake r;
        return r;
    }

    /// Only on a grid on this Mac (loopback login), never Second Life, and in a region without central baking may
    /// this viewer make the own avatar's bakes again (it uploads them to that region).
    bool rebakeAllowed()
    {
        LLViewerRegion* region = gAgent.getRegion();
        return !LLGridManager::getInstance()->isInSecondLife() && region && region->getCentralBakeVersion() == 0 &&
               Life::loopbackGrid();
    }

    /// The last fallback for the own avatar: a bake made while the option was off, a drawn classic part whose
    /// texture has no RHI texture to read, on a grid where rebakeAllowed(): its bakes are made again, once.
    void rebakeOwnIfNeeded()
    {
        if (!sBakesMissed || rebake().active || !isAgentAvatarValid() || !rebakeAllowed())
        {
            return;
        }
        bool unreadable = false;
        forEachDrawnPart(gAgentAvatarp.get(), [&unreadable](LLViewerJoint*, LLGLTexture* texture, bool)
        {
            U32 width = 0;
            unreadable = unreadable || (texture && !bakesMade().count(texture->getID()) && !gpuTexture(texture, width));
        });
        if (!unreadable)
        {
            return;
        }
        sBakesMissed = false;
        Rebake& r = rebake();
        r.active = true;
        r.back = 0;
        r.asked = 0;
        for (U32 i = 0; i < U32(LLAvatarAppearanceDefines::BAKED_NUM_INDICES); ++i)
        {
            if (gAgentAvatarp->getLayerSet(LLAvatarAppearanceDefines::EBakedTextureIndex(i)))
            {
                ++r.asked;
            }
        }
        r.clock.reset();
        LL_INFOS("LuminousRT") << "Traced reflections: the own avatar's bakes are made again (" << r.asked
                               << " asked): a drawn part's texture cannot be read on the GPU" << LL_ENDL;
        gAgentAvatarp->forceBakeAllTextures(false);
    }
}

bool bakeNotesWanted()
{
    return Life::unavailableReason().empty();
}

void noteBakeAlpha(const LLUUID& id, U8 most)
{
    if (id.notNull() && bakeNotesWanted())
    {
        keepBake(id, most);
        LL_DEBUGS("LuminousRT") << "Bake " << id << " made here: highest alpha " << S32(most) << LL_ENDL;
    }
}

void noteBakeRenamed(const LLUUID& from, const LLUUID& to)
{
    if (rebake().active)
    {
        ++rebake().back;
    }
    auto& made = bakesMade();
    const auto found = made.find(from);
    if (found != made.end() && to.notNull() && to != from)
    {
        const U8 most = found->second;
        made.erase(found);
        auto& order = bakeOrder();
        order.erase(std::remove(order.begin(), order.end(), from), order.end());
        keepBake(to, most);
        LL_DEBUGS("LuminousRT") << "Bake " << from << " is the grid's texture " << to << LL_ENDL;
    }
}

void noteBakeMissed()
{
    sBakesMissed = true;
}

void askOwnBakes()
{
    // The bakes are read on the GPU; only where a drawn part's texture cannot be read there is the own avatar's
    // bake made again, and only on the grids rebakeAllowed() names
    rebakeOwnIfNeeded();
}

bool bakesPending(std::string& which)
{
    which.clear();
    if (!bakeNotesWanted())
    {
        return false;
    }
    bool pending = false;
    Rebake& r = rebake();
    if (r.active)
    {
        static LLCachedControl<F32> settle(gSavedSettings, "LuminousRTSettleSeconds", 10.f);
        if (r.back >= r.asked || r.clock.getElapsedTimeF32() >= (F32)settle)
        {
            r.active = false;
        }
        else
        {
            pending = true;
            which = llformat("the own avatar's bakes made again (%u of %u back)", r.back, r.asked);
        }
    }
    forEachBakeAvatar([&](LLVOAvatar* avatar)
    {
        forEachDrawnPart(avatar, [&](LLViewerJoint* part, LLGLTexture* texture, bool composite)
        {
            // a part drawn with the default image while its bake loads holds the wait as one not read yet
            const bool by_default = !texture && (leaveOut() & RT_LEAVE_CLASSIC) == 0;
            if (!by_default && bakeMaxAlpha(texture, composite) >= 0)
            {
                return;
            }
            pending = true;
            if (which.size() < 600)
            {
                U32 width = 0;
                which += llformat("%s%s %s: %s", which.empty() ? "" : "; ",
                                  avatar->isSelf() ? "own avatar" : avatar->getID().asString().c_str(),
                                  part->getName().c_str(),
                                  by_default ? "drawn with the default image while its bake loads"
                                             : gpuTexture(texture, width) ? "not read yet" : "not on the GPU yet");
            }
        });
    });
    return pending;
}

void readBakes()
{
    if (!bakeNotesWanted())
    {
        return;
    }
    rebakeOwnIfNeeded();
    AlphaWanted wanted;
    forEachBakeAvatar([&wanted](LLVOAvatar* avatar)
    {
        forEachDrawnPart(avatar, [&wanted](LLViewerJoint*, LLGLTexture* texture, bool composite)
        {
            U32 width = 0;
            LL::RHI::Texture* rhi = bakeMaxAlpha(texture, composite) < 0 ? gpuTexture(texture, width) : nullptr;
            if (rhi)
            {
                wantAlpha(wanted, AlphaKey{ texture->getID(), width }, rhi);
            }
        });
    });
    U32 read = 0;
    if (readAlphaRanges(wanted, read) && read > 0)
    {
        LL_DEBUGS("LuminousRT") << "Bakes read on the GPU: " << read << " of " << wanted.size() << LL_ENDL;
    }
}

Capture::Capture() : mStore(std::make_unique<Store>()) {}
Capture::~Capture() = default;

std::unique_ptr<SceneLayout> makeShapeLayout(const LLVector3& origin_agent)
{
    static CaptureCounts unused;
    return std::make_unique<ShapeLayout>(origin_agent, unused);
}

/// The scene within the reach as the raster draws it now: rigid faces to the layout, avatars whole to the layout or
/// left out (to s.leftOut), the rigid objects traced to s.traced, the volumes pointed into to `held`. frame: a traced
/// frame's walk after the capture: an avatar the scene holds is kept before a newcomer is let in under the limit, and
/// each keeps its owner number; the posed copies are those of the frame before, posed again.
static void walkScene(Capture::Store& s, ShapeLayout& layout, CaptureCounts& counts, const CaptureLimits& limits, bool frame,
                      std::vector<LLPointer<LLVolume>>& held)
{
    const LLVector3 origin_agent = s.origin;
    ++s.walks;
    const F32 draw_distance = gAgentCamera.mDrawDistance;
    const F32 reach = limits.reach > 0.f ? llmin(limits.reach, draw_distance) : draw_distance;

    std::unordered_map<const LLSpatialGroup*, GroupIndex> groups;
    // Faces drawn opaque or masked whose base texture has an alpha channel, nearest first in the log: what the
    // raster's passes and the face's own settings say of each
    std::vector<std::pair<F32, std::string>> alpha_faces;
    U32 class_counts[3] = { 0, 0, 0 };
    U32 geometry_differs = 0; // faces whose drawn counts are not their volume face's
    U32 drawn_in_view = 0;    // drawn faces in the main camera's view
    s.traced.clear();
    auto indexOf = [&groups](LLSpatialGroup* group) -> const GroupIndex&
    {
        auto [it, added] = groups.try_emplace(group);
        if (added && group)
        {
            for (const auto& [key, infos] : group->mDrawMap)
            {
                for (const LLPointer<LLDrawInfo>& info : infos)
                {
                    if (info.notNull() && info->mVertexBuffer.notNull())
                    {
                        it->second[info->mVertexBuffer.get()].emplace_back(key, info.get());
                    }
                }
            }
        }
        return it->second;
    };
    std::vector<std::pair<F32, std::string>> no_pass; // objects within the reach without a drawn face, for the log
    U32 objects_in_reach = 0;
    const U32 leave_out = leaveOut();
    const bool leave_plants = (leave_out & RT_LEAVE_PLANTS) != 0;
    const bool leave_particles = (leave_out & RT_LEAVE_PARTICLES) != 0;
    std::unordered_map<LLVOAvatar*, AvatarGather> avatars;
    auto gatherFor = [&avatars, &origin_agent](LLVOAvatar* avatar) -> AvatarGather&
    {
        AvatarGather& a = avatars[avatar];
        if (!a.avatar)
        {
            a.avatar = avatar;
            a.distance = (avatar->getPositionAgent() - origin_agent).length();
        }
        return a;
    };

    for (S32 i = 0; i < gObjectList.getNumObjects(); ++i)
    {
        LLViewerObject* vobj = gObjectList.getObject(i);
        if (!vobj || vobj->isDead())
        {
            continue;
        }
        if (vobj->mDrawable.isNull())
        {
            if ((vobj->getPositionAgent() - origin_agent).length() <= reach)
            {
                ++objects_in_reach; // an object not made drawable yet
                ++counts.objectsWaiting;
            }
            continue;
        }
        if (vobj->mDrawable->isDead())
        {
            continue;
        }
        LLDrawable* drawable = vobj->mDrawable;
        const F32 distance = (drawable->getPositionAgent() - origin_agent).length();
        if (!(distance - drawable->getRadius() <= reach))
        {
            continue; // not a number counts as outside
        }
        ++objects_in_reach;
        const LLPCode pcode = vobj->getPCode();
        // Linden trees, grass and particles are copied from what the raster draws, below
        if (pcode == LL_PCODE_LEGACY_TREE || pcode == LL_PCODE_TREE_NEW)
        {
            counts.drawnNotTracedBy[NOT_TRACED_TREE] += leave_plants ? 1U : 0U;
            continue;
        }
        if (pcode == LL_PCODE_LEGACY_GRASS)
        {
            counts.drawnNotTracedBy[NOT_TRACED_GRASS] += leave_plants ? 1U : 0U;
            continue;
        }
        if (pcode == LLViewerObject::LL_VO_PART_GROUP)
        {
            counts.drawnNotTracedBy[NOT_TRACED_PARTICLE] += leave_particles ? 1U : 0U;
            continue;
        }
        if (pcode == LL_PCODE_LEGACY_AVATAR)
        {
            LLVOAvatar* avatar = static_cast<LLVOAvatar*>(vobj);
            if (attachmentsDrawn(avatar) && (avatar->isImpostor() || systemBody(avatar) != Body::Hidden))
            {
                gatherFor(avatar); // judged with its attachments below
            }
            continue;
        }
        if (pcode != LL_PCODE_VOLUME)
        {
            continue;
        }
        LLVOVolume* object = static_cast<LLVOVolume*>(vobj);
        if (drawable->isState(LLDrawable::FORCE_INVISIBLE))
        {
            continue;
        }
        if (object->isHUDAttachment())
        {
            counts.drawnNotTracedBy[NOT_TRACED_HUD] += U32(drawable->getNumFaces());
            continue;
        }
        // Drawn only while its partition's type is on, and its bridge's (0 for an attachment hidden with its point)
        const bool animated = object->isAnimatedObject() && object->getControlAvatar();
        const U32 partition_type = animated ? U32(LLPipeline::RENDER_TYPE_CONTROL_AV)
                                 : object->isAttachment() ? U32(LLPipeline::RENDER_TYPE_AVATAR)
                                                          : U32(LLPipeline::RENDER_TYPE_VOLUME);
        LLSpatialBridge* bridge = drawable->getRoot() ? drawable->getRoot()->getSpatialBridge() : nullptr;
        if (!gPipeline.hasRenderType(partition_type) ||
            !gPipeline.hasRenderType(bridge ? bridge->mDrawableType : U32(LLPipeline::RENDER_TYPE_VOLUME)))
        {
            continue;
        }
        // An avatar's part: an attachment to its wearer, any prim of an animated object to its control avatar
        LLVOAvatar* owner = animated ? static_cast<LLVOAvatar*>(object->getControlAvatar())
                          : object->isAttachment() ? object->getAvatarAncestor() : nullptr;
        if (owner && !attachmentsDrawn(owner))
        {
            continue;
        }
        if (object->mGLTFAsset)
        {
            counts.drawnNotTracedBy[NOT_TRACED_GLTF_SCENE] += U32(drawable->getNumFaces());
            continue;
        }
        LLVolume* volume = object->getVolume();
        const bool mesh = object->isMesh();
        const LLMeshSkinInfo* skin = mesh ? object->getSkinInfo() : nullptr;
        const bool loading = !volume || volume->getNumVolumeFaces() == 0 ||
                             (mesh && (!volume->isMeshAssetLoaded() || (!skin && !object->isSkinInfoUnavaliable())));

        LLSpatialGroup* group = drawable->getSpatialGroup();
        const GroupIndex& index = indexOf(group);
        // A group whose geometry waits for a rebuild: its passes may no longer be what is drawn
        const bool stale_group = group && group->hasState(LLSpatialGroup::GEOM_DIRTY);
        const S32 faces = loading ? 0 : llmin(volume->getNumVolumeFaces(), drawable->getNumFaces(), S32(object->getNumTEs()));
        if (loading)
        {
            if (owner)
            {
                gatherFor(owner).loading = true;
            }
            else
            {
                ++counts.objectsWaiting;
            }
            continue;
        }

        const LLVector3 scale = (object->isFlexible() && object->isVolumeGlobal()) ? LLVector3(1.f, 1.f, 1.f) : object->getScale();
        LLPointer<LLRiggedVolume> pose;
        LLMatrix4 identity;
        bool traced_rigid = false;
        S32 drawn_here = 0;
        for (S32 f = 0; f < faces; ++f)
        {
            LLFace* face = drawable->getFace(f);
            if (!face)
            {
                continue;
            }
            const Passes passes = passesOf(face, index);
            if (!passes.drawn)
            {
                continue; // the raster does not draw it: not traced
            }
            ++counts.facesDrawn;
            ++drawn_here;
            {
                // in the main camera's view: the faces a picture shows, beside those the wide cull adds round it
                LLVector4a centre, radius;
                centre.setAdd(face->mExtents[0], face->mExtents[1]);
                centre.mul(0.5f);
                radius.setSub(face->mExtents[1], face->mExtents[0]);
                radius.mul(0.5f);
                if (LLViewerCamera::getInstance()->AABBInFrustumNoFarClip(centre, radius))
                {
                    ++drawn_in_view;
                }
            }
            const S32 te_index = face->getTEOffset();
            const LLTextureEntry* te = face->getTextureEntry();
            if (te_index < 0 || te_index >= volume->getNumVolumeFaces())
            {
                ++counts.drawnNotTracedBy[NOT_TRACED_BAD_GEOMETRY];
                continue;
            }
            const LLVolumeFace& vf = volume->getVolumeFace(te_index);
            if (!usable(vf))
            {
                ++counts.drawnNotTracedBy[NOT_TRACED_BAD_GEOMETRY];
                continue;
            }
            if (face->getIndicesCount() != vf.mNumIndices)
            {
                // the raster's buffers were made from another volume than the one the object holds now (vertex
                // counts are not compared: the raster pads them to a multiple of four)
                if (++geometry_differs <= 5)
                {
                    LL_DEBUGS("LuminousRT") << llformat(
                        "Capture: object %s face %d drawn with %d vertices and %d indices, its volume (level %d of "
                        "detail) has %d and %d", object->getID().asString().c_str(), f, face->getGeomCount(),
                        face->getIndicesCount(), object->getLOD(), vf.mNumVertices, vf.mNumIndices) << LL_ENDL;
                }
            }
            if (te && te->getColor().mV[VALPHA] <= 0.f && te->getGlow() <= 0.f && !te->getGLTFRenderMaterial())
            {
                ++counts.drawnNotTracedBy[NOT_TRACED_STALE]; // a pass for a face the raster now leaves out
                continue;
            }
            const bool planar = te && te->getTexGen() == LLTextureEntry::TEX_GEN_PLANAR;
            RTFaceRecord record;
            LLViewerTexture* textures[4] = {};
            fillRecord(face, object, passes, planar, record, textures);
            const bool double_sided = (record.flags & RT_FACE_DOUBLE_SIDED) != 0;
            const U32 kind = kindOf(passes.blended, double_sided);
            Alpha alpha = passes.blended ? Alpha::Blended : (passes.masked ? Alpha::Masked : Alpha::Opaque);
            if (alpha == Alpha::Opaque && record.shadowRule == RT_SHADOW_NONE)
            {
                // a face the shadow pass leaves out: its function runs, so that shadow rays pass it
                alpha = Alpha::Masked;
                record.alphaCutoff = 0.f;
            }
            ++class_counts[passes.blended ? 2 : (passes.masked ? 1 : 0)];
            LLViewerTexture* base = textures[RT_ROLE_BASE];
            if (!limits.quiet && !passes.blended && base && base->getComponents() == 4 && alpha_faces.size() < 20000)
            {
                std::string keys;
                const LLVertexBuffer* buffer = face->getVertexBuffer();
                const auto found = buffer ? index.find(buffer) : index.end();
                if (found != index.end())
                {
                    const U32 start = U32(face->getIndicesStart());
                    const U32 end = start + face->getIndicesCount();
                    for (const auto& [key, info] : found->second)
                    {
                        if (info->mOffset <= start && end <= info->mOffset + info->mCount)
                        {
                            keys += llformat("%s%u", keys.empty() ? "" : " ", key);
                        }
                    }
                }
                const LLMaterial* material = te ? te->getMaterialParams().get() : nullptr;
                const LLGLTFMaterial* gltf = te ? te->getGLTFRenderMaterial() : nullptr;
                const LLImageGL* image = base->getGLTexture();
                // opaque faces first (a negative distance sorts them ahead), then the masked ones nearest first
                const F32 distance = dist_vec(face->mCenterAgent, origin_agent);
                alpha_faces.emplace_back(passes.masked ? distance : distance - 1.0e6f, llformat(
                    "%s at %.1f m, object %s face %d, passes %s (deciding %u, cutoff %.2f, draw cutoff %.2f%s), colour "
                    "alpha %.2f, bump %d, shiny %d, fullbright %d, glow %.2f, legacy material %s, PBR alpha mode %d "
                    "cutoff %.2f, base texture %s (%dx%d, %d components, alpha mask %d), can render as mask %d",
                    passes.masked ? "masked" : "opaque", distance, object->getID().asString().c_str(), f, keys.c_str(),
                    passes.pass, passes.cutoff, passes.info ? passes.info->mAlphaMaskCutoff : -1.f,
                    passes.fullbright ? ", fullbright" : "", te ? te->getColor().mV[VALPHA] : 1.f,
                    te ? S32(te->getBumpmap()) : -1, te ? S32(te->getShiny()) : -1, te ? S32(te->getFullbright()) : -1,
                    te ? te->getGlow() : 0.f,
                    material ? llformat("alpha mode %d cutoff %d, normal map %d", material->getDiffuseAlphaMode(),
                                        material->getAlphaMaskCutoff(), S32(material->getNormalID().notNull())).c_str()
                             : "none",
                    gltf ? S32(gltf->mAlphaMode) : -1, gltf ? gltf->mAlphaCutoff : 0.f, base->getID().asString().c_str(),
                    base->getWidth(), base->getHeight(), S32(base->getComponents()),
                    image ? S32(image->getIsAlphaMask()) : -1, S32(face->canRenderAsMask())));
            }

            const bool rigged = passes.rigged && passes.info && passes.info->mAvatar.notNull() && skin;
            if (rigged)
            {
                // Posed as the vertex shader poses it, once an object, with the draw's avatar and skin
                LLVOAvatar* poser = passes.info->mAvatar.get();
                if (!vf.mWeights || LLSkinningUtil::getMeshJointCount(skin) == 0 ||
                    skin->mInvBindMatrix.size() < LLSkinningUtil::getMeshJointCount(skin))
                {
                    ++counts.drawnNotTracedBy[NOT_TRACED_UNPOSED];
                    continue;
                }
                if (pose.isNull())
                {
                    // the object's posed copy from the frame before, posed again; a new one the first time
                    KeptPose& kept = s.poses[object->getID()];
                    if (kept.pose.isNull())
                    {
                        kept.pose = new LLRiggedVolume(LLVolumeParams());
                    }
                    kept.walk = s.walks;
                    pose = kept.pose;
                    pose->update(skin, poser, volume, LLRiggedVolume::UPDATE_ALL_FACES, false);
                    skinNormals(*pose, *volume, skin, poser);
                    gatherFor(owner ? owner : poser).poseBytes += sizeof(LLRiggedVolume) + volumeBytes(*pose);
                }
                if (te_index >= pose->getNumVolumeFaces() || pose->getVolumeFace(te_index).mNumVertices != vf.mNumVertices)
                {
                    ++counts.drawnNotTracedBy[NOT_TRACED_UNPOSED];
                    continue;
                }
                const LLVolumeFace& posed = pose->getVolumeFace(te_index);
                AvatarGather& a = gatherFor(owner ? owner : poser);
                CapturedAvatarFace out;
                out.positions.resize(size_t(vf.mNumVertices));
                for (S32 v = 0; v < vf.mNumVertices; ++v)
                {
                    const LLVector4a& p = posed.mPositions[v];
                    out.positions[size_t(v)].set(p[0] - origin_agent.mV[0], p[1] - origin_agent.mV[1], p[2] - origin_agent.mV[2], 0.f);
                }
                if (posed.mNormals)
                {
                    out.normals.assign(posed.mNormals, posed.mNormals + vf.mNumVertices);
                }
                copyTriangles(out, vf, planar, scale);
                out.kind = kind;
                out.alpha = alpha;
                out.record = record;
                std::copy(textures, textures + 4, out.textures);
                out.source = faceSource(object->getID(), te_index);
                if (!limits.quiet)
                {
                    out.note = faceNote(object, f, passes, record, base, vf, true);
                }
                a.faces.push_back(std::move(out));
                a.rigged = true;
                ++a.drawnFaces;
                continue;
            }

            // Rigid: the raster's model matrix times the transform its vertices were built with. In a group waiting
            // for a rebuild the pass may be an old one whose matrix lay in a drawable since gone: the drawable's own
            // matrix now is taken there.
            const LLMatrix4* model = stale_group ? &modelNow(drawable)
                                   : passes.info ? passes.info->mModelMatrix : nullptr;
            F32 columns[12];
            rigidToAgent(object, drawable, model ? *model : drawable->getRegion()->mRenderMatrix, columns);
            if (drawable->isState(LLDrawable::ANIMATED_CHILD))
            {
                ++counts.movingParts;
            }
            if (!finite(columns, 12))
            {
                ++counts.drawnNotTracedBy[NOT_TRACED_BAD_GEOMETRY];
                continue;
            }
            if (owner)
            {
                // A worn or animated rigid prim: folded into its avatar's structures, transformed here
                AvatarGather& a = gatherFor(owner);
                CapturedAvatarFace out;
                F32 normals[3][3];
                normalRows(columns, normals);
                out.positions.resize(size_t(vf.mNumVertices));
                for (S32 v = 0; v < vf.mNumVertices; ++v)
                {
                    transformPoint(columns, vf.mPositions[v], origin_agent, out.positions[size_t(v)]);
                }
                if (vf.mNormals)
                {
                    out.normals.resize(size_t(vf.mNumVertices));
                    for (S32 v = 0; v < vf.mNumVertices; ++v)
                    {
                        transformNormal(normals, vf.mNormals[v], out.normals[size_t(v)]);
                    }
                }
                copyTriangles(out, vf, planar, scale);
                out.kind = kind;
                out.alpha = alpha;
                out.record = record;
                std::copy(textures, textures + 4, out.textures);
                out.source = faceSource(object->getID(), te_index);
                if (!limits.quiet)
                {
                    out.note = faceNote(object, f, passes, record, base, vf, false);
                }
                a.faces.push_back(std::move(out));
                ++a.drawnFaces;
                continue;
            }
            CapturedFace out;
            out.volume = volume;
            out.lod = object->getLOD();
            out.volumeFace = te_index;
            out.source = &vf;
            out.objectKey = U64(reinterpret_cast<uintptr_t>(object));
            out.objectId = object->getID();
            std::copy(columns, columns + 12, out.objectToAgent);
            out.planar = planar;
            out.deforms = object->isFlexible();
            out.planarScale[0] = scale.mV[0];
            out.planarScale[1] = scale.mV[1];
            out.planarScale[2] = scale.mV[2];
            out.kind = kind;
            out.alpha = alpha;
            out.record = record;
            std::copy(textures, textures + 4, out.textures);
            layout.addFace(out);
            traced_rigid = true;
            ++counts.facesTraced;
            if (stale_group)
            {
                ++counts.tracedNotDrawn;
            }
        }
        if (faces > 0 && drawn_here == 0 && !owner)
        {
            // an object within the reach that the raster has no pass for (never built, or culled out), for the log
            ++counts.objectsWaiting;
            LLSpatialGroup* g = drawable->getSpatialGroup();
            no_pass.emplace_back(distance, llformat("%s at (%.1f, %.1f, %.1f) %.1f m, %d faces, group %s%s, %s",
                object->getID().asString().c_str(), object->getPositionRegion().mV[VX], object->getPositionRegion().mV[VY],
                object->getPositionRegion().mV[VZ], distance, faces, g ? "yes" : "none",
                g && g->hasState(LLSpatialGroup::GEOM_DIRTY) ? " (geometry dirty)" : "",
                drawable->isVisible() ? "visible" : "not visible"));
        }
        if (traced_rigid)
        {
            Capture::Store::Traced t;
            t.object = object;
            t.volume = volume;
            t.lod = object->getLOD();
            rigidToAgent(object, drawable, modelNow(drawable), t.columns);
            for (S32 i = 0; i < volume->getNumVolumeFaces(); ++i)
            {
                t.vertices += volume->getVolumeFace(i).mNumVertices;
            }
            s.traced.push_back(t);
        }
        held.emplace_back(volume);
    }

    counts.objectsInReach = objects_in_reach;
    LL_DEBUGS("LuminousRT") << "Capture: " << geometry_differs << " drawn faces whose index count is not "
                           << "their volume face's; " << s.traced.size() << " rigid objects traced; drawn faces "
                           << counts.facesDrawn << ", of them in the camera's view " << drawn_in_view << LL_ENDL;

    // Avatars whole or not at all, nearest first, as many as avatarsMax allows
    std::sort(alpha_faces.begin(), alpha_faces.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    if (!limits.quiet)
    {
        LL_INFOS("LuminousRT") << "Capture: faces by the raster's alpha: opaque " << class_counts[0] << ", masked "
                               << class_counts[1] << ", blended " << class_counts[2] << "; opaque or masked with an "
                               << "alpha channel in the base texture " << alpha_faces.size() << LL_ENDL;
    }
    if (!limits.quiet)
    {
        std::sort(no_pass.begin(), no_pass.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        LL_DEBUGS("LuminousRT") << "Capture: objects in the list within the reach " << objects_in_reach << ", of them "
                               << no_pass.size() << " volumes without a drawn face" << LL_ENDL;
        for (size_t i = 0; i < no_pass.size() && i < 16; ++i)
        {
            LL_DEBUGS("LuminousRT") << "Capture: no drawn face: " << no_pass[i].second << LL_ENDL;
        }
    }
    size_t opaque_listed = 0;
    size_t masked_listed = 0;
    for (const auto& [key, line] : alpha_faces)
    {
        size_t& listed = key < -1.0e5f ? opaque_listed : masked_listed;
        if (!limits.quiet && listed < (key < -1.0e5f ? 40 : 30))
        {
            ++listed;
            LL_INFOS("LuminousRT") << "Capture: alpha face " << line << LL_ENDL;
        }
    }
    // Linden trees, grass and particles as the raster draws them, from its own vertex buffers
    {
        std::vector<DrawnMesh> drawn;
        if (!leave_plants)
        {
            captureDrawnPlants(origin_agent, reach, drawn, counts);
        }
        if (!leave_particles)
        {
            captureDrawnParticles(origin_agent, reach, drawn, counts);
        }
        for (const DrawnMesh& mesh : drawn)
        {
            ++counts.facesDrawn;
            ++counts.facesTraced;
            if (!limits.quiet)
            {
                LL_DEBUGS("LuminousRT") << "Capture: drawn mesh " << mesh.note << LL_ENDL;
            }
            layout.addDrawn(mesh);
        }
    }

    std::vector<AvatarGather*> order;
    for (auto& [avatar, gather] : avatars)
    {
        order.push_back(&gather);
    }
    std::sort(order.begin(), order.end(), [](const AvatarGather* a, const AvatarGather* b) { return a->distance < b->distance; });
    // Each avatar's reason to be left out before the limit; in a frame the avatars placed in the frame before count
    // first, so a newcomer is let in only while the limit allows, and the count never passes it. Frames read no
    // texture: an avatar placed in the frame before keeps its verdict while its bake cannot be read (a bake that
    // changed its size on the GPU, or a composite's read grown old).
    std::vector<U32> reasons(order.size(), U32(NOT_TRACED_REASONS));
    std::vector<std::string> parts(order.size());
    std::vector<char> by_default(order.size(), 0);
    std::vector<char> classic(order.size(), 0); // its classic parts posed among its faces
    std::vector<char> classic_loading(order.size(), 0); // a classic part drawn with the default image or not read yet
    const bool leave_classic = (leave_out & RT_LEAVE_CLASSIC) != 0;
    U32 held_avatars = 0;
    for (size_t i = 0; i < order.size(); ++i)
    {
        AvatarGather* a = order[i];
        bool shown_by_default = false;
        const Body body = a->avatar->isImpostor() ? Body::Hidden
                                                  : systemBody(a->avatar, limits.quiet ? nullptr : &parts[i], &shown_by_default);
        by_default[i] = shown_by_default ? 1 : 0;
        // The classic parts that show are posed as drawn and join the avatar's faces: the avatar is whole with them
        // or left out
        Classic posed = Classic::Unposed;
        if (body == Body::Shows && !leave_classic && !a->avatar->isImpostor())
        {
            const size_t before = a->faces.size();
            posed = poseClassic(a->avatar, origin_agent, frame, a->faces);
            classic[i] = posed == Classic::Posed && a->faces.size() > before ? 1 : 0;
            classic_loading[i] = posed == Classic::Loading ? 1 : 0;
        }
        if (a->avatar->isImpostor())
        {
            reasons[i] = NOT_TRACED_IMPOSTOR;
        }
        else if (body == Body::Shows && posed == Classic::Unposed)
        {
            reasons[i] = NOT_TRACED_SYSTEM_BODY;
        }
        else if (a->loading || (body == Body::Shows && posed == Classic::Loading) ||
                 (body == Body::Unread && !(frame && s.lastAvatars.count(a->avatar->getID()))))
        {
            reasons[i] = NOT_TRACED_LOADING;
        }
        else if (frame && !a->faces.empty() && s.lastAvatars.count(a->avatar->getID()))
        {
            ++held_avatars;
        }
    }
    U32 whole = 0;
    U32 newcomers = 0;
    U32 avatar_lines = 0;
    s.leftOut.clear();
    for (size_t i = 0; i < order.size(); ++i)
    {
        AvatarGather* a = order[i];
        const U32 faces = llmax(a->drawnFaces, 1U);
        const LLUUID id = a->avatar->getID();
        U32 reason = reasons[i];
        // In a frame the limit is the count the capture held (frameUpdate sets it), 0 included
        if (reason == NOT_TRACED_REASONS && (limits.avatarsMax > 0 || frame) && !a->faces.empty())
        {
            if (!frame)
            {
                reason = whole >= limits.avatarsMax ? U32(NOT_TRACED_AVATAR_LIMIT) : reason;
            }
            else if (!s.lastAvatars.count(id))
            {
                reason = held_avatars + newcomers >= limits.avatarsMax ? U32(NOT_TRACED_AVATAR_LIMIT) : reason;
                newcomers += reason == NOT_TRACED_REASONS ? 1U : 0U;
            }
        }
        if (a->faces.empty() && reason == NOT_TRACED_REASONS)
        {
            continue;
        }
        // An avatar's faces in an order of their own (object, then volume face), the same from frame to frame
        std::stable_sort(a->faces.begin(), a->faces.end(),
                         [](const CapturedAvatarFace& x, const CapturedAvatarFace& y) { return x.source < y.source; });
        // One line an avatar, for the nearest few: what it is, how far, and whole or the reason it is left out
        if (!limits.quiet && avatar_lines < 8)
        {
            ++avatar_lines;
            static const char* const why[] = { "an impostor", "its classic parts shown", "", "", "", "",
                                               "still loading: a mesh, a skin or a classic part's bake", "past the avatar limit" };
            const char* kind = a->avatar->isSelf() ? "own avatar" : a->avatar->isControlAvatar() ? "animated object" : "avatar";
            if (reason == NOT_TRACED_REASONS)
            {
                LL_INFOS("LuminousRT") << "Capture: " << kind << " at " << llformat("%.1f", a->distance) << " m traced whole, "
                                       << a->faces.size() << " faces" << (a->rigged ? ", rigged" : "")
                                       << (parts[i].empty() ? "" : "; classic parts drawn: ") << parts[i] << LL_ENDL;
            }
            else
            {
                const char* reason_text = reason == NOT_TRACED_SYSTEM_BODY && by_default[i]
                                        ? "its classic parts drawn with the default image while their bakes load"
                                        : reason < sizeof(why) / sizeof(why[0]) ? why[reason] : "?";
                LL_INFOS("LuminousRT") << "Capture: " << kind << " at " << llformat("%.1f", a->distance) << " m left out ("
                                       << reason_text
                                       << (parts[i].empty() ? "" : ": ") << parts[i] << "), " << a->drawnFaces << " drawn faces"
                                       << LL_ENDL;
            }
        }
        if (reason != NOT_TRACED_REASONS)
        {
            counts.drawnNotTracedBy[reason] += faces;
            counts.facesDrawn += a->drawnFaces == 0 ? 1U : 0U; // a body with nothing worn counts once
            ++counts.avatarsLeftOut;
            LeftOutAvatar out;
            out.animated = a->avatar->isControlAvatar();
            out.name = out.animated ? std::string() : shownName(a->avatar);
            out.id = id;
            out.reason = reason;
            out.parts = reason == NOT_TRACED_SYSTEM_BODY || (reason == NOT_TRACED_LOADING && classic_loading[i])
                      ? shownPartWords(a->avatar) : std::string();
            out.distance = a->distance;
            out.self = a->avatar->isSelf();
            if (reason == NOT_TRACED_AVATAR_LIMIT)
            {
                if (!frame)
                {
                    s.limitedAtCapture.emplace(id, true);
                }
                out.arrived = frame && !s.limitedAtCapture.count(id);
            }
            s.leftOut.push_back(std::move(out));
            continue;
        }
        CapturedAvatar avatar;
        ++whole;
        const auto [owner, added] = s.table.owners.try_emplace(id, s.table.nextOwner + 1);
        s.table.nextOwner += added ? 1U : 0U;
        avatar.owner = owner->second;
        avatar.distance = a->distance;
        avatar.rigged = a->rigged;
        avatar.self = a->avatar->isSelf();
        avatar.animated = a->avatar->isControlAvatar();
        avatar.id = id;
        avatar.name = avatar.animated ? std::string() : a->avatar->getFullname();
        avatar.positionAgent = a->avatar->getPositionAgent();
        if (avatar.self)
        {
            s.selfOwner = avatar.owner;
        }
        if (!limits.quiet)
        {
            // each face by the instance kind and number the layout gives it, for the log
            U32 numbers[4] = { 0, 0, 0, 0 };
            for (const CapturedAvatarFace& f : a->faces)
            {
                const U32 number = f.kind < 4 ? numbers[f.kind]++ : 999;
                LL_DEBUGS("LuminousRT") << llformat("Capture: avatar %u kind %u face %u: ", avatar.owner, f.kind, number) << f.note
                                       << LL_ENDL;
            }
        }
        if (!frame)
        {
            s.poseBytes[id] = a->poseBytes;
        }
        avatar.faces = std::move(a->faces);
        counts.facesTraced += U32(avatar.faces.size());
        counts.classicAvatars += classic[i] ? 1U : 0U;
        layout.addAvatar(avatar);
    }
    counts.avatarsWhole = whole;
    if (!frame)
    {
        s.avatars = whole;
    }
    // The posed copies of objects no longer posed go
    for (auto it = s.poses.begin(); it != s.poses.end();)
    {
        it = it->second.walk != s.walks ? s.poses.erase(it) : std::next(it);
    }
}

bool Capture::capture(const LLVector3& origin_agent, const CaptureLimits& limits, std::string& why)
{
    mStore = std::make_unique<Store>();
    Store& s = *mStore;
    s.origin = origin_agent;
    s.limits = limits;
    CaptureCounts& counts = s.counts;
    s.layout = std::make_unique<ShapeLayout>(origin_agent, counts, &s.textures);
    walkScene(s, *s.layout, counts, limits, false, s.volumes);
    if (!limits.quiet && Life::testFailHere(10))
    {
        // LuminousRTTestFail 10: the render's capture (not a wait's trial) runs out of memory, thrown as an
        // allocation throws it, with the scene read so far held
        throw std::bad_alloc();
    }

    const F32 terrain_reach = limits.terrainReach > 0.f ? limits.terrainReach : gAgentCamera.mDrawDistance;
    captureTerrain(*s.layout, origin_agent, terrain_reach, (leaveOut() & RT_LEAVE_TERRAIN) == 0, counts);

    static LLCachedControl<U32> mutation(gSavedSettings, "LuminousRTTestMutation", 0);
    static LLCachedControl<U32> mutation_instance(gSavedSettings, "LuminousRTTestMutationInstance", 0);
    if (mutation == 3)
    {
        s.layout->addPhantom();
    }
    markOpaque(*s.layout, counts, limits.quiet, true);
    gatherLights(s.lights, origin_agent, s.textures, counts);

    s.layout->layout(s.desc, s.table, nullptr, s.walks);
    s.infos = s.layout->infos();
    s.phantom = s.layout->phantomInstance();
    if (mutation == 2 && mutation_instance < s.desc.instances.size())
    {
        // the centre of the instance's structure, in its own space: the scale test scales about it
        const Mesh& mesh = s.desc.meshes[s.desc.instances[mutation_instance].mesh];
        F32 lo[3] = { F32_MAX, F32_MAX, F32_MAX };
        F32 hi[3] = { -F32_MAX, -F32_MAX, -F32_MAX };
        for (const Geometry& g : mesh.geometries)
        {
            for (U32 v = 0; v < g.vertexCount; ++v)
            {
                const F32* p = g.positions + size_t(v) * (g.positionStride / sizeof(F32));
                for (int a = 0; a < 3; ++a)
                {
                    lo[a] = llmin(lo[a], p[a]);
                    hi[a] = llmax(hi[a], p[a]);
                }
            }
        }
        for (int a = 0; a < 3; ++a)
        {
            s.mutationCentre[a] = lo[a] <= hi[a] ? 0.5f * (lo[a] + hi[a]) : 0.f;
        }
    }
    s.instances = s.desc.instances;
    const auto& records = s.layout->instanceRecords();
    s.records.resize(records.size() * sizeof(RTInstanceRecord));
    if (!records.empty())
    {
        memcpy(s.records.data(), records.data(), s.records.size());
    }
    // What the frames compare with: the face table, the instances by identity, the avatars placed whole
    s.faces = s.layout->faceRecords();
    const std::vector<InstanceKey>& keys = s.layout->keys();
    s.keys = keys;
    for (size_t i = 0; i < keys.size() && i < records.size() && i < s.instances.size(); ++i)
    {
        Placed p;
        p.firstFace = records[i].firstFace;
        p.faceCount = records[i].faceCount;
        std::copy(s.instances[i].columns, s.instances[i].columns + 12, p.columns);
        s.placed.emplace(keys[i], p);
    }
    for (const LLUUID& id : s.layout->avatarIds())
    {
        s.lastAvatars.emplace(id, true);
    }
    for (const auto& [id, layout_cost] : s.layout->avatarCosts())
    {
        AvatarCost cost = layout_cost;
        const auto found = s.poseBytes.find(id);
        cost.cpuBytes += found != s.poseBytes.end() ? found->second : 0;
        s.avatarCosts.push_back(std::move(cost));
    }
    s.poseBytes.clear();
    for (const U32 n : counts.drawnNotTracedBy)
    {
        counts.drawnNotTraced += n;
    }
    counts.cpuBytes = storeBytes(s);
    if (s.desc.instances.empty())
    {
        why = "nothing drawn lies within the reach";
        return false;
    }
    return true;
}

const SceneDesc& Capture::desc() const
{
    return mStore->desc;
}

void Capture::freeGeometry()
{
    Store& s = *mStore;
    // The frames keep the instances, their records, the texture list, the signatures and the posed copies; the
    // build's geometry goes, and a frame's with it.
    s.desc = SceneDesc();
    s.layout.reset();
    s.frame.reset();
    s.volumes.clear();
    s.frameVolumes.clear();
}

namespace
{
    /// Writes an instance's transform into its descriptor and its RTInstanceRecord.
    void setTransform(Instance& instance, std::vector<std::byte>& records, U32 index, const F32 columns[12])
    {
        std::copy(columns, columns + 12, instance.columns);
        if ((size_t(index) + 1) * sizeof(RTInstanceRecord) > records.size())
        {
            return;
        }
        RTInstanceRecord record;
        memcpy(&record, records.data() + size_t(index) * sizeof(RTInstanceRecord), sizeof(record));
        F32 normals[3][3];
        normalRows(columns, normals);
        for (int r = 0; r < 3; ++r)
        {
            for (int c = 0; c < 4; ++c)
            {
                record.objectToScene[r][c] = columns[c * 3 + r];
            }
            for (int c = 0; c < 3; ++c)
            {
                record.normalToScene[r][c] = normals[r][c];
            }
        }
        record.flags = (record.flags & ~U32(RT_INST_MIRRORED)) | (determinant(columns) < 0.f ? U32(RT_INST_MIRRORED) : 0U);
        memcpy(records.data() + size_t(index) * sizeof(RTInstanceRecord), &record, sizeof(record));
    }

/// The depth check's tests (LuminousRTTestMutation), in this frame's instances only: 1 instance N shifted by Arg
/// metres along scene x; 2 scaled by 1 + Arg about its centre; 3 the test box (1 cm x 2 m x 2 m) 2 m in front of the
/// camera, facing it; 4 the own avatar's instances never hit (mask 0).
void applyMutation(const Capture::Store& s, std::vector<Instance>& instances, std::vector<std::byte>& records)
{
    static LLCachedControl<U32> mutation(gSavedSettings, "LuminousRTTestMutation", 0);
    static LLCachedControl<U32> mutation_instance(gSavedSettings, "LuminousRTTestMutationInstance", 0);
    static LLCachedControl<F32> mutation_arg(gSavedSettings, "LuminousRTTestMutationArg", 0.f);
    const U32 index = mutation_instance;
    const F32 arg = mutation_arg;
    switch ((U32)mutation)
    {
    case 1:
    case 2:
        if (index < instances.size() && std::isfinite(arg))
        {
            F32 columns[12];
            std::copy(instances[index].columns, instances[index].columns + 12, columns);
            if (mutation == 1)
            {
                columns[9] += arg;
            }
            else
            {
                // p' = M (c + k (p - c)): the linear part times k, the translation moved by (1 - k) M c
                const F32 k = 1.f + arg;
                for (int r = 0; r < 3; ++r)
                {
                    F32 mc = 0.f;
                    for (int c = 0; c < 3; ++c)
                    {
                        mc += columns[c * 3 + r] * s.mutationCentre[c];
                    }
                    columns[9 + r] += (1.f - k) * mc;
                }
                for (int i = 0; i < 9; ++i)
                {
                    columns[i] *= k;
                }
            }
            setTransform(instances[index], records, index, columns);
        }
        break;
    case 3:
        if (s.phantom < instances.size())
        {
            const LLViewerCamera* camera = LLViewerCamera::getInstance();
            const LLVector3 at = camera->getAtAxis();
            const LLVector3 left = camera->getLeftAxis();
            const LLVector3 up = camera->getUpAxis();
            const LLVector3 centre = camera->getOrigin() + at * 2.f - s.origin;
            const F32 columns[12] = { at.mV[0] * 0.01f, at.mV[1] * 0.01f, at.mV[2] * 0.01f,
                                      left.mV[0] * 2.f, left.mV[1] * 2.f, left.mV[2] * 2.f,
                                      up.mV[0] * 2.f, up.mV[1] * 2.f, up.mV[2] * 2.f,
                                      centre.mV[0], centre.mV[1], centre.mV[2] };
            setTransform(instances[s.phantom], records, s.phantom, columns);
        }
        break;
    case 4:
        for (size_t i = 0; s.selfOwner != 0 && i < instances.size(); ++i)
        {
            RTInstanceRecord record;
            if ((i + 1) * sizeof(RTInstanceRecord) <= records.size())
            {
                memcpy(&record, records.data() + i * sizeof(RTInstanceRecord), sizeof(record));
                if (record.owner == s.selfOwner)
                {
                    instances[i].mask = 0;
                }
            }
        }
        break;
    case 5: // test: the own avatar's instances cast no sun shadow (reflection rays still see them)
    case 6: // test: only the own avatar's instances (and the ground) cast sun shadows
        for (size_t i = 0; i < instances.size(); ++i)
        {
            RTInstanceRecord record;
            if ((i + 1) * sizeof(RTInstanceRecord) <= records.size() && instances[i].mask != RT_MASK_TERRAIN)
            {
                memcpy(&record, records.data() + i * sizeof(RTInstanceRecord), sizeof(record));
                const bool self = s.selfOwner != 0 && record.owner == s.selfOwner;
                if (self == (mutation == 5))
                {
                    instances[i].mask = RT_MASK_NO_SHADOW;
                }
            }
        }
        break;
    default:
        break;
    }
}
}

bool Capture::frameUpdate(std::vector<Instance>& instances, std::vector<std::byte>& records, std::vector<TextureRef>& textures,
                          FrameChanges& changes, std::string& why)
{
    changes = FrameChanges();
    Store& s = *mStore;
    if (s.instances.empty())
    {
        why = "the scene holds no instances";
        return false;
    }
    // The frame before's geometry has been handed over: it goes before this frame's is made
    s.frame.reset();
    s.frameVolumes.clear();
    s.frameCounts = CaptureCounts();
    s.frame = std::make_unique<ShapeLayout>(s.origin, s.frameCounts, &s.textures);
    CaptureLimits limits = s.limits;
    limits.quiet = true;
    // The avatars the capture held whole are what the render's memory was counted for: one that arrives, or
    // finishes loading, comes in only in the room of one that left
    limits.avatarsMax = s.avatars;
    walkScene(s, *s.frame, s.frameCounts, limits, true, s.frameVolumes);
    markOpaque(*s.frame, s.frameCounts, true, false);
    SceneDesc desc;
    s.frame->layout(desc, s.table, &changes.meshes, s.walks);
    if (desc.instances.empty())
    {
        why = "nothing drawn lies within the reach any more";
        return false;
    }
    // Index order, appends last: an append's index is past every mesh the scene held before
    std::stable_sort(changes.meshes.begin(), changes.meshes.end(),
                     [](const MeshUpdate& a, const MeshUpdate& b) { return a.mesh < b.mesh; });
    const ShapeLayout& frame = *s.frame;
    changes.shapesRebuilt = frame.shapesMade();

    // Avatars by id: in both frames posed again, else come or gone
    std::unordered_map<LLUUID, bool> avatars;
    for (const LLUUID& id : frame.avatarIds())
    {
        avatars.emplace(id, true);
        if (s.lastAvatars.count(id))
        {
            ++changes.avatarsReposed;
        }
        else
        {
            ++changes.avatarsAdded;
        }
    }
    for (const auto& entry : s.lastAvatars)
    {
        changes.avatarsRemoved += avatars.count(entry.first) ? 0U : 1U;
    }
    s.lastAvatars = std::move(avatars);

    // Instances by object (or avatar) and kind: moved, come, gone; the faces of those in both compared one by one
    const std::vector<RTFaceRecord>& faces = frame.faceRecords();
    const std::vector<RTInstanceRecord>& placed_records = frame.instanceRecords();
    const std::vector<InstanceKey>& keys = frame.keys();
    std::map<InstanceKey, Placed> placed;
    for (size_t i = 0; i < desc.instances.size() && i < keys.size() && i < placed_records.size(); ++i)
    {
        Placed p;
        p.firstFace = placed_records[i].firstFace;
        p.faceCount = placed_records[i].faceCount;
        std::copy(desc.instances[i].columns, desc.instances[i].columns + 12, p.columns);
        const auto before = s.placed.find(keys[i]);
        if (before == s.placed.end())
        {
            ++changes.instancesAdded;
        }
        else
        {
            const Placed& b = before->second;
            if (memcmp(b.columns, p.columns, sizeof(p.columns)) != 0)
            {
                ++changes.instancesMoved;
            }
            if (b.faceCount != p.faceCount || size_t(b.firstFace) + b.faceCount > s.faces.size() ||
                size_t(p.firstFace) + p.faceCount > faces.size())
            {
                changes.facesChanged += p.faceCount;
            }
            else
            {
                for (U32 f = 0; f < p.faceCount; ++f)
                {
                    if (memcmp(&s.faces[b.firstFace + f], &faces[p.firstFace + f], sizeof(RTFaceRecord)) != 0)
                    {
                        ++changes.facesChanged;
                    }
                }
            }
        }
        placed.emplace(keys[i], p);
    }
    for (const auto& entry : s.placed)
    {
        changes.instancesRemoved += placed.count(entry.first) ? 0U : 1U;
    }
    s.placed = std::move(placed);

    // The whole face table when any record differs or the count changed; else the scene keeps the one it has
    if (faces.size() != s.faces.size() ||
        (!faces.empty() && memcmp(faces.data(), s.faces.data(), faces.size() * sizeof(RTFaceRecord)) != 0))
    {
        s.faces = faces;
        changes.faceRecords = std::as_bytes(std::span<const RTFaceRecord>(s.faces));
    }

    s.instances = desc.instances;
    s.records.resize(placed_records.size() * sizeof(RTInstanceRecord));
    if (!placed_records.empty())
    {
        memcpy(s.records.data(), placed_records.data(), s.records.size());
    }
    s.infos = frame.infos();
    s.keys = keys;
    s.phantom = frame.phantomInstance();
    instances = s.instances;
    records = s.records;
    applyMutation(s, instances, records);
    // What the depth check left out is in no ray's way: its instances keep their place and index, with no mask
    U32 masked = 0;
    for (size_t i = 0; !s.checkLeftOut.empty() && i < instances.size() && i < s.keys.size(); ++i)
    {
        if (s.checkLeftOut.count(s.keys[i].first))
        {
            instances[i].mask = 0;
            ++masked;
        }
    }
    changes.instancesLeftOut = masked;
    s.textures.refs(textures);
    return true;
}

bool Capture::leaveOutObject(U32 index, std::string& what)
{
    Store& s = *mStore;
    what = describeInstance(index);
    if (index >= s.keys.size() || s.keys[index].first.isNull())
    {
        return false; // the terrain, the particles or the test box: placed for all, or none of an object's own
    }
    if (!s.checkLeftOut.insert(s.keys[index].first).second)
    {
        return false;
    }
    if (index < s.infos.size() && s.infos[index].kind == INFO_AVATAR)
    {
        ++s.checkLeftOutAvatars;
        s.checkLeftOutSelf = s.checkLeftOutSelf || s.infos[index].self;
    }
    return true;
}

bool Capture::isLeftOut(U32 index) const
{
    const Store& s = *mStore;
    return index < s.keys.size() && s.keys[index].first.notNull() && s.checkLeftOut.count(s.keys[index].first) != 0;
}

U32 Capture::leftOutCount() const
{
    return U32(mStore->checkLeftOut.size());
}

U32 Capture::leftOutAvatarCount(bool& self) const
{
    self = mStore->checkLeftOutSelf;
    return mStore->checkLeftOutAvatars;
}

const CaptureCounts& Capture::counts() const
{
    return mStore->counts;
}

U32 Capture::unoccludeTraced() const
{
    const LLViewerCamera::eCameraID camera_id = LLViewerCamera::sCurCameraID;
    LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD; // the occlusion state is the world camera's
    U32 cleared = 0;
    auto clear_up = [&cleared](LLSpatialGroup* group)
    {
        // an occluded node hides its whole branch from the cull: every node up to the root is cleared
        for (; group && !group->isDead(); group = group->getParent())
        {
            if (group->isOcclusionState(LLSpatialGroup::OCCLUDED))
            {
                group->clearOcclusionState(LLSpatialGroup::OCCLUDED);
                ++cleared;
            }
        }
    };
    for (const Store::Traced& t : mStore->traced)
    {
        LLDrawable* drawable = t.object.notNull() && !t.object->isDead() ? t.object->mDrawable.get() : nullptr;
        if (!drawable)
        {
            continue;
        }
        clear_up(drawable->getSpatialGroup());
        LLDrawable* root = drawable->getRoot();
        if (LLSpatialBridge* bridge = root ? root->getSpatialBridge() : nullptr)
        {
            clear_up(bridge->getSpatialGroup());
        }
    }
    LLViewerCamera::sCurCameraID = camera_id;
    return cleared;
}

std::string Capture::geometryChanges(bool& found) const
{
    U32 changed = 0, moved = 0;
    std::string first, first_moved;
    for (const Store::Traced& t : mStore->traced)
    {
        LLVOVolume* object = t.object.notNull() && !t.object->isDead() && t.object->getPCode() == LL_PCODE_VOLUME
                             ? static_cast<LLVOVolume*>(t.object.get()) : nullptr;
        LLDrawable* drawable = object ? object->mDrawable.get() : nullptr;
        if (drawable && object->getRegion())
        {
            // placed elsewhere than captured: the frames' instances are the capture's
            F32 now_columns[12];
            rigidToAgent(object, drawable, modelNow(drawable), now_columns);
            F32 most = 0.f;
            for (int i = 0; i < 12; ++i)
            {
                most = llmax(most, std::fabs(now_columns[i] - t.columns[i]));
            }
            if (most > 1.0e-3f && ++moved <= 5)
            {
                first_moved += llformat("%s%s by %.3f", first_moved.empty() ? "" : "; ",
                                        t.object->getID().asString().c_str(), most);
            }
        }
        const LLVolume* now = object ? object->getVolume() : nullptr;
        S32 vertices = 0;
        for (S32 i = 0; now && i < now->getNumVolumeFaces(); ++i)
        {
            vertices += now->getVolumeFace(i).mNumVertices;
        }
        if (now == t.volume && vertices == t.vertices)
        {
            continue;
        }
        if (++changed <= 5)
        {
            first += llformat("%s%s level %d -> %d, %d -> %d vertices%s", first.empty() ? "" : "; ",
                              t.object->getID().asString().c_str(), t.lod, object ? object->getLOD() : -1, t.vertices,
                              vertices, now == t.volume ? " (same volume)" : "");
        }
    }
    found = changed > 0 || moved > 0;
    return llformat("%u of %u rigid objects traced are drawn from other geometry than captured", changed,
                    U32(mStore->traced.size())) + (first.empty() ? std::string() : ": " + first) +
           llformat("; %u placed elsewhere than captured", moved) +
           (first_moved.empty() ? std::string() : ": " + first_moved);
}

U64 Capture::cpuBytes() const
{
    return storeBytes(*mStore);
}

U32 Capture::avatarsCaptured() const
{
    return mStore->avatars;
}

std::vector<AvatarCost> Capture::avatarCosts() const
{
    return mStore->avatarCosts;
}

std::vector<LeftOutAvatar> Capture::leftOutAvatars() const
{
    return mStore->leftOut;
}

namespace
{
    /// The counts line's ending for the terrain: how many shaded regions have terrain materials, and why the others
    /// are not shaded.
    std::string terrainNotes(const CaptureCounts& c)
    {
        std::string out = c.terrainPbr > 0 ? llformat(", %u of them with terrain materials", c.terrainPbr) : std::string();
        const U32 known = c.terrainLeftOut + c.terrainPbrLeftOut + c.terrainPaintMap;
        const U32 unshaded = c.terrainRegions > c.terrainShaded ? c.terrainRegions - c.terrainShaded : 0;
        const U32 other = unshaded > known ? unshaded - known : 0;
        std::string why;
        const auto add = [&why](U32 n, const char* reason)
        {
            if (n > 0)
            {
                why += llformat("%s%s %u", why.empty() ? "" : ", ", reason, n);
            }
        };
        add(c.terrainLeftOut, "terrain shading left out (LuminousRTLeaveOut 1)");
        add(c.terrainPbrLeftOut, "PBR terrain left out (LuminousRTLeaveOut 128)");
        add(c.terrainPaintMap, "PBR terrain with a paint map");
        add(other, "no regular terrain grid");
        return why.empty() ? out : out + " (not shaded: " + why + ")";
    }
}

std::string Capture::countsLine() const
{
    const CaptureCounts& c = mStore->counts;
    static const char* const names[NOT_TRACED_REASONS] = { "impostor", "system body", "tree", "grass", "HUD", "particles",
                                                           "loading", "avatar limit", "unposed", "bad geometry",
                                                           "glTF scene", "stale" };
    std::string by;
    for (U32 i = 0; i < NOT_TRACED_REASONS; ++i)
    {
        if (c.drawnNotTracedBy[i] > 0)
        {
            by += llformat("%s%s %u", by.empty() ? "" : ", ", names[i], c.drawnNotTracedBy[i]);
        }
    }
    return llformat("faces drawn %u, traced %u (%u of parts moving within their linkset), drawn not traced %u (%s), "
                    "traced not drawn %u; shapes %u, shape parts %u, "
                    "copies %u, avatars whole %u, left out %u, terrain regions %u; triangles %llu unique, %llu placed; "
                    "capture %llu MB on the CPU",
                    c.facesDrawn, c.facesTraced, c.movingParts, c.drawnNotTraced, by.empty() ? "none" : by.c_str(), c.tracedNotDrawn,
                    c.shapes, c.shapeParts, c.copies, c.avatarsWhole, c.avatarsLeftOut, c.terrainRegions,
                    (unsigned long long)c.uniqueTriangles, (unsigned long long)c.placedTriangles,
                    (unsigned long long)(c.cpuBytes >> 20)) +
           llformat("; lights %u (%u projectors, %u forward, %u left out), grid %u cells, %u entries; masked or blended "
                    "textures read on the GPU %u, not read %u, faces made opaque %u",
                    c.lights, c.projectors, c.forwardLights, c.lightsLeftOut, c.lightCells, c.lightEntries, c.alphaRead,
                    c.alphaUnread, c.markedOpaque) +
           llformat("; plants: trees %u, grass %u; particle groups %u; classic bodies %u; terrain shaded %u of %u regions",
                    c.trees, c.grassPatches, c.particleGroups, c.classicAvatars, c.terrainShaded, c.terrainRegions) +
           terrainNotes(c);
}

std::vector<SceneBuffer> Capture::sceneBuffers() const
{
    const Lights& l = mStore->lights;
    return { { RT_SLOT_LIGHTS, std::as_bytes(std::span<const RTLight>(l.lights)) },
             { RT_SLOT_LIGHT_GRID, std::span<const std::byte>(l.grid) },
             { RT_SLOT_PROJECTORS, std::as_bytes(std::span<const RTProjector>(l.projectors)) } };
}

U32 Capture::lightCount() const
{
    return U32(mStore->lights.lights.size());
}

U32 Capture::forwardLights() const
{
    return mStore->lights.forward;
}

std::string Capture::describeInstance(U32 index) const
{
    const Store& s = *mStore;
    if (index >= s.instances.size())
    {
        return llformat("instance %u (none: %u captured)", index, U32(s.instances.size()));
    }
    const InstanceInfo info = index < s.infos.size() ? s.infos[index] : InstanceInfo();
    static const char* const kinds[] = { "object", "avatar", "animated object", "terrain", "test box", "Linden tree",
                                         "grass", "particles" };
    std::string line = llformat("instance %u, %s", index, info.kind < 8 ? kinds[info.kind] : "?");
    if (info.self)
    {
        line += " (own)";
    }
    if (info.id.notNull())
    {
        line += " " + info.id.asString();
    }
    if (!info.name.empty())
    {
        line += " \"" + info.name + "\"";
    }
    if (info.kind == INFO_TERRAIN || info.kind == INFO_PHANTOM || info.kind == INFO_PARTICLES)
    {
        return line;
    }
    const Instance& instance = s.instances[index];
    const LLVector3 agent = info.hasPosition ? info.positionAgent
                          : LLVector3(instance.columns[9], instance.columns[10], instance.columns[11]) + s.origin;
    LLViewerRegion* region = LLWorld::getInstance()->getRegionFromPosAgent(agent);
    if (region)
    {
        const LLVector3 local = agent - region->getOriginAgent();
        line += llformat(" at %s (%.1f, %.1f, %.1f)", region->getName().c_str(), local.mV[VX], local.mV[VY], local.mV[VZ]);
    }
    else
    {
        line += llformat(" at agent (%.1f, %.1f, %.1f)", agent.mV[VX], agent.mV[VY], agent.mV[VZ]);
    }
    return line;
}
}
