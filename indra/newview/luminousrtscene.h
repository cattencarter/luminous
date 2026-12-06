/**
 * @file luminousrtscene.h
 * @brief Traced reflections: the scene captured for ray tracing as the raster draws it, its layout into
 * acceleration structures, and the counts that say how far the two agree.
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

#ifndef LUMINOUS_RT_SCENE_H
#define LUMINOUS_RT_SCENE_H

#include "stdtypes.h"
#include "lluuid.h"
#include "v3math.h"
#include "llvector4a.h"
#include "llrhiraytrace.h"

#include "app_settings/shaders/metal/luminous/rt/rtshared.h"

#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

class LLViewerTexture;
class LLVolumeFace;

// A face is traced if and only if the raster gives it a pass, with that pass's alpha mode and cutoff. Avatars and
// animated objects are posed on the CPU into at most four structures each (one a kind), whole or not at all; the
// terrain is a blocker that gives no answer. Main thread only; the capture reads the viewer's objects and keeps
// what it points into alive until freeGeometry().
namespace LuminousRT
{
/// The highest alpha (0-255) of a classic part's bake this viewer made, noted by the bake's texture id where it is
/// made; the capture reads it before the fetched texture's pixels. Main thread only.
void noteBakeAlpha(const LLUUID& id, U8 most);
/// The bake noted under `from` is the grid's texture `to` (its id on upload).
void noteBakeRenamed(const LLUUID& from, const LLUUID& to);
/// True while traced reflections can be used: only then is a bake's alpha read and noted.
bool bakeNotesWanted();
/// The option was switched on: where this viewer bakes, its own avatar's bakes are made again to be noted.
void askOwnBakes();
/// A bake was made while its alpha could not be noted (the option off): the next switch-on asks for a rebake.
void noteBakeMissed();
/// True while a drawn classic part of an avatar within the reach has a bake that is not on the GPU yet or not read
/// yet, or while the own avatar's rebake has not come back; `which` names them. False with the option off.
bool bakesPending(std::string& which);
/// The wait's tick: one Tracer::alphaRanges call for the drawn classic parts' bakes not read yet. Nothing with the
/// option off or before the kernels are ready.
void readBakes();

struct CaptureLimits { F32 reach = 128.f; F32 terrainReach = 0.f /* draw distance */; U32 avatarsMax = 0;
                       bool quiet = false; /* a trial capture: none of the capture's own log lines */ };
struct CaptureCounts
{
    U32 facesDrawn = 0, facesTraced = 0, drawnNotTraced = 0, tracedNotDrawn = 0; // both should be 0 but limits
    U32 movingParts = 0;                             // traced faces of parts that move within their linkset
    std::array<U32, 16> drawnNotTracedBy{};          // reason codes: impostor, system body, tree, grass, HUD, ...
    U32 shapes = 0, shapeParts = 0, copies = 0, avatarsWhole = 0, avatarsLeftOut = 0, terrainRegions = 0;
    U64 uniqueTriangles = 0, placedTriangles = 0, cpuBytes = 0;
    U32 lights = 0, projectors = 0, forwardLights = 0, lightsLeftOut = 0, lightCells = 0, lightEntries = 0;
    U32 alphaRead = 0, alphaUnread = 0, markedOpaque = 0; // masked and blended faces' textures; faces made opaque
    U32 objectsInReach = 0;                          // the viewer's objects within the reach
    U32 objectsWaiting = 0;                          // of them: not drawable yet, geometry loading, or no drawn face
    U32 trees = 0, grassPatches = 0, particleGroups = 0, classicAvatars = 0, terrainShaded = 0;
    U32 terrainPbr = 0;          // of the shaded regions: drawn with terrain materials
    U32 terrainLeftOut = 0;      // regions not shaded: terrain shading left out (LuminousRTLeaveOut 1)
    U32 terrainPbrLeftOut = 0;   // regions not shaded: terrain materials left out (LuminousRTLeaveOut 128)
    U32 terrainPaintMap = 0;     // regions not shaded: terrain materials mixed by a paint map
};

/// A scene-owned buffer for Scene::setBuffer: its slot (RT_SLOT_LIGHTS, RT_SLOT_LIGHT_GRID, RT_SLOT_PROJECTORS) and
/// bytes, valid while the capture lives.
struct SceneBuffer { U32 slot = 0; std::span<const std::byte> bytes; };

