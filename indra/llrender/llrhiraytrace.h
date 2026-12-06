/**
 * @file llrhiraytrace.h
 * @brief Ray tracing on the Metal backend: acceleration structures of a captured scene, kernels with intersection
 * functions, and batches traced on a queue of the tracer's own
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

#ifndef LL_LLRHIRAYTRACE_H
#define LL_LLRHIRAYTRACE_H

#include "llrhi.h"

#include <cstddef>
#include <cstdlib>
#include <cxxabi.h>
#include <exception>
#include <functional>
#include <span>
#include <string>
#include <typeinfo>
#include <vector>

// The tracer works on its own classic Metal command queue beside the viewer's Metal 4 queue. Once per traced frame
// the viewer's recorded work is sent and waited for on the CPU (handOff); then each batch is one command buffer of
// the tracer's queue, committed and waited for on the CPU, so no GPU waits for an event that may not come. The
// structures, records and tables of a render are one Scene; the kernels' library, pipelines and intersection
// function tables belong to the Tracer. No Objective-C type appears here: the Metal objects live behind these
// classes in llrhimetalraytrace-objc.mm. The GPU records are laid out in rt/rtshared.h of the native shaders.
// Main thread only, unless a line says otherwise; errors are false or null returns with a one-line reason.

namespace LL::RHI::RayTrace
{
constexpr U32 LAYOUT_VERSION = 5;          // == RT_LAYOUT_VERSION in rtshared.h; loadKernels refuses a mismatch
constexpr U32 TRIANGLE_DATA_BYTES = 32;    // RTTriangle: per-triangle data stored WITH each structure
constexpr U32 GEOMETRY_RECORD_BYTES = 64;  // RTGeometryRecord, written by the tracer (mirrored struct + static_asserts)
constexpr U32 MESH_RECORD_BYTES = 8;       // RTMeshRecord, written by the tracer
// Kernel buffer slots the tracer binds; the caller binds its own from SLOT_FIRST_CALLER up, except the scene buffers
// SLOT_SCENE_BUFFER_FIRST..SLOT_SCENE_BUFFER_LAST, which Scene::setBuffer fills and useScene binds (rtshared.h repeats
// the numbers).
constexpr U32 SLOT_FRAME = 0, SLOT_SCENE = 1, SLOT_ACCEL = 2, SLOT_FUNCTIONS = 3, SLOT_FIRST_CALLER = 4,
              SLOT_SCENE_BUFFER_FIRST = 9, SLOT_SCENE_BUFFER_LAST = 12, SLOT_LAST = 15;
constexpr U32 ALPHA_RANGE_SLOT = 4;        // the alpha-range kernel's two atomic words (min, max); its texture is slot 0
constexpr const char* ALPHA_RANGE_KERNEL = "luminous_rt_alpha_range"; // a KernelDesc of the set, not intersecting
constexpr U32 FUNCTION_SLOT_SCENE = 0;     // the intersection table's own buffer slot 0 holds the scene args
constexpr U32 FUNCTION_MASKED = 0, FUNCTION_BLENDED = 1; // table entries; a geometry's table offset picks one
constexpr U32 STANDIN_WHITE = 0, STANDIN_FLAT_NORMAL = 1, STANDIN_CLEAR = 2, FIRST_TEXTURE_SLOT = 3;

enum class Alpha : U8 { Opaque, Masked, Blended }; // Opaque: geometry opaque = YES, no function ever runs
enum class IndexType : U8 { U16, U32 };
enum class Standin : U8 { White, FlatNormal, Clear };

struct Geometry   // one face of a shape part or of an avatar. Pointers live until build().
{
    const F32* positions = nullptr; U32 positionStride = 16; U32 vertexCount = 0; // xyz, LLVector4a as is
    const F32* normals = nullptr;   // stride 16 or null
    const F32* tangents = nullptr;  // stride 16 (w = sign) or null
    const U8*  colors = nullptr;    // RGBA8 or null
    const void* indices = nullptr; IndexType indexType = IndexType::U16; U32 indexCount = 0;
    const void* triangleData = nullptr; // indexCount/3 records of TRIANGLE_DATA_BYTES, required
    Alpha alpha = Alpha::Opaque;
};
struct Mesh       // one primitive structure
{
    std::vector<Geometry> geometries;
    std::string label;
    bool refittable = false;         // posed again every frame (an avatar's or animated object's): built so it can be
                                     // refitted and kept uncompacted; estimate() counts it so
};
/// What Scene::updateMeshes does to one mesh between traced frames.
enum class MeshChange : U8
{
    Refit,    // a refittable mesh with the same geometries as built (count; each one's vertex count, index count,
              // index type, alpha and triangle data): new positions, normals and tangents copied in place, refitted
    Rebuild,  // new geometry for an existing mesh index: a new structure; the old one let go once it is built
    Append,   // a new mesh at the next index (the scene's mesh count, then one more for each append of the same call)
};
struct MeshUpdate
{
    U32 mesh = 0;                    // the mesh index (Append: the index it takes)
    MeshChange change = MeshChange::Rebuild;
    Mesh desc;                       // pointers live until updateMeshes returns
};
struct UpdateStats                   // what one updateMeshes call did; peakBytes: the most it held beside the scene
{ U32 refitted = 0, rebuilt = 0, appended = 0; U64 triangles = 0, peakBytes = 0; F64 gpuMs = 0, wallMs = 0; };
struct Instance   // per frame; descriptor i of the instance structure is instances[i], so instance_id == i
{
    U32 mesh = 0;                    // index into SceneDesc::meshes
    U8  mask = 0;                    // RT_MASK_* of rtshared.h
    bool doubleSided = false;        // -> MTLAccelerationStructureInstanceOptionDisableTriangleCulling
    bool flipFacing = false;         // -> ...TriangleFrontFacingWindingCounterClockwise. False for the viewer's instances:
                                     //    Metal judges facing in object space
    F32 columns[12];                 // column-major 4x3, scene space: columns 0-2 linear, column 3 translation
};
struct SceneDesc
{
    std::vector<Mesh> meshes;        // built once a render; Scene::updateMeshes changes only what moved since
    std::vector<Instance> instances; // the first frame's; replaced by Scene::setInstances each frame
    std::span<const std::byte> instanceRecords; // RTInstanceRecord x instances.size(), bytes as rtshared.h lays out
    std::span<const std::byte> faceRecords;     // RTFaceRecord x faceCount
};
struct TextureRef { Texture* texture = nullptr; Standin standin = Standin::White; }; // null -> its stand-in
struct Estimate   // peakBytes: the most build() is expected to hold at once (geometry copies, tables, uncompacted
{                 // structures of the batches, scratch, compacted copies). Metal sizes a refittable mesh's build
                  // scratch and triangle data in full only once it has its buffers: both are allowances a triangle
                  // here, and what compaction leaves is a share of each structure, so BuildStats::peakBytes of the
                  // same desc can pass it
    U64 builtBytes, compactedBytes, scratchPeakBytes, geometryBytes, tableBytes, peakBytes;
    U64 triangleDataBytes;           // of builtBytes: the refittable meshes' triangle data, which Metal's sizes of a
                                     // mesh described without its buffers leave out (TRIANGLE_DATA_BYTES a triangle)
    U64 marginBytes;                 // in peakBytes: the allowance a refittable triangle for the build scratch and
                                     // triangle data those sizes still leave out (measured, not a bound)
    std::vector<U64> meshBytes;      // per SceneDesc::meshes[i]: its structure as built (uncompacted) and its
                                     // geometry's copies, to count what leaving a mesh out saves
};
struct BuildLimits
{
    U64 scratchBytes = 256ull << 20; U64 batchTriangles = 2'000'000; U32 waitMs = 5000;
    bool testRefuseAllocation = false; // test: the first structure's allocation is taken as refused by Metal; build()
                                       // returns null with why, nothing left allocated
};
struct BuildStats  // what a build made; instancesMirrored: det < 0, counted, never flipped
{ U64 meshes, geometries, instances, triangles, placedTriangles, geometryBytes, builtBytes, structureBytes,
  peakBytes, tableBytes; U32 batches, heaps, texturesBound, texturesMissing, instancesMirrored;
  F64 copyMs, buildGpuMs, maxBatchGpuMs, wallMs;
  S64 triangleDataBytes; // the refittable meshes' structures as Metal sizes them with their buffers, less as it
                         // sizes them without (Estimate::triangleDataBytes measured)
  U64 scratchBytes; };   // the larger of the batches' build scratch and the instance structure's (as allocated)

/// The exception being handled, read inside any catch: its type's name (demangled) and, for a std::exception, its
/// what(). Read by the type's name, not by a typed catch: in a binary that holds a second copy of a standard
/// type's identity a typed catch misses the exceptions thrown with the other. memory: a std::bad_alloc (or
/// std::bad_array_new_length) or a std::length_error.
struct CurrentError
{
    std::string type;  // empty when no exception is being handled
    std::string what;
    bool memory = false;
    std::string text() const // "an exception of type T: what", or "an unknown error"
    {
        if (type.empty())
        {
            return "an unknown error";
        }
        return "an exception of type " + type + (what.empty() || what == type ? std::string() : ": " + what);
    }
};

inline CurrentError currentError()
{
    CurrentError error;
    const std::type_info* type = abi::__cxa_current_exception_type();
    if (!type)
    {
        return error;
    }
    int status = -1;
    char* demangled = abi::__cxa_demangle(type->name(), nullptr, nullptr, &status);
    error.type = status == 0 && demangled ? demangled : type->name();
    std::free(demangled);
    // the standard library's own namespace (std::__1::) read as std::
    for (std::string::size_type at; (at = error.type.find("std::__1::")) != std::string::npos;)
    {
        error.type.erase(at + 5, 5);
    }
    const std::string::size_type last = error.type.rfind("::");
    const std::string leaf = last == std::string::npos ? error.type : error.type.substr(last + 2);
    const bool standard = error.type.compare(0, 5, "std::") == 0;
    error.memory = standard && (leaf == "bad_alloc" || leaf == "bad_array_new_length" || leaf == "length_error");
    try
    {
        throw;
    }
    catch (const std::exception& e)
    {
        error.what = e.what();
        return error;
    }
    catch (...)
    {
    }
    // A standard type the typed catch missed: every one of these derives from std::exception alone, so the thrown
    // object is a std::exception at its own address
    static const char* const derived[] = { "exception", "bad_alloc", "bad_array_new_length", "bad_cast", "bad_typeid",
                                           "bad_exception", "bad_function_call", "bad_weak_ptr", "bad_optional_access",
                                           "bad_variant_access", "bad_any_cast", "logic_error", "domain_error",
                                           "invalid_argument", "length_error", "out_of_range", "future_error",
                                           "runtime_error", "range_error", "overflow_error", "underflow_error",
                                           "system_error", "regex_error", "format_error", "failure", "filesystem_error" };
    bool known = false;
    for (const char* name : derived)
    {
        known = known || leaf == name;
    }
    if (standard && known)
    {
        if (void* thrown = abi::__cxa_current_primary_exception())
        {
            error.what = static_cast<const std::exception*>(thrown)->what();
            abi::__cxa_decrement_exception_refcount(thrown);
        }
    }
    return error;
}
struct Addresses   // GPU addresses the caller writes into RTSceneArgs; valid until the Scene is released
{ U64 instances, geometries, meshes, faces, textures, textureInfo; U32 instanceCount, faceCount, textureCount,
  meshCount; };

class Scene : public Object
{
public:
    virtual const BuildStats& stats() const = 0;
    virtual U64 bytes() const = 0;                                    // GPU memory held now
    /// Per traced frame, before handOff and after any updateMeshes: copies the descriptors and records and builds the
    /// instance structure (own command buffer, CPU wait). Any count of instances (its buffers grow when the count
    /// passes what they hold); every Instance::mesh below the scene's mesh count, appended meshes included.
    virtual bool setInstances(std::span<const Instance> instances, std::span<const std::byte> records,
                              std::string& why) = 0;
    /// Between traced frames, before setInstances, nothing of the tracer's in flight: refits, rebuilds or appends the
    /// meshes named, in batches on the tracer's queue as build() does (between() runs between them; false from it
    /// ends the call), and replaces the face records (RTFaceRecord x count) when faceRecords is not empty (the table
    /// may grow). A mesh no instance uses keeps its structure until the scene is released. A rebuilt or appended mesh
    /// gets geometry buffers and a structure of its own, kept as built (not compacted); a Refit that does not match
    /// what was built is built again instead. Updates the geometry and mesh records and addresses(). False with why:
    /// the scene is unusable for this render.
    virtual bool updateMeshes(std::span<const MeshUpdate> updates, std::span<const std::byte> faceRecords,
                              const std::function<bool()>& between, UpdateStats& stats, std::string& why) = 0;
    /// Per traced frame: rewrites the 8-byte MTLResourceID table and the info words (RT_TEX_* flags from each
    /// texture's format). Slots 0-2 are the tracer's stand-ins; refs[i] lands in slot FIRST_TEXTURE_SLOT + i.
    virtual bool setTextures(std::span<const TextureRef> refs, std::string& why) = 0;
    /// The scene args bytes (RTSceneArgs) the caller writes each frame; they are copied to the buffer bound at kernel
    /// slot SLOT_SCENE and at every intersection table's slot FUNCTION_SLOT_SCENE.
    virtual bool setSceneArgs(std::span<const std::byte> args, std::string& why) = 0;
    /// A scene-owned shared buffer bound at `slot` (SLOT_SCENE_BUFFER_FIRST..SLOT_SCENE_BUFFER_LAST) in every dispatch
    /// with useScene, written now (nothing of the tracer's is in flight between submits); called once a render for
    /// lights, grid and projectors, every traced frame for the probe data. Grows when the bytes do; empty bytes leave
    /// a small zeroed buffer bound.
    virtual bool setBuffer(U32 slot, std::span<const std::byte> bytes, std::string& why) = 0;
    virtual Addresses addresses() const = 0;
};

struct KernelDesc { std::string function; bool intersects = false; DispatchSize threadsPerThreadgroup; };
struct KernelSet  // one library: the tracing and shading kernels plus the two intersection functions
{ NativeSource source; std::vector<KernelDesc> kernels; std::string maskedFunction, blendedFunction; U32 layoutVersion; };

struct TextureBinding { U32 slot; Texture* texture; Access access = Access::Read; };
struct BufferBinding  { U32 slot; Buffer* buffer; U64 offset = 0; Access access = Access::Read; };
struct Dispatch
{
    std::string kernel; DispatchSize grid; DispatchSize threadsPerGroup;
    std::span<const std::byte> frameConstants;           // copied to SLOT_FRAME (<= NATIVE_BYTES_MAX)
    std::vector<TextureBinding> textures;                 // slots 0-15, bound directly: any type (2D, cube array)
                                                          // and format (RG16F too) the kernel declares
    std::vector<BufferBinding> buffers;                   // slots SLOT_FIRST_CALLER..SLOT_LAST, non-dynamic buffers;
                                                          // with the scene not its scene buffer slots
    bool useScene = false;                                // binds SLOT_SCENE, SLOT_ACCEL, the scene buffers and the
                                                          // kernel's own table
};
struct BatchDesc { Scene* scene = nullptr; std::vector<Dispatch> dispatches; std::string label; U32 waitMs = 3000;
                   U32 spin = 0; /* test: turns of an idle loop a thread, into the frame constants' spin field */
                   bool testTimedOut = false; /* test: reported TimedOut without GPU work (the caller decides where) */
                   F64 testExtraMs = 0; /* test: added to the batch's GPU time, as if it had run that much longer */ };
