 /**
 * @file llviewerjointmesh.cpp
 * @brief Implementation of LLViewerJointMesh class
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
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

//-----------------------------------------------------------------------------
// Header Files
//-----------------------------------------------------------------------------
#include "llviewerprecompiledheaders.h"

#include "llfasttimer.h"
#include "llrender.h"

#include "llapr.h"
#include "llbox.h"
#include "lldrawable.h"
#include "lldrawpoolavatar.h"
#include "lldrawpoolbump.h"
#include "lldynamictexture.h"
#include "llface.h"
#include "llglheaders.h"
#include "llviewertexlayer.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llviewertexturelist.h"
#include "llviewerjointmesh.h"
#include "llvoavatar.h"
#include "llsky.h"
#include "pipeline.h"
#include "llviewershadermgr.h"
#include "llmath.h"
#include "v4math.h"
#include "m3math.h"
#include "m4math.h"
#include "llmatrix4a.h"
#include "llperfstats.h"
#include <atomic>

#if !LL_DARWIN && !LL_LINUX
extern PFNGLWEIGHTPOINTERARBPROC glWeightPointerARB;
extern PFNGLWEIGHTFVARBPROC glWeightfvARB;
extern PFNGLVERTEXBLENDARBPROC glVertexBlendARB;
#endif

//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------
// LLViewerJointMesh
//-----------------------------------------------------------------------------
//-----------------------------------------------------------------------------


//-----------------------------------------------------------------------------
// LLViewerJointMesh()
//-----------------------------------------------------------------------------
LLViewerJointMesh::LLViewerJointMesh()
    :
    LLAvatarJointMesh()
{
}


//-----------------------------------------------------------------------------
// ~LLViewerJointMesh()
// Class Destructor
//-----------------------------------------------------------------------------
LLViewerJointMesh::~LLViewerJointMesh()
{
}

const S32 NUM_AXES = 3;

// register layoud
// rotation X 0-n
// rotation Y 0-n
// rotation Z 0-n
// pivot parent 0-n -- child = n+1

static LLMatrix4    gJointMatUnaligned[LL_CHARACTER_MAX_JOINTS_PER_MESH];
static LLMatrix3    gJointRotUnaligned[LL_CHARACTER_MAX_JOINTS_PER_MESH];
static LLVector4    gJointPivot[LL_CHARACTER_MAX_JOINTS_PER_MESH];

//-----------------------------------------------------------------------------
// uploadJointMatrices()
//-----------------------------------------------------------------------------
void LLViewerJointMesh::uploadJointMatrices()
{
    S32 joint_num;
    LLPolyMesh *reference_mesh = mMesh->getReferenceMesh();

    //calculate joint matrices
    size_t num_joints = llmin(reference_mesh->mJointRenderData.size(), LL_CHARACTER_MAX_JOINTS_PER_MESH);
    for (joint_num = 0; joint_num < num_joints; joint_num++)
    {
        LLMatrix4 joint_mat = *reference_mesh->mJointRenderData[joint_num]->mWorldMatrix;

        joint_mat *= LLDrawPoolAvatar::getModelView();
        gJointMatUnaligned[joint_num] = joint_mat;
        gJointRotUnaligned[joint_num] = joint_mat.getMat3();
    }

    bool last_pivot_uploaded{ false };
    S32 j = 0;

    //upload joint pivots
    for (joint_num = 0; joint_num < reference_mesh->mJointRenderData.size(); joint_num++)
    {
        LLSkinJoint *sj = reference_mesh->mJointRenderData[joint_num]->mSkinJoint;
        if (sj)
        {
            if (!last_pivot_uploaded)
            {
                LLVector4 parent_pivot(sj->mRootToParentJointSkinOffset);
                parent_pivot.mV[VW] = 0.f;
                gJointPivot[j++] = parent_pivot;
                if (j >= LL_CHARACTER_MAX_JOINTS_PER_MESH)
                {
                    break;
                }
            }

            LLVector4 child_pivot(sj->mRootToJointSkinOffset);
            child_pivot.mV[VW] = 0.f;

            gJointPivot[j++] = child_pivot;
            if (j >= LL_CHARACTER_MAX_JOINTS_PER_MESH)
            {
                break;
            }

            last_pivot_uploaded = true;
        }
        else
        {
            last_pivot_uploaded = false;
        }
    }

    //add pivot point into transform
    for (S32 i = 0; i < j; i++)
    {
        LLVector3 pivot;
        pivot = LLVector3(gJointPivot[i]);
        pivot = pivot * gJointRotUnaligned[i];
        gJointMatUnaligned[i].translate(pivot);
    }

    // upload matrices
        GLfloat mat[45*4];
        memset(mat, 0, sizeof(GLfloat)*45*4);

        for (joint_num = 0; joint_num < num_joints; joint_num++)
        {
            gJointMatUnaligned[joint_num].transpose();

            for (S32 axis = 0; axis < NUM_AXES; axis++)
            {
                F32* vector = gJointMatUnaligned[joint_num].mMatrix[axis];
                U32 offset = LL_CHARACTER_MAX_JOINTS_PER_MESH*axis+joint_num;
                memcpy(mat+offset*4, vector, sizeof(GLfloat)*4);
            }
        }
        stop_glerror();
        if (LLGLSLShader::sCurBoundShaderPtr)
        {
            LLGLSLShader::sCurBoundShaderPtr->uniform4fv(LLViewerShaderMgr::AVATAR_MATRIX, 45, mat);
        }
        stop_glerror();
}

// <Luminous>
//-----------------------------------------------------------------------------
// luminousMotionDraw()
// What drawShape draws of this mesh, with drawShape's checks of whether it draws.
//-----------------------------------------------------------------------------
bool LLViewerJointMesh::luminousMotionDraw(LuminousMotionDraw& draw)
{
    if (!mValid || !mMesh || !mFace || !mVisible || !mFace->getVertexBuffer() || mMesh->getNumFaces() == 0
        || mMesh->mFaceVertexCount == 0)
    {
        return false;
    }
    draw.buffer = mFace->getVertexBuffer();
    draw.start = mMesh->mFaceVertexOffset;
    draw.end = draw.start + mMesh->mFaceVertexCount - 1;
    draw.count = mMesh->mFaceIndexCount;
    draw.offset = mMesh->mFaceIndexOffset;
    draw.skinned = mMesh->hasWeights();
    return true;
}

//-----------------------------------------------------------------------------
// luminousDrawnTexture()
// The texture drawShape binds for this mesh, by drawShape's own choice.
//-----------------------------------------------------------------------------
LLGLTexture* LLViewerJointMesh::luminousDrawnTexture(bool& composite) const
{
    composite = false;
    if (mTestImage)
    {
        return nullptr;
    }
    LLViewerTexLayerSet* layerset = dynamic_cast<LLViewerTexLayerSet*>(mLayerSet);
    if (layerset)
    {
        if (layerset->hasComposite())
        {
            composite = true;
            return layerset->getViewerComposite();
        }
        return nullptr;
    }
    return mTexture.get();
}

//-----------------------------------------------------------------------------
// luminousJointMatrices()
// uploadJointMatrices' matrices without the view: each joint's world matrix (the agent frame) with its pivot
// added through its rotation, transposed into the same layout.
//-----------------------------------------------------------------------------
void LLViewerJointMesh::luminousJointMatrices(F32 matrices[LUMINOUS_JOINT_FLOATS])
{
    memset(matrices, 0, sizeof(F32) * LUMINOUS_JOINT_FLOATS);
    LLPolyMesh* reference_mesh = mMesh ? mMesh->getReferenceMesh() : nullptr;
    if (!reference_mesh)
    {
        return;
    }

    LLMatrix4 joint_mats[LL_CHARACTER_MAX_JOINTS_PER_MESH];
    const size_t num_joints = llmin(reference_mesh->mJointRenderData.size(), (size_t)LL_CHARACTER_MAX_JOINTS_PER_MESH);
    for (size_t joint_num = 0; joint_num < num_joints; joint_num++)
    {
        joint_mats[joint_num] = *reference_mesh->mJointRenderData[joint_num]->mWorldMatrix;
    }

    // the pivots in uploadJointMatrices' order: a chain's parent pivot before its first joint's
    LLVector4 pivots[LL_CHARACTER_MAX_JOINTS_PER_MESH];
    bool last_pivot_uploaded = false;
    S32 j = 0;
    for (size_t joint_num = 0; joint_num < reference_mesh->mJointRenderData.size(); joint_num++)
    {
        LLSkinJoint* sj = reference_mesh->mJointRenderData[joint_num]->mSkinJoint;
        if (sj)
        {
            if (!last_pivot_uploaded)
            {
                LLVector4 parent_pivot(sj->mRootToParentJointSkinOffset);
                parent_pivot.mV[VW] = 0.f;
                pivots[j++] = parent_pivot;
                if (j >= LL_CHARACTER_MAX_JOINTS_PER_MESH)
                {
                    break;
                }
            }

            LLVector4 child_pivot(sj->mRootToJointSkinOffset);
            child_pivot.mV[VW] = 0.f;
            pivots[j++] = child_pivot;
            if (j >= LL_CHARACTER_MAX_JOINTS_PER_MESH)
            {
                break;
            }

            last_pivot_uploaded = true;
        }
        else
        {
            last_pivot_uploaded = false;
        }
    }

    // a pivot past the mesh's joints goes to a matrix that is not given
    const S32 pivoted = llmin(j, (S32)num_joints);
    for (S32 i = 0; i < pivoted; i++)
    {
        LLVector3 pivot = LLVector3(pivots[i]) * joint_mats[i].getMat3();
        joint_mats[i].translate(pivot);
    }

    for (size_t joint_num = 0; joint_num < num_joints; joint_num++)
    {
        joint_mats[joint_num].transpose();
        for (S32 axis = 0; axis < NUM_AXES; axis++)
        {
            const U32 offset = LL_CHARACTER_MAX_JOINTS_PER_MESH * axis + (U32)joint_num;
            memcpy(matrices + offset * 4, joint_mats[joint_num].mMatrix[axis], sizeof(F32) * 4);
        }
    }
}

//-----------------------------------------------------------------------------
// luminousPose()
// The drawn mesh posed as the avatar programs pose it (skinned) or as drawShape places it (rigid).
//-----------------------------------------------------------------------------
bool LLViewerJointMesh::luminousPose(const F32 matrices[LUMINOUS_JOINT_FLOATS], std::vector<LLVector4a>& positions,
                                     std::vector<LLVector4a>& normals, std::vector<LLVector2>& tex_coords,
                                     std::vector<U16>& indices, LLColor4& colour)
{
    LuminousMotionDraw draw;
    if (!luminousMotionDraw(draw))
    {
        return false;
    }
    const bool skinned = draw.skinned;

    // The vertices drawShape draws: its face's buffer as updateFaceData filled it (the buffer's CPU copy), else the
    // poly mesh updateFaceData copies from. Positions and normals are four floats a vertex in both.
    U32 vertices = 0;
    const F32* coords = nullptr;
    const F32* mesh_normals = nullptr;
    const LLVector2* uvs = nullptr;
    const F32* weights = nullptr;
    const LLVertexBuffer* buffer = draw.buffer;
    if (buffer && buffer->getMappedData() && buffer->getMappedIndices() &&
        buffer->hasDataType(LLVertexBuffer::TYPE_VERTEX) && buffer->hasDataType(LLVertexBuffer::TYPE_NORMAL) &&
        buffer->hasDataType(LLVertexBuffer::TYPE_TEXCOORD0) &&
        (!skinned || buffer->hasDataType(LLVertexBuffer::TYPE_WEIGHT)) && draw.end < buffer->getNumVerts() &&
        draw.offset + draw.count <= buffer->getNumIndices() &&
        buffer->getIndicesSize() >= buffer->getNumIndices() * sizeof(U16))
    {
        vertices = draw.end - draw.start + 1;
        if (vertices > 65536 || draw.count < 3)
        {
            return false;
        }
        const U8* data = buffer->getMappedData();
        coords = reinterpret_cast<const F32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_VERTEX)) + size_t(draw.start) * 4;
        mesh_normals = reinterpret_cast<const F32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_NORMAL)) + size_t(draw.start) * 4;
        uvs = reinterpret_cast<const LLVector2*>(data + buffer->getOffset(LLVertexBuffer::TYPE_TEXCOORD0)) + draw.start;
        if (skinned)
        {
            weights = reinterpret_cast<const F32*>(data + buffer->getOffset(LLVertexBuffer::TYPE_WEIGHT)) + draw.start;
        }
        const U16* drawn = reinterpret_cast<const U16*>(buffer->getMappedIndices()) + draw.offset;
        indices.resize(size_t(draw.count / 3) * 3);
        for (size_t k = 0; k < indices.size(); ++k)
        {
            const U32 index = drawn[k];
            if (index < draw.start || index > draw.end)
            {
                return false;
            }
            indices[k] = U16(index - draw.start);
        }
    }
    else
    {
        vertices = mMesh->getNumVertices();
        const S32 faces = mMesh->getNumFaces();
        const LLPolyFace* poly_faces = mMesh->getFaces();
        coords = mMesh->getCoords() ? mMesh->getCoords()->getF32ptr() : nullptr;
        mesh_normals = mMesh->getNormals() ? mMesh->getNormals()->getF32ptr() : nullptr;
        uvs = mMesh->getTexCoords();
        weights = skinned ? mMesh->getWeights() : nullptr;
        if (vertices == 0 || vertices > 65536 || faces <= 0 || !poly_faces)
        {
            return false;
        }
        indices.resize(size_t(faces) * 3);
        for (S32 f = 0; f < faces; ++f)
        {
            for (S32 c = 0; c < 3; ++c)
            {
                const S32 index = poly_faces[f][c];
                if (index < 0 || U32(index) >= vertices)
                {
                    return false;
                }
                indices[size_t(f) * 3 + c] = U16(index);
            }
        }
    }
    if (!coords || !mesh_normals || !uvs || (skinned && !weights))
    {
        return false;
    }

    positions.resize(vertices);
    normals.resize(vertices);
    tex_coords.assign(uvs, uvs + vertices);
    if (skinned)
    {
        // avatarSkinV: rows i, i + 15 and i + 30 of joint floor(w), mixed toward the next joint's by fract(w)
        constexpr S32 last = LL_CHARACTER_MAX_JOINTS_PER_MESH - 1;
        for (U32 v = 0; v < vertices; ++v)
        {
            const F32 w = weights[v];
            const F32 whole = floorf(w);
            const S32 i = llclamp(S32(whole), 0, last);
            const S32 next = llmin(i + 1, last);
            const F32 x = w - whole;
            const F32* p = coords + size_t(v) * 4;
            const F32* n = mesh_normals + size_t(v) * 4;
            F32 pos[3];
            F32 nor[3];
            for (U32 axis = 0; axis < 3; ++axis)
            {
                const F32* a = matrices + (LL_CHARACTER_MAX_JOINTS_PER_MESH * axis + U32(i)) * 4;
                const F32* b = matrices + (LL_CHARACTER_MAX_JOINTS_PER_MESH * axis + U32(next)) * 4;
                F32 row[4];
                for (U32 c = 0; c < 4; ++c)
                {
                    row[c] = a[c] + (b[c] - a[c]) * x;
                }
                pos[axis] = row[0] * p[0] + row[1] * p[1] + row[2] * p[2] + row[3];
                nor[axis] = row[0] * n[0] + row[1] * n[1] + row[2] * n[2];
            }
            positions[v].set(pos[0], pos[1], pos[2], 0.f);
            normals[v].set(nor[0], nor[1], nor[2], 0.f);
            normals[v].normalize3fast();
        }
    }
    else
    {
        const LLMatrix4 joint_to_world = getWorldMatrix();
        const LLMatrix3 rotation = joint_to_world.getMat3();
        for (U32 v = 0; v < vertices; ++v)
        {
            const LLVector3 p = LLVector3(coords + size_t(v) * 4) * joint_to_world;
            LLVector3 n = LLVector3(mesh_normals + size_t(v) * 4) * rotation;
            n.normVec();
            positions[v].set(p.mV[VX], p.mV[VY], p.mV[VZ], 0.f);
            normals[v].set(n.mV[VX], n.mV[VY], n.mV[VZ], 0.f);
        }
    }
    colour = mColor;
    return true;
}
// </Luminous>

//--------------------------------------------------------------------
// DrawElementsBLEND and utility code
//--------------------------------------------------------------------

// compare_int is used by the qsort function to sort the index array
int compare_int(const void *a, const void *b)
{
    if (*(U32*)a < *(U32*)b)
    {
        return -1;
    }
    else if (*(U32*)a > *(U32*)b)
    {
        return 1;
    }
    else return 0;
}

//--------------------------------------------------------------------
// LLViewerJointMesh::drawShape()
//--------------------------------------------------------------------
U32 LLViewerJointMesh::drawShape( F32 pixelArea, bool first_pass, bool is_dummy)
{
    LL_PROFILE_ZONE_SCOPED;
    if (!mValid || !mMesh || !mFace || !mVisible ||
        !mFace->getVertexBuffer() ||
        mMesh->getNumFaces() == 0 ||
        mMesh->mFaceVertexCount == 0 ||
        LLGLSLShader::sCurBoundShaderPtr == NULL)
    {
        return 0;
    }

    U32 triangle_count = 0;

    S32 diffuse_channel = LLDrawPoolAvatar::sDiffuseChannel;

    stop_glerror();

    //----------------------------------------------------------------
    // setup current color
    //----------------------------------------------------------------
    if (is_dummy)
        gGL.diffuseColor4fv(LLVOAvatar::getDummyColor().mV);
    else
        gGL.diffuseColor4fv(mColor.mV);

    stop_glerror();

    LLGLSSpecular specular(LLColor4(1.f,1.f,1.f,1.f), 0.f);

    //----------------------------------------------------------------
    // setup current texture
    //----------------------------------------------------------------
    llassert( !(mTexture.notNull() && mLayerSet) );  // mutually exclusive

    LLViewerTexLayerSet *layerset = dynamic_cast<LLViewerTexLayerSet*>(mLayerSet);
    if (mTestImage) // [Viewer Lab]
    {
        // [Viewer Lab] Coverage marker, once per session
        static std::atomic<bool> sReached{ false };
        if (!sReached.exchange(true))
        {
            LL_INFOS("RHI") << "Facade site reached: llviewerjointmesh.cpp:drawShape" << LL_ENDL;
        }
        gGL.getTexUnit(diffuse_channel)->bindTexture(LLTexUnit::TT_TEXTURE, mTestImage); // [Viewer Lab] the image's own binding

        if (mIsTransparent)
        {
            gGL.diffuseColor4f(1.f, 1.f, 1.f, 1.f);
        }
        else
        {
            gGL.diffuseColor4f(0.7f, 0.6f, 0.3f, 1.f);
        }
    }
    else if( !is_dummy && layerset )
    {
        if( layerset->hasComposite() )
        {
            gGL.getTexUnit(diffuse_channel)->bind(layerset->getViewerComposite());
        }
        else
        {
            gGL.getTexUnit(diffuse_channel)->bind(LLViewerTextureManager::getFetchedTexture(IMG_DEFAULT));
        }
    }
    else if ( !is_dummy && mTexture.notNull() )
    {
        gGL.getTexUnit(diffuse_channel)->bind(mTexture);
    }
    else
    {
        gGL.getTexUnit(diffuse_channel)->bind(LLViewerTextureManager::getFetchedTexture(IMG_DEFAULT));
    }

    U32 start = mMesh->mFaceVertexOffset;
    U32 end = start + mMesh->mFaceVertexCount - 1;
    U32 count = mMesh->mFaceIndexCount;
    U32 offset = mMesh->mFaceIndexOffset;

    LLVertexBuffer* buff = mFace->getVertexBuffer();

    if (mMesh->hasWeights())
    {
        if (first_pass)
        {
            uploadJointMatrices();
        }

        buff->setBuffer();
        buff->drawRange(LLRender::TRIANGLES, start, end, count, offset);
    }
    else
    {
        gGL.pushMatrix();
        LLMatrix4 jointToWorld = getWorldMatrix();
        gGL.multMatrix((GLfloat*)jointToWorld.mMatrix);
        buff->setBuffer();
        buff->drawRange(LLRender::TRIANGLES, start, end, count, offset);
        gGL.popMatrix();
    }
    gPipeline.addTrianglesDrawn(count);

    triangle_count += count;

    return triangle_count;
}

//-----------------------------------------------------------------------------
// updateFaceSizes()
//-----------------------------------------------------------------------------
void LLViewerJointMesh::updateFaceSizes(U32 &num_vertices, U32& num_indices, F32 pixel_area)
{
    //bump num_vertices to next multiple of 4
    num_vertices = (num_vertices + 0x3) & ~0x3;

    // Do a pre-alloc pass to determine sizes of data.
    if (mMesh && mValid)
    {
        mMesh->mFaceVertexOffset = num_vertices;
        mMesh->mFaceVertexCount = mMesh->getNumVertices();
        mMesh->mFaceIndexOffset = num_indices;
        mMesh->mFaceIndexCount = mMesh->getSharedData()->mNumTriangleIndices;

        mMesh->getReferenceMesh()->mCurVertexCount = mMesh->mFaceVertexCount;

        num_vertices += mMesh->getNumVertices();
        num_indices += mMesh->mFaceIndexCount;
    }
}

//-----------------------------------------------------------------------------
// updateFaceData()
//-----------------------------------------------------------------------------

void LLViewerJointMesh::updateFaceData(LLFace *face, F32 pixel_area, bool damp_wind, bool terse_update)
{
    //IF THIS FUNCTION BREAKS, SEE LLPOLYMESH CONSTRUCTOR AND CHECK ALIGNMENT OF INPUT ARRAYS

    mFace = face;

    if (!mFace->getVertexBuffer())
    {
        return;
    }

    LL_PROFILE_ZONE_SCOPED;

    LLStrider<LLVector3> verticesp;
    LLStrider<LLVector3> normalsp;
    LLStrider<LLVector2> tex_coordsp;
    LLStrider<F32>       vertex_weightsp;
    // <FS:Ansariel> Vectorized Weight4Strider and ClothWeightStrider by Drake Arconis
    //LLStrider<LLVector4> clothing_weightsp;
    LLStrider<LLVector4a> clothing_weightsp;
    LLStrider<U16> indicesp;

    // Copy data into the faces from the polymesh data.
    if (mMesh && mValid)
    {
        const U32 num_verts = mMesh->getNumVertices();

        if (num_verts)
        {
            face->getVertexBuffer()->getIndexStrider(indicesp);
            face->getGeometryAvatar(verticesp, normalsp, tex_coordsp, vertex_weightsp, clothing_weightsp);

            verticesp += mMesh->mFaceVertexOffset;
            normalsp += mMesh->mFaceVertexOffset;

            F32* v = (F32*) verticesp.get();
            F32* n = (F32*) normalsp.get();

            U32 words = num_verts*4;

            LLVector4a::memcpyNonAliased16(v, (F32*) mMesh->getCoords(), words*sizeof(F32));
            LLVector4a::memcpyNonAliased16(n, (F32*) mMesh->getNormals(), words*sizeof(F32));


            if (!terse_update)
            {
                vertex_weightsp += mMesh->mFaceVertexOffset;
                clothing_weightsp += mMesh->mFaceVertexOffset;
                tex_coordsp += mMesh->mFaceVertexOffset;

                F32* tc = (F32*) tex_coordsp.get();
                F32* vw = (F32*) vertex_weightsp.get();
                F32* cw = (F32*) clothing_weightsp.get();

                //S32 tc_size = (num_verts*2*sizeof(F32)+0xF) & ~0xF;
                //LLVector4a::memcpyNonAliased16(tc, (F32*) mMesh->getTexCoords(), tc_size);
                //S32 vw_size = (num_verts*sizeof(F32)+0xF) & ~0xF;
                //LLVector4a::memcpyNonAliased16(vw, (F32*) mMesh->getWeights(), vw_size);

                // Both allocated in LLPolyMeshSharedData::allocateVertexData(unsigned int)

                memcpy(tc, mMesh->getTexCoords(), num_verts*2*sizeof(F32) );
                memcpy(vw, mMesh->getWeights(), num_verts*sizeof(F32) );

                LLVector4a::memcpyNonAliased16(cw, (F32*) mMesh->getClothingWeights(), num_verts*4*sizeof(F32));
            }

            const U32 idx_count = mMesh->getNumFaces()*3;

            indicesp += mMesh->mFaceIndexOffset;

            U16* __restrict idx = indicesp.get();
            S32* __restrict src_idx = (S32*) mMesh->getFaces();

            const S32 offset = (S32) mMesh->mFaceVertexOffset;

            for (U32 i = 0; i < idx_count; ++i)
            {
                *(idx++) = *(src_idx++)+offset;
            }
        }
    }
}



//-----------------------------------------------------------------------------
// updateLOD()
//-----------------------------------------------------------------------------
bool LLViewerJointMesh::updateLOD(F32 pixel_area, bool activate)
{
    bool valid = mValid;
    setValid(activate, true);
    return (valid != activate);
}

void LLViewerJointMesh::updateJointGeometry()
{
}

void LLViewerJointMesh::dump()
{
    if (mValid)
    {
        LL_INFOS() << "Usable LOD " << mName << LL_ENDL;
    }
}

// End