/// What changed since the frame before, found by the signatures kept per shape part (volume, level of detail, face
/// set, planar scale, kind, vertex buffer identity and vertex count) and per instance (transform, face records'
/// material and texture table entries, mask), and for each avatar its pose. Filled by Capture::frameUpdate; the
/// pointers in meshes and faceRecords live until the next frameUpdate or freeGeometry.
struct FrameChanges
{
    std::vector<LL::RHI::RayTrace::MeshUpdate> meshes; ///< for Scene::updateMeshes, in index order, appends last
    std::span<const std::byte> faceRecords;  ///< RTFaceRecord x faceCount, the whole table; empty: unchanged
    U32 shapesRebuilt = 0;    ///< shape parts rebuilt or appended (a new level of detail, new geometry, an object
                              ///< that appeared)
    U32 avatarsReposed = 0;   ///< avatars and animated objects posed again (refitted, or rebuilt when their faces
                              ///< changed)
    U32 avatarsAdded = 0, avatarsRemoved = 0;
    U32 instancesMoved = 0, instancesAdded = 0, instancesRemoved = 0;
    U32 facesChanged = 0;     ///< face records rewritten: a material, colour or texture changed
    U32 instancesLeftOut = 0; ///< instances with no mask: their objects were left out by the depth check
    bool any() const { return !meshes.empty() || !faceRecords.empty() || instancesMoved || instancesAdded ||
                              instancesRemoved; }
};

/// An avatar captured whole, nearest first: what it takes, so that the avatars that fit can be counted from one
/// capture and one estimate.
struct AvatarCost
{
    U32 owner = 0;               ///< as CapturedAvatar::owner
    F32 distance = 0.f;
    std::vector<U32> meshes;     ///< its meshes in desc().meshes (Estimate::meshBytes gives their bytes)
    U64 cpuBytes = 0;            ///< the capture's CPU bytes it holds
};

/// An avatar left out of the traced scene, for the note the user reads.
struct LeftOutAvatar
{
    std::string name;            ///< as the viewer shows it; empty when not known yet
    LLUUID id;
    U32 reason = 0;              ///< NOT_TRACED_IMPOSTOR, NOT_TRACED_SYSTEM_BODY, NOT_TRACED_LOADING or
                                 ///< NOT_TRACED_AVATAR_LIMIT
    std::string parts;           ///< NOT_TRACED_SYSTEM_BODY (a classic part that cannot be posed, or LuminousRTLeaveOut
                                 ///< 4), and NOT_TRACED_LOADING where a classic part's bake is still loading: the classic
                                 ///< parts shown in a user's words ("system body", "system head", "system eyes", "system
                                 ///< hair", "system skirt"), comma-separated; else empty
    F32 distance = 0.f;
    bool self = false;           ///< the own avatar
    bool animated = false;       ///< an animated object
    bool arrived = false;        ///< NOT_TRACED_AVATAR_LIMIT in a traced frame: it came within the reach or finished
                                 ///< loading after the capture, past the count of avatars the capture held
};

/// The reason codes of CaptureCounts::drawnNotTracedBy.
enum NotTraced : U32
{
    NOT_TRACED_IMPOSTOR = 0,    ///< an avatar drawn as an impostor: left out whole
    NOT_TRACED_SYSTEM_BODY = 1, ///< an avatar with a classic part showing that cannot be posed (or all classic parts
                                ///< left out by LuminousRTLeaveOut 4): left out whole
    NOT_TRACED_TREE = 2,        ///< Linden trees (objects)
    NOT_TRACED_GRASS = 3,       ///< Linden grass (objects)
    NOT_TRACED_HUD = 4,         ///< HUD attachments
    NOT_TRACED_PARTICLE = 5,    ///< particle groups (objects)
    NOT_TRACED_LOADING = 6,     ///< an avatar with a mesh or skin still loading: left out whole
    NOT_TRACED_AVATAR_LIMIT = 7,///< an avatar past the count the memory allows
    NOT_TRACED_UNPOSED = 8,     ///< a skinned face without weights or joints to pose it by
    NOT_TRACED_BAD_GEOMETRY = 9,///< indices past the face's vertices, or a transform that is no number
    NOT_TRACED_GLTF_SCENE = 10, ///< an object drawn from a glTF scene asset
    NOT_TRACED_STALE = 11,      ///< a face whose pass belongs to geometry the raster has not rebuilt
    NOT_TRACED_REASONS = 12,
};