enum class Status : U8 { Done, Overran, Failed, TimedOut, NoReport, Refused };
// slow: Done, but over the soft limit (kept; a list makes its next batch smaller and ends Overran at two in a row)
struct BatchReport { Status status = Status::Refused; bool slow = false; F64 gpuMs = 0, wallMs = 0;
                     std::string error; };
enum class Poll : U8 { Continue, Stop };
struct ListDesc   // a compact list traced in batches, the viewer polled between them
{
    U32 count = 0; U32 firstBatch = 32768; U32 maxBatch = 1u << 20; F32 targetMs = 75.f;
    std::function<BatchDesc(U32 first, U32 n)> make;     // the dispatches for entries [first, first + n)
    std::function<Poll()> poll;                           // called between batches, at least every 0.5 s
};
struct AlphaRange { U8 minAlpha = 255, maxAlpha = 0; bool valid = false; }; // valid: the GPU read it
struct ListResult { bool complete = false, stopped = false; Status worst = Status::Done; U32 done = 0, batches = 0;
                    U32 slow = 0; /* batches kept over the soft limit */
                    F64 gpuMs = 0, maxBatchMs = 0, wallMs = 0; std::string error; };

class Tracer : public Object
{
public:
    static bool supported(Device& device, std::string& why);   // Metal backend and supportsRaytracing
    static Ref<Tracer> create(Device& device);                 // null when not supported or no queue
    /// Returns at once: library (MTL4Compiler, the viewer's options), classic pipelines with linked functions and
    /// one intersection table per intersecting kernel (a table belongs to one pipeline) compile in the background.
    virtual bool loadKernels(const KernelSet& set, std::string& why) = 0;
    virtual CompileStatus kernelStatus() const = 0;            // Pending / Ready / Failed
    virtual std::string kernelLog() const = 0;
    virtual Estimate estimate(const SceneDesc& desc) const = 0; // sizes asked from Metal; builds nothing
    /// Blocks: copies, builds in batches (each its own command buffers, CPU waits), compacts, makes the tables.
    /// between() runs between batches (the viewer services its circuits there); false from it ends the build. Null
    /// with why.
    virtual Ref<Scene> build(const SceneDesc& desc, const BuildLimits& limits, const std::function<bool()>& between,
                             std::string& why) = 0;
    /// Once per traced frame, no pass open: sends what the viewer recorded and waits on the CPU (device's limit).
    virtual bool handOff(std::string& why) = 0;
    virtual BatchReport submit(const BatchDesc& batch) = 0;     // one command buffer: commit, CPU wait, status + GPU ms
    virtual ListResult traceList(const ListDesc& list) = 0;     // the loop: submit, poll, size the next batch
    /// Copies bytes of a buffer the RT queue wrote, once submit() returned Done (nothing in flight).
    virtual bool read(Buffer& buffer, U64 offset, std::span<std::byte> out) = 0;
    /// The lowest and highest alpha of each texture's level 0 as the GPU holds it, read by sampling (so BC7, BC5,
    /// sRGB and plain formats alike, with the texture's swizzle); one command buffer, CPU wait; needs kernelStatus()
    /// Ready and ALPHA_RANGE_KERNEL in the set. out (at least textures.size()) gets textures[i]'s range at i; a null,
    /// non-2D or memoryless texture stays !valid. Sends what the viewer recorded and waits for it first (as handOff),
    /// so call it with no pass open. False with why when the read could not run; nothing is in flight on return.
    virtual bool alphaRanges(std::span<Texture* const> textures, std::span<AlphaRange> out, std::string& why) = 0;
    virtual bool lost() const = 0;  // a TimedOut/NoReport happened: every later submit is Refused (session off)
    virtual U64 bytes() const = 0;  // pipelines, tables, stand-ins
    /// Scenes let go while a command buffer was still out leave once every command buffer has reported (the GPU has
    /// let go of them), a lost tracer's too; nothing while one is still out. Main thread.
    virtual void collect() = 0;
};
}

#endif // LL_LLRHIRAYTRACE_H