/// One face as the raster draws it, classified, in its object's space.
struct CapturedFace
{
    const void* volume = nullptr;          ///< the volume drawn (one a shape and level of detail)
    S32 lod = 0;
    S32 volumeFace = 0;                    ///< the volume face, which is also the texture entry
    const LLVolumeFace* source = nullptr;  ///< object-space positions, normals, UVs and indices
    U64 objectKey = 0;                     ///< the faces of one copy share it
    LLUUID objectId;                       ///< the object drawn, for the log
    F32 objectToAgent[12] = {};            ///< column-major 4x3, as the raster's model matrix times its volume's
    bool planar = false;                   ///< planar texture coordinates, computed with the object's scale
    F32 planarScale[3] = { 1.f, 1.f, 1.f };
    U32 kind = RT_KIND_SOLID;              ///< RT_KIND_*
    LL::RHI::RayTrace::Alpha alpha = LL::RHI::RayTrace::Alpha::Opaque;
    RTFaceRecord record{};                 ///< texture slots filled by the layout
    LLViewerTexture* textures[4] = {};     ///< per RT_ROLE_*; null takes the role's stand-in
    bool deforms = false;                  ///< its volume's vertices change in place from frame to frame (flexible)
};

/// One face of an avatar or animated object, posed, in scene space (agent space less the origin).
struct CapturedAvatarFace
{
    std::vector<LLVector4a> positions;
    std::vector<LLVector4a> normals;
    std::vector<U16> indices;
    std::vector<RTTriangle> triangles;     ///< UVs as RTTriangle wants them; face numbers set by the layout
    U32 kind = RT_KIND_SOLID;
    LL::RHI::RayTrace::Alpha alpha = LL::RHI::RayTrace::Alpha::Opaque;
    RTFaceRecord record{};
    LLViewerTexture* textures[4] = {};
    std::string note;                      ///< what the face is, for the capture's face list in the log
    U64 source = 0;                        ///< its object and volume face: the order of an avatar's faces, the same
                                           ///< from frame to frame, and what a refit must find again
};

/// An avatar or an animated object's control avatar, whole.
struct CapturedAvatar
{
    U32 owner = 0;                         ///< 1-based number, as RTInstanceRecord::owner
    F32 distance = 0.f;
    bool rigged = false;
    bool self = false;                     ///< the own avatar
    bool animated = false;                 ///< an animated object's control avatar
    LLUUID id;                             ///< the avatar's (or the animated object's) id, for the log
    std::string name;                      ///< the avatar's name when known
    LLVector3 positionAgent;
    std::vector<CapturedAvatarFace> faces;
};

/// One region's ground, in scene space.
struct CapturedTerrain
{
    std::vector<LLVector4a> positions;
    std::vector<U32> indices;
    std::vector<RTTriangle> triangles;
    std::vector<LLVector4a> normals;       ///< per position, scene space
    RTFaceRecord record{};                 ///< texture slots filled by the layout
    LLViewerTexture* textures[5] = {};     ///< detail 0-3, the alpha ramp
    bool pbr = false;                      ///< RT_FACE_TERRAIN_PBR: materials below
    std::array<RTFaceRecord, 4> materials{};  ///< the instance's faces 1-4, texture slots filled by the layout
    std::array<std::array<LLViewerTexture*, 4>, 4> materialTextures{}; ///< per material, per RT_ROLE_*
};

/// A face the raster draws from its own vertex buffer (Linden trees, grass, particles), copied into scene space.
/// Filled by luminousrtdrawn.cpp; placed by the layout under an identity instance.
struct DrawnMesh
{
    enum class Source : U8 { Tree, Grass, Particles };
    Source source = Source::Tree;
    U64 key = 0;                           ///< stable per tree object or grass draw range; particles 0
    U64 contentKey = 0;                    ///< changes whenever the copied vertices may differ
    LLUUID objectId;                       ///< for the log; null for a partition's batch
    std::vector<LLVector4a> positions;     ///< scene space
    std::vector<LLVector4a> normals;       ///< scene space, normalised
    std::vector<U32> colours;              ///< RGBA8 as the buffer holds them
    std::vector<U16> indices;              ///< into positions
    std::vector<RTTriangle> triangles;     ///< corner UVs, face 0, number with density bits
    U32 kind = RT_KIND_SOLID;              ///< RT_KIND_*
    LL::RHI::RayTrace::Alpha alpha = LL::RHI::RayTrace::Alpha::Masked;
    RTFaceRecord record{};                 ///< complete but for the texture slots
    LLViewerTexture* textures[4] = {};     ///< per RT_ROLE_*
    std::string note;                      ///< for the capture's face list
};

class SceneLayout   // how captured faces become structures and instances; the kernels do not depend on it
{
public:
    virtual ~SceneLayout() = default;
    virtual void addFace(const struct CapturedFace& face) = 0;    // after classification
    virtual void addAvatar(const struct CapturedAvatar& avatar) = 0;
    virtual void addTerrain(const struct CapturedTerrain& region) = 0;
    virtual void addDrawn(const DrawnMesh& mesh) = 0;
    virtual void emit(LL::RHI::RayTrace::SceneDesc& desc, std::vector<LL::RHI::RayTrace::TextureRef>& textures) = 0;
};

/// The shape layout: one structure a shape part (volume, level of detail, face set, planar scale; one part a kind),
/// placed by instances; each avatar its own structures, one a kind, under an identity instance.
std::unique_ptr<SceneLayout> makeShapeLayout(const LLVector3& origin_agent);

class Capture
{
public:
    Capture();
    ~Capture();
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    bool capture(const LLVector3& origin_agent, const CaptureLimits& limits, std::string& why); // CPU only
    const LL::RHI::RayTrace::SceneDesc& desc() const;  // pointers into Capture's storage, valid until freeGeometry()
    void freeGeometry();                               // after Tracer::build returned: the build's geometry goes; the
                                                       // signatures and what posing needs stay
    /// Per traced frame, after the raster drew it: the scene within the capture's reach and limits as the raster
    /// draws this frame (transforms, levels of detail, materials and textures, poses), compared with the signatures
    /// kept and then kept anew. instances, records and textures: the whole lists for Scene::setInstances and
    /// setTextures (descriptor i is instances[i]; describeInstance follows the new order). changes: what
    /// Scene::updateMeshes must do first. Objects gone are left out; objects that appeared within the reach are
    /// added by the capture's rules; an avatar that appears is added whole if the avatar limit allows. false with
    /// why: nothing usable (the scene then fails this render).
    bool frameUpdate(std::vector<LL::RHI::RayTrace::Instance>& instances, std::vector<std::byte>& records,
                     std::vector<LL::RHI::RayTrace::TextureRef>& textures, FrameChanges& changes, std::string& why);
    const CaptureCounts& counts() const;
    U64 cpuBytes() const;                              // every CPU byte the capture holds now, exact
    /// The avatars captured whole, nearest first.
    std::vector<AvatarCost> avatarCosts() const;
    /// The avatars left out of this capture, nearest first (an impostor, classic parts shown, still loading, past the
    /// avatar limit); the own avatar included.
    std::vector<LeftOutAvatar> leftOutAvatars() const;

    /// The counts on one line, for the log.
    std::string countsLine() const;
    /// The rigid objects whose volume (level of detail, shape) is no longer the one captured, on one line.
    std::string geometryChanges(bool& found) const; // found: anything differs
    /// Marks the spatial groups that hold the traced rigid objects, their linksets' bridges and the octree nodes
    /// above them not occluded for the world camera; returns how many were marked occluded. A render's frames read
    /// the occlusion state and never update it, so a group the live view last found occluded, or last saw before it
    /// left the view, would stay out of the render (and of its margin) though the capture, which ignores occlusion,
    /// traced it.
    U32 unoccludeTraced() const;
    /// The avatars captured whole, nearest first: the count a smaller avatarsMax can keep.
    U32 avatarsCaptured() const;

    /// The local lights' table, grid and projectors, for Scene::setBuffer once a render after the scene is built.
    std::vector<SceneBuffer> sceneBuffers() const;
    U32 lightCount() const;    ///< RTLight entries
    U32 forwardLights() const; ///< of them flagged RT_LIGHT_FORWARD: the first ones, as a forward pass takes them
    /// One line naming instance `index` (its descriptor index): what it is, its id and name when known, and its
    /// region and position, for the depth check's culprit.
    std::string describeInstance(U32 index) const;
    /// The object (or avatar) of instance `index` of the last frame left out of the rays' scene for the rest of the
    /// render: from the next frameUpdate every instance of it has no mask, so no ray meets it; indices and records
    /// stay. false: the terrain, the particles or the test box (they belong to no one object), or already left out.
    /// what: describeInstance(index).
    bool leaveOutObject(U32 index, std::string& what);
    bool isLeftOut(U32 index) const; ///< the object (or avatar) of instance `index` is one leaveOutObject took
    U32 leftOutCount() const;  ///< the objects and avatars leaveOutObject took
    /// Of leftOutCount(), the avatars (an animated object counts as an object); self: the own avatar is among them.
    U32 leftOutAvatarCount(bool& self) const;

    struct Store;
private:
    std::unique_ptr<Store> mStore;
};
}

#endif // LUMINOUS_RT_SCENE_H
