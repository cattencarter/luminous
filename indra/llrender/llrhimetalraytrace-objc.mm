/**
 * @file llrhimetalraytrace-objc.mm
 * @brief The Metal backend's ray tracer (llrhiraytrace.h): structures, tables, kernels and batches on a classic queue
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

#include "llrhimetal-objc.h" // first: it settles BOOL

#include "llrhiraytrace.h"

#if LL_RHI_METAL

#include "llcontrol.h"
#include "llrhimetal.h"

// The records the kernels read, as the native shaders lay them out. This file writes three of them through copies of
// its own, which are checked against the shared header field by field below.
#include "../newview/app_settings/shaders/metal/luminous/rt/rtshared.h"

#include <unordered_set>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

extern LLControlGroup gSavedSettings;

// The tracer owns a classic MTLCommandQueue beside the viewer's Metal 4 queue. The viewer's residency set is on it from
// the tracer's creation (every world texture, the G-buffer and the pass's targets are admitted to that set when they
// are made), and each scene has one set of its own on it, which holds what the kernels reach only through addresses
// and resource IDs: the geometry arenas, the structures' heaps, the records, the texture table, the scene arguments,
// the scene buffers, the stand-ins and the intersection function tables. Both sets are committed before each command
// buffer. Textures a dispatch binds directly (the probes' cube arrays, the BRDF table) are made resident by the
// encoder and are in the viewer's set besides, as every texture of the device is from its creation. Every
// command buffer is committed and waited for on the CPU before the next is made, so nothing of the tracer's is on the
// GPU while the CPU writes the buffers the kernels read, and no GPU work waits for an event that may not come.

namespace LL::RHI::RayTrace
{
namespace
{
typedef id<MTLAccelerationStructure> IdMTLAccelerationStructure API_AVAILABLE(macos(26.0));
typedef id<MTLHeap> IdMTLHeap API_AVAILABLE(macos(26.0));
typedef id<MTLIntersectionFunctionTable> IdMTLIntersectionFunctionTable API_AVAILABLE(macos(26.0));
typedef id<MTLFunction> IdMTLFunction API_AVAILABLE(macos(26.0));
typedef id<MTLComputeCommandEncoder> IdMTLComputeCommandEncoder API_AVAILABLE(macos(26.0));
typedef id<MTLAccelerationStructureCommandEncoder> IdMTLStructureEncoder API_AVAILABLE(macos(26.0));

using Clock = std::chrono::steady_clock;

// The three records this file writes, as rtshared.h lays them out.
struct GeometryRecord
{
    U64 indices = 0;
    U64 positions = 0;
    U64 normals = 0;
    U64 tangents = 0;
    U64 colors = 0;
    U64 triangles = 0;
    U32 vertexCount = 0;
    U32 triangleCount = 0;
    U32 flags = 0; ///< GEOMETRY_INDEX32
    U32 pad = 0;
};
struct MeshRecord
{
    U32 firstGeometry = 0;
    U32 geometryCount = 0;
};
struct SceneArgs
{
    U64 instances = 0;
    U64 geometries = 0;
    U64 meshes = 0;
    U64 faces = 0;
    U64 textures = 0;
    U64 textureInfo = 0;
    U32 instanceCount = 0;
    U32 faceCount = 0;
    U32 textureCount = 0;
    U32 meshCount = 0;
    U32 candidateCap = 0;
    U32 frameKey = 0;
    U32 flags = 0;
    U32 layoutVersion = 0;
    F32 reserved[4] = { 0.f, 0.f, 0.f, 0.f };
};
constexpr U32 GEOMETRY_INDEX32 = 1;
constexpr U64 INSTANCE_RECORD_BYTES = 128;
constexpr U64 FACE_RECORD_BYTES = 256;
constexpr U64 SCENE_ARGS_BYTES = 96;
constexpr size_t SPIN_OFFSET = offsetof(RTFrameConstants, spin);

static_assert(sizeof(GeometryRecord) == GEOMETRY_RECORD_BYTES && sizeof(RTGeometryRecord) == GEOMETRY_RECORD_BYTES);
static_assert(offsetof(GeometryRecord, indices) == offsetof(RTGeometryRecord, indices) &&
              offsetof(GeometryRecord, positions) == offsetof(RTGeometryRecord, positions) &&
              offsetof(GeometryRecord, normals) == offsetof(RTGeometryRecord, normals) &&
              offsetof(GeometryRecord, tangents) == offsetof(RTGeometryRecord, tangents) &&
              offsetof(GeometryRecord, colors) == offsetof(RTGeometryRecord, colors) &&
              offsetof(GeometryRecord, triangles) == offsetof(RTGeometryRecord, triangles) &&
              offsetof(GeometryRecord, vertexCount) == offsetof(RTGeometryRecord, vertexCount) &&
              offsetof(GeometryRecord, triangleCount) == offsetof(RTGeometryRecord, triangleCount) &&
              offsetof(GeometryRecord, flags) == offsetof(RTGeometryRecord, flags));
static_assert(sizeof(MeshRecord) == MESH_RECORD_BYTES && sizeof(RTMeshRecord) == MESH_RECORD_BYTES);
static_assert(offsetof(MeshRecord, firstGeometry) == offsetof(RTMeshRecord, firstGeometry) &&
              offsetof(MeshRecord, geometryCount) == offsetof(RTMeshRecord, geometryCount));
static_assert(sizeof(SceneArgs) == SCENE_ARGS_BYTES && sizeof(RTSceneArgs) == SCENE_ARGS_BYTES);
static_assert(offsetof(SceneArgs, instances) == offsetof(RTSceneArgs, instances) &&
              offsetof(SceneArgs, geometries) == offsetof(RTSceneArgs, geometries) &&
              offsetof(SceneArgs, meshes) == offsetof(RTSceneArgs, meshes) &&
              offsetof(SceneArgs, faces) == offsetof(RTSceneArgs, faces) &&
              offsetof(SceneArgs, textures) == offsetof(RTSceneArgs, textures) &&
              offsetof(SceneArgs, textureInfo) == offsetof(RTSceneArgs, textureInfo) &&
              offsetof(SceneArgs, instanceCount) == offsetof(RTSceneArgs, instanceCount) &&
              offsetof(SceneArgs, faceCount) == offsetof(RTSceneArgs, faceCount) &&
              offsetof(SceneArgs, textureCount) == offsetof(RTSceneArgs, textureCount) &&
              offsetof(SceneArgs, meshCount) == offsetof(RTSceneArgs, meshCount) &&
              offsetof(SceneArgs, candidateCap) == offsetof(RTSceneArgs, candidateCap) &&
              offsetof(SceneArgs, frameKey) == offsetof(RTSceneArgs, frameKey) &&
              offsetof(SceneArgs, flags) == offsetof(RTSceneArgs, flags) &&
              offsetof(SceneArgs, layoutVersion) == offsetof(RTSceneArgs, layoutVersion));
static_assert(GEOMETRY_INDEX32 == RT_GEOMETRY_INDEX32);
static_assert(sizeof(RTInstanceRecord) == INSTANCE_RECORD_BYTES && sizeof(RTFaceRecord) == FACE_RECORD_BYTES);
static_assert(sizeof(RTTriangle) == TRIANGLE_DATA_BYTES && sizeof(RTTexture) == 8); // an MTLResourceID
static_assert(LAYOUT_VERSION == RT_LAYOUT_VERSION);
static_assert(SLOT_FRAME == RT_SLOT_FRAME && SLOT_SCENE == RT_SLOT_SCENE && SLOT_ACCEL == RT_SLOT_ACCEL &&
              SLOT_FUNCTIONS == RT_SLOT_FUNCTIONS);
static_assert(FUNCTION_SLOT_SCENE == RT_FUNCTION_SLOT_SCENE && FUNCTION_MASKED == RT_FUNCTION_MASKED &&
              FUNCTION_BLENDED == RT_FUNCTION_BLENDED);
static_assert(STANDIN_WHITE == RT_STANDIN_WHITE && STANDIN_FLAT_NORMAL == RT_STANDIN_FLAT_NORMAL &&
              STANDIN_CLEAR == RT_STANDIN_CLEAR);
static_assert(SPIN_OFFSET % 4 == 0 && SPIN_OFFSET == 172);
static_assert(SLOT_SCENE_BUFFER_FIRST == RT_SLOT_LIGHTS && SLOT_SCENE_BUFFER_FIRST + 1 == RT_SLOT_LIGHT_GRID &&
              SLOT_SCENE_BUFFER_FIRST + 2 == RT_SLOT_PROJECTORS && SLOT_SCENE_BUFFER_LAST == RT_SLOT_PROBES &&
              SLOT_LAST == RT_SLOT_LAST && ALPHA_RANGE_SLOT >= SLOT_FIRST_CALLER);
constexpr U32 SCENE_BUFFER_COUNT = SLOT_SCENE_BUFFER_LAST - SLOT_SCENE_BUFFER_FIRST + 1;
constexpr U64 SCENE_BUFFER_MIN_BYTES = 256; ///< a scene buffer given no bytes still holds a zeroed header's worth

/// A batch that finished over SLOW_MS of GPU time keeps its result (one slow batch is most often the GPU busy with
/// other work for a moment); a list's next batch is then sized from it. Two in a row in one list, or one over
/// OVERRAN_MS, end the render's tracing (Overran), far below the viewer's own wait for a batch (BatchDesc::waitMs).
constexpr F64 SLOW_MS = 400.0;
constexpr F64 OVERRAN_MS = 1000.0;
constexpr U32 SLOW_IN_A_ROW = 2;
constexpr F64 BATCH_MAX_MS = 100.0;  ///< the most GPU time a batch is sized for
constexpr F64 GROW = 4.0;            ///< the most a batch grows over the one before it
constexpr U32 POLL_MS = 500;         ///< the caller's poll comes at least this often during a list
constexpr U32 SLICE_MS = 100;        ///< a wait's slice between polls
constexpr U32 FRAME_WAIT_MS = 3000;  ///< the per-frame instance structure's build
constexpr U32 ALPHA_WAIT_MS = 3000;  ///< one command buffer of alpha reads
constexpr U64 ALPHA_BATCH_TEXELS = 256ull << 20; ///< the texels one command buffer of alpha reads covers at most
constexpr U64 ARENA_BYTES = 64ull << 20;       ///< one geometry buffer, unless a stream needs more
constexpr U64 BATCH_HEAP_BYTES = 512ull << 20; ///< the structures one build batch holds before compaction
constexpr U64 HEAP_SLACK = 64ull << 10;
constexpr U64 CONSTANTS_ALIGN = 256;
constexpr U64 CONSTANTS_MIN_BYTES = 64ull << 10;
/// The estimate's share of a primitive structure that compaction leaves (measured 0.44 opaque, 0.54 with triangle
/// data), on the high side.
constexpr F64 COMPACTED_SHARE = 0.6;
/// The estimate's allowance a refittable triangle at the build's peak, beside its triangle data: Metal's sizes of a
/// refittable mesh described without its buffers leave out part of its build scratch and of the triangle data it
/// stores, which Metal gives only once the mesh has its buffers (scenes measured 11 to 17 bytes of scratch a triangle
/// over the size without them, and up to 1 byte of triangle data over TRIANGLE_DATA_BYTES). An allowance from
/// measurements, not a bound.
constexpr U64 REFIT_MARGIN_BYTES = 24;
constexpr U32 TEST_BUILD = 1;  ///< LuminousRTTestFail: the build fails before any GPU work

F64 msSince(Clock::time_point since)
{
    return std::chrono::duration<F64, std::milli>(Clock::now() - since).count();
}

U64 alignUp(U64 value, U64 alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

U32 testFailure()
{
    static LLCachedControl<U32> mode(gSavedSettings, "LuminousRTTestFail", 0);
    return mode;
}

/// The worse of two statuses: Done, Overran, Refused, Failed, NoReport, TimedOut.
Status worse(Status a, Status b)
{
    const auto rank = [](Status status)
    {
        switch (status)
        {
            case Status::Done: return 0;
            case Status::Overran: return 1;
            case Status::Refused: return 2;
            case Status::Failed: return 3;
            case Status::NoReport: return 4;
            case Status::TimedOut: return 5;
        }
        return 5;
    };
    return rank(a) >= rank(b) ? a : b;
}

// Reports ------------------------------------------------------------------------------------------------------

/// What a classic command buffer's completed handler writes.
struct Report
{
    bool done = false;
    MTLCommandBufferStatus status = MTLCommandBufferStatusNotEnqueued;
    F64 start = 0.0; ///< GPUStartTime and GPUEndTime, host seconds, the clock of Metal 4's feedback
    F64 end = 0.0;
    bool timeout = false;     ///< the watchdog's error (metalErrorIsTimeout)
    bool losesDevice = false; ///< metalErrorLosesDevice
    std::string error;
};

/// What the handlers and the waiting thread share. A handler holds this and its report, never the tracer.
struct Reports
{
    std::mutex mutex;
    std::condition_variable changed;
    U32 inFlight = 0; ///< committed command buffers whose handler has not run
};

F64 gpuMsOf(const Report& report)
{
    return report.start > 0.0 && report.end > report.start ? (report.end - report.start) * 1000.0 : 0.0;
}

U32 inFlight(Reports& reports)
{
    std::lock_guard<std::mutex> lock(reports.mutex);
    return reports.inFlight;
}

/// A copy of the report once the handler has written it; false after ms without one.
bool awaitReport(Reports& reports, const std::shared_ptr<Report>& report, U32 ms, Report& out)
{
    std::unique_lock<std::mutex> lock(reports.mutex);
    if (!reports.changed.wait_for(lock, std::chrono::milliseconds(ms), [&report]() { return report->done; }))
    {
        return false;
    }
    out = *report;
    return true;
}

/// As awaitReport, in slices, with during() called at least every POLL_MS while it waits.
bool awaitSliced(Reports& reports, const std::shared_ptr<Report>& report, U32 ms, const std::function<void()>& during,
                 Report& out)
{
    const Clock::time_point began = Clock::now();
    Clock::time_point polled = began;
    while (true)
    {
        const F64 left = F64(ms) - msSince(began);
        if (left <= 0.0)
        {
            return awaitReport(reports, report, 0, out);
        }
        if (awaitReport(reports, report, U32(std::clamp(left, 1.0, F64(SLICE_MS))), out))
        {
            return true;
        }
        if (during && msSince(polled) >= F64(POLL_MS))
        {
            during();
            polled = Clock::now();
        }
    }
}

API_AVAILABLE(macos(26.0))
std::string errorText(NSError* error)
{
    if (!error)
    {
        return "no error object";
    }
    std::string text = metalErrorName(error);
    if (error.localizedDescription)
    {
        text += std::string(": ") + error.localizedDescription.UTF8String;
    }
    // With MTLCommandBufferErrorOptionEncoderExecutionStatus each encoder says whether it faulted (MTLCommandBuffer.h).
    NSArray* infos = error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    if ([infos isKindOfClass:[NSArray class]])
    {
        for (id<MTLCommandBufferEncoderInfo> info in infos)
        {
            if (info.errorState == MTLCommandEncoderErrorStateFaulted)
            {
                text += std::string("; faulted in '") + (info.label ? info.label.UTF8String : "") + "'";
            }
        }
    }
    return text;
}

/// Where one geometry's streams are: for its triangle descriptor, for its geometry record, and for a refit, which
/// writes the streams again in place (the CPU's addresses; null for a stream the geometry does not have).
struct API_AVAILABLE(macos(26.0)) Placed
{
    IdMTLBuffer positions = nil;
    U64 positionOffset = 0;
    IdMTLBuffer indices = nil;
    U64 indexOffset = 0;
    IdMTLBuffer triangles = nil;
    U64 triangleOffset = 0;
    GeometryRecord record;
    Alpha alpha = Alpha::Opaque;
    std::byte* positionsCpu = nullptr;
    std::byte* normalsCpu = nullptr;
    std::byte* tangentsCpu = nullptr;
    std::byte* colorsCpu = nullptr;
    std::byte* indicesCpu = nullptr;
    std::byte* trianglesCpu = nullptr;
};

/// One mesh of a scene as it stands: where its geometry is, whether its structure can be refitted (built for it and
/// not compacted), and the geometry buffers of its own once an update placed it anew (the build's shared ones before).
struct API_AVAILABLE(macos(26.0)) MeshState
{
    std::vector<Placed> placed;
    std::vector<IdMTLBuffer> own;
    bool refittable = false;
};

// Cores --------------------------------------------------------------------------------------------------------

/// What a scene holds on the GPU. Metal's objects only, so its last holder may be a handler on Metal's thread.
struct API_AVAILABLE(macos(26.0)) SceneCore
{
    std::vector<IdMTLBuffer> arenas;                        ///< positions, normals, tangents, colours, indices, triangles
    std::vector<IdMTLHeap> heaps;                           ///< the primitive structures' memory
    std::vector<IdMTLAccelerationStructure> structures;     ///< primitive structures, by mesh
    std::vector<IdMTLAccelerationStructure> unheaped;       ///< of them, those a heap had no room for
    NSArray* instanced = nil;                               ///< the structures in mesh order, for the instance builds
    IdMTLAccelerationStructure top = nil;                   ///< the instance structure, rebuilt each traced frame
    IdMTLBuffer topScratch = nil;
    IdMTLBuffer descriptors = nil;                          ///< MTLAccelerationStructureInstanceDescriptor, by instance
    IdMTLBuffer instanceRecords = nil;                      ///< RTInstanceRecord
    IdMTLBuffer geometryRecords = nil;                      ///< RTGeometryRecord
    IdMTLBuffer meshRecords = nil;                          ///< RTMeshRecord
    IdMTLBuffer faces = nil;                                ///< RTFaceRecord
    IdMTLBuffer textureTable = nil;                         ///< MTLResourceID per slot
    IdMTLBuffer textureInfo = nil;                          ///< RT_TEX_* per slot
    IdMTLBuffer args = nil;                                 ///< RTSceneArgs
    IdMTLBuffer sceneBuffers[SCENE_BUFFER_COUNT] = {};      ///< setBuffer's, by slot from SLOT_SCENE_BUFFER_FIRST
    std::vector<IdMTLTexture> frameTextures;                ///< the table's textures of this frame, each held
    std::vector<U64> meshTriangles;
    std::vector<MeshState> meshStates;                      ///< by mesh
    U32 geometryCapacity = 0;                               ///< the geometry records the buffer holds
    U32 geometryUsed = 0;                                   ///< of them, written (a mesh placed anew appends its own)
    U32 meshCapacity = 0;                                   ///< the mesh records the buffer holds
    bool topStale = false;                                  ///< meshes changed: the instance structure's sizes again
    U32 instanceCapacity = 0;
    U32 instanceCount = 0;
    U32 textureCapacity = 0;
    U32 textureCount = 0;
    U32 faceCount = 0;
    U32 meshCount = 0;
    U32 submits = 0;     ///< submits with this scene, for the test time-out
    bool attached = false; ///< the set is on the tracer's queue
    MetalResidency residency;
};

/// The kernels' compile, shared with Metal's completion handlers, which only write here.
struct API_AVAILABLE(macos(26.0)) KernelState
{
    std::mutex mutex;
    IdMTLLibrary library = nil;
    bool libraryDone = false;
    bool failed = false;
    std::string log;
    std::unordered_map<std::string, IdMTLComputePipelineState> pipelines;
    U32 pending = 0; ///< pipelines asked for whose handler has not run
};

struct API_AVAILABLE(macos(26.0)) Kernel
{
    IdMTLComputePipelineState pipeline = nil;
    IdMTLIntersectionFunctionTable table = nil; ///< for an intersecting kernel; it belongs to this pipeline only
    DispatchSize threads;
    bool intersects = false;
};

/// The tracer's own state. Kept apart from the RHI object, whose id() hides Objective-C's id in its members.
struct API_AVAILABLE(macos(26.0)) TracerCore
{
    MetalDevice* device = nullptr; ///< null once released
    IdMTLDevice metal = nil;
    IdMTLCommandQueue queue = nil;
    std::shared_ptr<Reports> reports = std::make_shared<Reports>();
    bool lost = false;
    bool released = false;
    std::string lostWhy;

    KernelSet set;
    std::shared_ptr<KernelState> compile;
    CompileStatus status = CompileStatus::Failed;
    std::string log = "no kernels were loaded";
    bool pipelinesAsked = false;
    IdMTLFunction masked = nil;
    IdMTLFunction blended = nil;
    std::unordered_map<std::string, Kernel> kernels; ///< once Ready

    IdMTLTexture standins[3] = { nil, nil, nil }; ///< white, flat normal, clear
    IdMTLBuffer constants = nil;                  ///< each dispatch's frame constants, in turn
    std::vector<std::weak_ptr<SceneCore>> scenes; ///< scenes whose set is on the queue
    std::vector<std::shared_ptr<SceneCore>> retired; ///< let go while a command buffer was still out
};

API_AVAILABLE(macos(26.0))
void failureLine(TracerCore& tracer, const std::string& line)
{
    LL_WARNS("LuminousRT") << "Ray tracing: " << line << LL_ENDL;
    if (tracer.device)
    {
        tracer.device->failureLog().add(MetalFailureLog::Kind::GpuError, "Ray tracing: " + line);
    }
}

/// Every later submit is refused: ray tracing is off for the session.
API_AVAILABLE(macos(26.0))
void markLost(TracerCore& tracer, const std::string& why)
{
    if (!tracer.lost)
    {
        tracer.lost = true;
        tracer.lostWhy = why;
        failureLine(tracer, why + "; ray tracing is off until the viewer restarts");
    }
}

API_AVAILABLE(macos(26.0))
void detachScene(TracerCore& tracer, SceneCore& core)
{
    if (core.attached && tracer.queue)
    {
        core.residency.detachClassic(tracer.queue);
    }
    core.attached = false;
    core.residency.retireAll();
}

/// Scenes let go while a command buffer was out leave the queue once every handler has reported. Main thread.
API_AVAILABLE(macos(26.0))
void reap(TracerCore& tracer)
{
    if (tracer.retired.empty() || inFlight(*tracer.reports) != 0)
    {
        return;
    }
    for (const std::shared_ptr<SceneCore>& core : tracer.retired)
    {
        detachScene(tracer, *core);
    }
    tracer.retired.clear();
    tracer.scenes.erase(std::remove_if(tracer.scenes.begin(), tracer.scenes.end(),
                                       [](const std::weak_ptr<SceneCore>& scene) { return scene.expired(); }),
                        tracer.scenes.end());
    LL_INFOS("LuminousRT") << "Ray tracing: a scene was let go; the device holds "
                           << (tracer.metal.currentAllocatedSize >> 20) << " MB" << LL_ENDL;
}

API_AVAILABLE(macos(26.0))
void retireScene(TracerCore& tracer, std::shared_ptr<SceneCore> core)
{
    if (!core)
    {
        return;
    }
    if (tracer.released)
    {
        detachScene(tracer, *core);
        return;
    }
    tracer.retired.push_back(std::move(core));
    reap(tracer);
}

/// Whether the tracer takes work now, else why not. Main thread.
API_AVAILABLE(macos(26.0))
bool usable(TracerCore& tracer, std::string& why)
{
    if (tracer.released || !tracer.device || !tracer.queue)
    {
        why = "the ray tracer has been released";
        return false;
    }
    // Before the lost tests: a scene let go while a command buffer that timed out was still out leaves once that
    // buffer has reported, also when the tracer takes no more work
    reap(tracer);
    if (tracer.lost)
    {
        why = "ray tracing is off for this session: " + tracer.lostWhy;
        return false;
    }
    if (tracer.device->deviceLost())
    {
        why = "the device is lost";
        return false;
    }
    if (inFlight(*tracer.reports) != 0)
    {
        why = "an earlier command buffer of the ray tracer is still on the GPU";
        return false;
    }
    return true;
}

/// Commits the command buffer with a completed handler that writes its report and holds keep until it has run. The
/// viewer's set is committed with it (its admissions since its last commit).
API_AVAILABLE(macos(26.0))
std::shared_ptr<Report> commitReported(TracerCore& tracer, IdMTLCommandBuffer buffer, std::shared_ptr<void> keep)
{
    std::shared_ptr<Report> report = std::make_shared<Report>();
    std::shared_ptr<Reports> reports = tracer.reports;
    {
        std::lock_guard<std::mutex> lock(reports->mutex);
        ++reports->inFlight;
    }
    __block std::shared_ptr<void> held = std::move(keep);
    // Metal's thread: it writes the report and logs nothing; the waiting thread writes the lines.
    [buffer addCompletedHandler:^(IdMTLCommandBuffer ended) {
        NSError* error = ended.error;
        const std::string text = error ? errorText(error) : std::string();
        const bool timeout = error && metalErrorIsTimeout(error);
        const bool loses = error && metalErrorLosesDevice(error);
        {
            std::lock_guard<std::mutex> lock(reports->mutex);
            report->status = ended.status;
            report->start = ended.GPUStartTime;
            report->end = ended.GPUEndTime;
            report->error = text;
            report->timeout = timeout;
            report->losesDevice = loses;
            report->done = true;
            --reports->inFlight;
        }
        reports->changed.notify_all();
        held.reset();
    }];
    tracer.device->residency().commitClassic(buffer);
    return report;
}

/// A classic command buffer whose encoders report their execution status in its error.
API_AVAILABLE(macos(26.0))
IdMTLCommandBuffer newCommandBuffer(TracerCore& tracer, NSString* label)
{
    MTLCommandBufferDescriptor* descriptor = [MTLCommandBufferDescriptor new];
    descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    IdMTLCommandBuffer buffer = [tracer.queue commandBufferWithDescriptor:descriptor];
    buffer.label = label;
    return buffer;
}

/// A build's command buffer, committed and waited for; its GPU time in gpuMs. A missing report or a time-out turns
/// ray tracing off for the session.
API_AVAILABLE(macos(26.0))
bool finished(TracerCore& tracer, IdMTLCommandBuffer buffer, const std::string& what, std::shared_ptr<void> keep,
              U32 waitMs, F64& gpuMs, std::string& why)
{
    const std::shared_ptr<Report> report = commitReported(tracer, buffer, std::move(keep));
    Report ended;
    if (!awaitReport(*tracer.reports, report, waitMs, ended))
    {
        why = what + " gave no report within " + std::to_string(waitMs) + " ms";
        markLost(tracer, why);
        return false;
    }
    if (ended.status != MTLCommandBufferStatusCompleted)
    {
        why = what + " failed on the GPU: " + ended.error;
        if (ended.timeout || ended.losesDevice)
        {
            markLost(tracer, why);
        }
        else
        {
            failureLine(tracer, why);
        }
        return false;
    }
    gpuMs = gpuMsOf(ended);
    return true;
}

API_AVAILABLE(macos(26.0))
IdMTLBuffer newShared(IdMTLDevice device, U64 bytes, NSString* label)
{
    IdMTLBuffer buffer = [device newBufferWithLength:std::max<U64>(alignUp(bytes, 16), 16)
                                             options:MTLResourceStorageModeShared];
    if (buffer)
    {
        // New memory is not cleared (it may hold what an earlier owner left)
        std::memset(buffer.contents, 0, buffer.length);
        buffer.label = label;
    }
    return buffer;
}

// Geometry ---------------------------------------------------------------------------------------------------------

/// Shared buffers that the geometry is copied into, one stream after another, each starting at a multiple of 16 bytes,
/// which covers a vertex's stride, an index's size and the offset alignment of the structures' buffers; a 16-bit index
/// list so starts on a 4-byte boundary and its length rounds up to 16.
/// Without a device it only counts: the same buffers' lengths, nothing allocated, null places.
struct API_AVAILABLE(macos(26.0)) Arena
{
    IdMTLDevice device = nil;
    std::vector<IdMTLBuffer> buffers;
    U64 used = 0;  ///< of the last buffer
    U64 last = 0;  ///< the last buffer's length, 0 before the first
    U64 left = 0;  ///< bytes still to place, each stream rounded up to 16
    U64 bytes = 0; ///< the buffers' lengths

    /// Where size bytes go: the buffer and offset, the GPU address and the CPU's. False without memory.
    bool place(U64 size, __strong IdMTLBuffer& buffer, U64& offset, U64& address, std::byte*& cpu)
    {
        const U64 need = alignUp(std::max<U64>(size, 1), 16);
        if (last == 0 || used + need > last)
        {
            const U64 length = std::max(need, std::min(ARENA_BYTES, left));
            if (device)
            {
                IdMTLBuffer made = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
                if (!made)
                {
                    return false;
                }
                made.label = [NSString stringWithFormat:@"Ray tracing geometry %zu", buffers.size()];
                buffers.push_back(made);
            }
            last = length;
            bytes += length;
            used = 0;
        }
        offset = used;
        buffer = device ? buffers.back() : nil;
        address = device ? buffer.gpuAddress + used : 0;
        cpu = device ? static_cast<std::byte*>(buffer.contents) + used : nullptr;
        if (cpu && need > size)
        {
            std::memset(cpu + size, 0, need - size);
        }
        used += need;
        left -= std::min(left, need);
        return true;
    }
};

/// The bytes a geometry's streams take in the arenas.
U64 streamBytes(const Geometry& geometry)
{
    const U64 vertices = geometry.vertexCount;
    const U64 triangles = geometry.indexCount / 3;
    U64 bytes = vertices * 16;
    bytes += geometry.normals ? vertices * 16 : 0;
    bytes += geometry.tangents ? vertices * 16 : 0;
    bytes += geometry.colors ? alignUp(vertices * 4, 16) : 0;
    bytes += alignUp(triangles * 3 * (geometry.indexType == IndexType::U32 ? 4 : 2), 16);
    bytes += alignUp(triangles * TRIANGLE_DATA_BYTES, 16);
    return bytes;
}

/// The reason a geometry cannot be built, or empty.
std::string geometryRefusal(const Geometry& geometry)
{
    if (!geometry.positions || geometry.vertexCount == 0)
    {
        return "has no vertices";
    }
    if (!geometry.indices || geometry.indexCount < 3)
    {
        return "has no triangles";
    }
    if (geometry.positionStride < 12 || geometry.positionStride % 4 != 0)
    {
        return "has a position stride of " + std::to_string(geometry.positionStride);
    }
    if (!geometry.triangleData)
    {
        return "has no triangle data";
    }
    return std::string();
}

/// The highest of the first count indices.
U32 highestIndex(const Geometry& geometry, U32 count)
{
    U32 highest = 0;
    if (geometry.indexType == IndexType::U32)
    {
        const U32* indices = static_cast<const U32*>(geometry.indices);
        for (U32 i = 0; i < count; ++i)
        {
            highest = std::max(highest, indices[i]);
        }
    }
    else
    {
        const U16* indices = static_cast<const U16*>(geometry.indices);
        for (U32 i = 0; i < count; ++i)
        {
            highest = std::max<U32>(highest, indices[i]);
        }
    }
    return highest;
}

/// Three floats a vertex from stride bytes apart to 16 bytes apart, the fourth zero. The source's last vertex may end
/// after its third float.
void copyFloat3(std::byte* to, const F32* from, U32 count, U32 stride)
{
    const std::byte* source = reinterpret_cast<const std::byte*>(from);
    for (U32 v = 0; v < count; ++v)
    {
        std::memcpy(to + size_t(v) * 16, source + size_t(v) * stride, 12);
        std::memset(to + size_t(v) * 16 + 12, 0, 4);
    }
}

/// Copies one geometry's streams into the arena (a counting arena copies nothing) and says where they are: the reason
/// it cannot, or empty.
API_AVAILABLE(macos(26.0))
std::string placeGeometry(Arena& arena, const Geometry& geometry, Placed& p)
{
    const U32 triangles = geometry.indexCount / 3;
    const U32 corners = triangles * 3;
    if (arena.device && highestIndex(geometry, corners) >= geometry.vertexCount)
    {
        return "has an index past its " + std::to_string(geometry.vertexCount) + " vertices";
    }
    const U64 vertices = geometry.vertexCount;
    const bool wide = geometry.indexType == IndexType::U32;
    IdMTLBuffer buffer = nil;
    U64 offset = 0;
    std::byte* cpu = nullptr;
    bool fits = arena.place(vertices * 16, p.positions, p.positionOffset, p.record.positions, p.positionsCpu);
    if (fits && p.positionsCpu)
    {
        copyFloat3(p.positionsCpu, geometry.positions, geometry.vertexCount, geometry.positionStride);
    }
    if (fits && geometry.normals)
    {
        fits = arena.place(vertices * 16, buffer, offset, p.record.normals, p.normalsCpu);
        if (fits && p.normalsCpu)
        {
            copyFloat3(p.normalsCpu, geometry.normals, geometry.vertexCount, 16);
        }
    }
    if (fits && geometry.tangents)
    {
        fits = arena.place(vertices * 16, buffer, offset, p.record.tangents, p.tangentsCpu);
        if (fits && p.tangentsCpu)
        {
            std::memcpy(p.tangentsCpu, geometry.tangents, size_t(vertices) * 16);
        }
    }
    if (fits && geometry.colors)
    {
        fits = arena.place(vertices * 4, buffer, offset, p.record.colors, p.colorsCpu);
        if (fits && p.colorsCpu)
        {
            std::memcpy(p.colorsCpu, geometry.colors, size_t(vertices) * 4);
        }
    }
    const U64 indexBytes = U64(corners) * (wide ? 4 : 2);
    if (fits)
    {
        fits = arena.place(indexBytes, p.indices, p.indexOffset, p.record.indices, p.indicesCpu);
        if (fits && p.indicesCpu)
        {
            std::memcpy(p.indicesCpu, geometry.indices, indexBytes);
        }
    }
    if (fits)
    {
        const U64 triangleBytes = U64(triangles) * TRIANGLE_DATA_BYTES;
        fits = arena.place(triangleBytes, p.triangles, p.triangleOffset, p.record.triangles, p.trianglesCpu);
        if (fits && p.trianglesCpu)
        {
            std::memcpy(p.trianglesCpu, geometry.triangleData, triangleBytes);
        }
    }
    if (!fits)
    {
        return "found no memory for its streams (" + std::to_string(arena.left >> 20) + " MB left to place)";
    }
    p.record.vertexCount = geometry.vertexCount;
    p.record.triangleCount = triangles;
    p.record.flags = wide ? GEOMETRY_INDEX32 : 0;
    p.alpha = geometry.alpha;
    return std::string();
}

/// Why a mesh cannot be refitted over what was placed for it, or empty: a refit keeps every count, the index type,
/// the alpha and which streams there are.
API_AVAILABLE(macos(26.0))
std::string refitRefusal(const Mesh& mesh, const MeshState& state)
{
    if (!state.refittable || !mesh.refittable)
    {
        return "it was not built to be refitted";
    }
    if (mesh.geometries.size() != state.placed.size())
    {
        return std::to_string(mesh.geometries.size()) + " geometries where it has " + std::to_string(state.placed.size());
    }
    for (size_t g = 0; g < mesh.geometries.size(); ++g)
    {
        const Geometry& geometry = mesh.geometries[g];
        const Placed& p = state.placed[g];
        if (geometry.vertexCount != p.record.vertexCount || geometry.indexCount / 3 != p.record.triangleCount ||
            (geometry.indexType == IndexType::U32) != ((p.record.flags & GEOMETRY_INDEX32) != 0) ||
            geometry.alpha != p.alpha || !geometry.normals != !p.normalsCpu || !geometry.tangents != !p.tangentsCpu ||
            !geometry.colors != !p.colorsCpu || !p.positionsCpu || !p.indicesCpu || !p.trianglesCpu)
        {
            return "geometry " + std::to_string(g) + " changed its counts or streams";
        }
        if (highestIndex(geometry, p.record.triangleCount * 3) >= geometry.vertexCount)
        {
            return "geometry " + std::to_string(g) + " has an index past its vertices";
        }
    }
    return std::string();
}

/// A refit's streams written over the old ones in place (refitRefusal found the same sizes). Nothing of the tracer's
/// may be in flight.
API_AVAILABLE(macos(26.0))
void rewriteInPlace(const Mesh& mesh, const MeshState& state)
{
    for (size_t g = 0; g < mesh.geometries.size(); ++g)
    {
        const Geometry& geometry = mesh.geometries[g];
        const Placed& p = state.placed[g];
        const U32 vertices = geometry.vertexCount;
        const U64 corners = U64(p.record.triangleCount) * 3;
        copyFloat3(p.positionsCpu, geometry.positions, vertices, geometry.positionStride);
        if (p.normalsCpu)
        {
            copyFloat3(p.normalsCpu, geometry.normals, vertices, 16);
        }
        if (p.tangentsCpu)
        {
            std::memcpy(p.tangentsCpu, geometry.tangents, size_t(vertices) * 16);
        }
        if (p.colorsCpu)
        {
            std::memcpy(p.colorsCpu, geometry.colors, size_t(vertices) * 4);
        }
        std::memcpy(p.indicesCpu, geometry.indices, corners * (geometry.indexType == IndexType::U32 ? 4 : 2));
        std::memcpy(p.trianglesCpu, geometry.triangleData, size_t(p.record.triangleCount) * TRIANGLE_DATA_BYTES);
    }
}

/// The checks before anything is copied: the reason the scene cannot be built, or empty.
std::string sceneRefusal(const SceneDesc& desc)
{
    if (desc.meshes.empty() || desc.instances.empty())
    {
        return "no instance to trace";
    }
    for (size_t m = 0; m < desc.meshes.size(); ++m)
    {
        const Mesh& mesh = desc.meshes[m];
        if (mesh.geometries.empty())
        {
            return "mesh " + std::to_string(m) + " has no geometry";
        }
        for (size_t g = 0; g < mesh.geometries.size(); ++g)
        {
            const std::string refusal = geometryRefusal(mesh.geometries[g]);
            if (!refusal.empty())
            {
                return "geometry " + std::to_string(g) + " of mesh " + std::to_string(m) + " " + refusal;
            }
        }
    }
    for (size_t i = 0; i < desc.instances.size(); ++i)
    {
        if (desc.instances[i].mesh >= desc.meshes.size())
        {
            return "instance " + std::to_string(i) + " names mesh " + std::to_string(desc.instances[i].mesh) + " of " +
                   std::to_string(desc.meshes.size());
        }
    }
    if (desc.instanceRecords.size() != desc.instances.size() * INSTANCE_RECORD_BYTES)
    {
        return "the instance records have " + std::to_string(desc.instanceRecords.size()) + " bytes for " +
               std::to_string(desc.instances.size()) + " instances";
    }
    if (desc.faceRecords.empty() || desc.faceRecords.size() % FACE_RECORD_BYTES != 0)
    {
        return "the face records have " + std::to_string(desc.faceRecords.size()) + " bytes";
    }
    return std::string();
}

/// The texture table's slots for a scene of faceCount faces: the stand-ins and up to four textures a face.
U32 textureCapacityFor(U64 faceCount)
{
    return FIRST_TEXTURE_SLOT + U32(std::clamp<U64>(faceCount * 4, 256, 1u << 18));
}

/// A mesh's description for Metal. Without placed streams it serves for sizes only. Masked and blended geometry hand
/// each candidate to the intersection function once, at table entry FUNCTION_MASKED or FUNCTION_BLENDED, with its
/// triangle data; opaque geometry never runs a function. A refittable mesh is described for refits.
API_AVAILABLE(macos(26.0))
MTLPrimitiveAccelerationStructureDescriptor* describeMesh(const Mesh& mesh, const std::vector<Placed>* placed)
{
    NSMutableArray<MTLAccelerationStructureGeometryDescriptor*>* geometries =
        [NSMutableArray arrayWithCapacity:mesh.geometries.size()];
    for (size_t g = 0; g < mesh.geometries.size(); ++g)
    {
        const Geometry& geometry = mesh.geometries[g];
        MTLAccelerationStructureTriangleGeometryDescriptor* triangle =
            [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        if (placed)
        {
            const Placed& p = (*placed)[g];
            triangle.vertexBuffer = p.positions;
            triangle.vertexBufferOffset = p.positionOffset;
            triangle.indexBuffer = p.indices;
            triangle.indexBufferOffset = p.indexOffset;
            triangle.primitiveDataBuffer = p.triangles;
            triangle.primitiveDataBufferOffset = p.triangleOffset;
        }
        triangle.vertexStride = 16;
        triangle.vertexFormat = MTLAttributeFormatFloat3;
        triangle.indexType = geometry.indexType == IndexType::U32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        triangle.triangleCount = geometry.indexCount / 3;
        const bool opaque = geometry.alpha == Alpha::Opaque;
        triangle.opaque = opaque;
        triangle.allowDuplicateIntersectionFunctionInvocation = opaque;
        triangle.intersectionFunctionTableOffset = geometry.alpha == Alpha::Blended ? FUNCTION_BLENDED : FUNCTION_MASKED;
        triangle.primitiveDataStride = TRIANGLE_DATA_BYTES;
        triangle.primitiveDataElementSize = TRIANGLE_DATA_BYTES;
        [geometries addObject:triangle];
    }
    MTLPrimitiveAccelerationStructureDescriptor* descriptor = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    descriptor.geometryDescriptors = geometries;
    descriptor.usage = mesh.refittable ? MTLAccelerationStructureUsageRefit : MTLAccelerationStructureUsageNone;
    return descriptor;
}

/// The meshes [first, end) built in one command buffer.
struct Batch
{
    size_t first = 0;
    size_t end = 0;
    U64 triangles = 0;
    U64 scratch = 0; ///< their builds' scratch, each rounded up to 256 bytes
    U64 heap = 0;    ///< their structures in a heap, before compaction (refittable ones are not in it)
};

/// Metal's sizes for each mesh and the batches they fall into.
struct API_AVAILABLE(macos(26.0)) MeshSizes
{
    std::vector<MTLAccelerationStructureSizes> sizes;
    std::vector<U64> inHeap;
    std::vector<Batch> batches;
    U64 built = 0;       ///< every primitive structure before compaction
    U64 refittable = 0;  ///< of them, the refittable ones, kept as built in memory of their own
    U64 scratchPeak = 0; ///< the largest batch's scratch
    U64 largestHeap = 0; ///< the largest batch's structures before compaction
    size_t mostMeshes = 0;
};

/// The bytes a private heap of newStructureHeap takes for structures of bytes in all.
U64 heapBytesFor(U64 bytes);

API_AVAILABLE(macos(26.0))
void sizeMeshes(IdMTLDevice device, const std::vector<MTLPrimitiveAccelerationStructureDescriptor*>& descriptors,
                const std::vector<U64>& triangles, const std::vector<U8>& refittable, const BuildLimits& limits,
                MeshSizes& out)
{
    const size_t count = descriptors.size();
    out.sizes.resize(count);
    out.inHeap.resize(count);
    for (size_t m = 0; m < count; ++m)
    {
        out.sizes[m] = [device accelerationStructureSizesWithDescriptor:descriptors[m]];
        const MTLSizeAndAlign heapSize = [device heapAccelerationStructureSizeAndAlignWithDescriptor:descriptors[m]];
        out.inHeap[m] = refittable[m] ? 0 : alignUp(heapSize.size, std::max<U64>(heapSize.align, 1));
        out.built += out.sizes[m].accelerationStructureSize;
        out.refittable += refittable[m] ? out.sizes[m].accelerationStructureSize : 0;
        // As many meshes as stay within the triangles of one command buffer, the scratch the builds of one share and
        // the heap their structures take before compaction; a mesh over a limit is a batch alone.
        const U64 scratch = alignUp(out.sizes[m].buildScratchBufferSize, 256);
        if (out.batches.empty() || out.batches.back().triangles + triangles[m] > limits.batchTriangles ||
            out.batches.back().scratch + scratch > limits.scratchBytes ||
            out.batches.back().heap + out.inHeap[m] > BATCH_HEAP_BYTES)
        {
            out.batches.emplace_back();
            out.batches.back().first = m;
        }
        Batch& batch = out.batches.back();
        batch.end = m + 1;
        batch.triangles += triangles[m];
        batch.scratch += scratch;
        batch.heap += out.inHeap[m];
    }
    for (const Batch& batch : out.batches)
    {
        out.scratchPeak = std::max(out.scratchPeak, batch.scratch);
        out.largestHeap = std::max(out.largestHeap, batch.heap ? heapBytesFor(batch.heap) : 0);
        out.mostMeshes = std::max(out.mostMeshes, batch.end - batch.first);
    }
}

/// The instance structure's description for count instances of the scene's descriptors.
API_AVAILABLE(macos(26.0))
MTLInstanceAccelerationStructureDescriptor* describeTop(NSArray* instanced, IdMTLBuffer descriptors, U32 count)
{
    MTLInstanceAccelerationStructureDescriptor* top = [MTLInstanceAccelerationStructureDescriptor descriptor];
    top.instancedAccelerationStructures = instanced ? instanced : @[];
    top.instanceCount = count;
    top.instanceDescriptorBuffer = descriptors;
    top.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;
    top.usage = MTLAccelerationStructureUsageNone;
    return top;
}

/// A private heap for structures that need bytes in all; nil without memory. Its resources are not hazard tracked:
/// the build waits on the CPU between the command buffers that write and read them.
U64 heapBytesFor(U64 bytes)
{
    return alignUp(bytes + HEAP_SLACK, 16384);
}

API_AVAILABLE(macos(26.0))
IdMTLHeap newStructureHeap(IdMTLDevice device, U64 bytes, NSString* label)
{
    MTLHeapDescriptor* descriptor = [MTLHeapDescriptor new];
    descriptor.size = heapBytesFor(bytes);
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.type = MTLHeapTypeAutomatic;
    IdMTLHeap heap = [device newHeapWithDescriptor:descriptor];
    heap.label = label;
    return heap;
}

/// The instances' descriptors in their order (descriptor i is instance i, so a hit's instance_id is its place): mask,
/// culling off for double-sided ones, and the counter-clockwise flag only where flipFacing asks for it. Facing is
/// decided in each instance's object space, so a mirrored instance needs no flag; it is counted.
API_AVAILABLE(macos(26.0))
void writeDescriptors(SceneCore& core, std::span<const Instance> instances, U32& mirrored, U64& placedTriangles)
{
    MTLAccelerationStructureInstanceDescriptor* out =
        static_cast<MTLAccelerationStructureInstanceDescriptor*>(core.descriptors.contents);
    mirrored = 0;
    placedTriangles = 0;
    for (size_t i = 0; i < instances.size(); ++i)
    {
        const Instance& instance = instances[i];
        MTLAccelerationStructureInstanceDescriptor d;
        std::memset(&d, 0, sizeof(d));
        for (int c = 0; c < 4; ++c)
        {
            d.transformationMatrix.columns[c] =
                MTLPackedFloat3Make(instance.columns[c * 3], instance.columns[c * 3 + 1], instance.columns[c * 3 + 2]);
        }
        MTLAccelerationStructureInstanceOptions options = MTLAccelerationStructureInstanceOptionNone;
        if (instance.doubleSided)
        {
            options |= MTLAccelerationStructureInstanceOptionDisableTriangleCulling;
        }
        if (instance.flipFacing)
        {
            options |= MTLAccelerationStructureInstanceOptionTriangleFrontFacingWindingCounterClockwise;
        }
        d.options = options;
        d.mask = instance.mask;
        d.intersectionFunctionTableOffset = 0;
        d.accelerationStructureIndex = instance.mesh;
        out[i] = d;
        const F32* m = instance.columns;
        const F32 det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[3] * (m[1] * m[8] - m[2] * m[7]) +
                        m[6] * (m[1] * m[5] - m[2] * m[4]);
        mirrored += det < 0.f ? 1 : 0;
        placedTriangles += core.meshTriangles[instance.mesh];
    }
}

/// Builds the instance structure over the first count descriptors into the scene's own, in a command buffer of its
/// own, and waits for it.
API_AVAILABLE(macos(26.0))
bool buildTop(TracerCore& tracer, const std::shared_ptr<SceneCore>& core, U32 count, U32 waitMs, F64& gpuMs,
              std::string& why)
{
    MTLInstanceAccelerationStructureDescriptor* top = describeTop(core->instanced, core->descriptors, count);
    IdMTLCommandBuffer buffer = newCommandBuffer(tracer, @"Ray tracing instances");
    IdMTLStructureEncoder encoder = [buffer accelerationStructureCommandEncoder];
    if (!buffer || !encoder)
    {
        why = "Metal gave no command buffer for the instance structure";
        return false;
    }
    encoder.label = buffer.label;
    [encoder buildAccelerationStructure:core->top descriptor:top scratchBuffer:core->topScratch scratchBufferOffset:0];
    [encoder endEncoding];
    return finished(tracer, buffer, "the instance structure's build", core, waitMs, gpuMs, why);
}

/// The addresses of the scene's records and tables, as the caller writes them into RTSceneArgs.
API_AVAILABLE(macos(26.0))
Addresses addressesOf(const SceneCore& core)
{
    Addresses a{};
    a.instances = core.instanceRecords.gpuAddress;
    a.geometries = core.geometryRecords.gpuAddress;
    a.meshes = core.meshRecords.gpuAddress;
    a.faces = core.faces.gpuAddress;
    a.textures = core.textureTable.gpuAddress;
    a.textureInfo = core.textureInfo.gpuAddress;
    a.instanceCount = core.instanceCount;
    a.faceCount = core.faceCount;
    a.textureCount = core.textureCount;
    a.meshCount = core.meshCount;
    return a;
}

/// The GPU memory a scene holds now.
API_AVAILABLE(macos(26.0))
U64 bytesOf(const SceneCore& core)
{
    U64 bytes = 0;
    for (IdMTLBuffer buffer : core.arenas)
    {
        bytes += buffer.allocatedSize;
    }
    for (IdMTLHeap heap : core.heaps)
    {
        bytes += heap.size;
    }
    for (IdMTLAccelerationStructure structure : core.unheaped)
    {
        bytes += structure.allocatedSize;
    }
    bytes += core.top ? core.top.allocatedSize : 0;
    for (IdMTLBuffer buffer : { core.topScratch, core.descriptors, core.instanceRecords, core.geometryRecords,
                                core.meshRecords, core.faces, core.textureTable, core.textureInfo, core.args })
    {
        bytes += buffer ? buffer.allocatedSize : 0;
    }
    for (IdMTLBuffer buffer : core.sceneBuffers)
    {
        bytes += buffer ? buffer.allocatedSize : 0;
    }
    return bytes;
}

API_AVAILABLE(macos(26.0))
U32 formatInfo(MTLPixelFormat format)
{
    switch (format)
    {
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatBC1_RGBA_sRGB:
        case MTLPixelFormatBC2_RGBA_sRGB:
        case MTLPixelFormatBC3_RGBA_sRGB:
        case MTLPixelFormatBC7_RGBAUnorm_sRGB:
            return RT_TEX_SRGB_FORMAT;
        case MTLPixelFormatBC5_RGUnorm:
        case MTLPixelFormatBC5_RGSnorm:
            return RT_TEX_BC5;
        default:
            return 0;
    }
}

/// The three stand-ins, made once: white (1, 1, 1, 1), flat normal (0.5, 0.5, 1, 1) and clear (0, 0, 0, 0), each
/// written at creation, since a new texture holds whatever its memory held.
API_AVAILABLE(macos(26.0))
bool ensureStandins(TracerCore& tracer)
{
    if (tracer.standins[0] && tracer.standins[1] && tracer.standins[2])
    {
        return true;
    }
    static const U8 pixels[3][4] = { { 255, 255, 255, 255 }, { 128, 128, 255, 255 }, { 0, 0, 0, 0 } };
    static NSString* const labels[3] = { @"Ray tracing white", @"Ray tracing flat normal", @"Ray tracing clear" };
    for (int i = 0; i < 3; ++i)
    {
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:1
                                                                                             height:1
                                                                                          mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead;
        IdMTLTexture texture = [tracer.metal newTextureWithDescriptor:descriptor];
        if (!texture)
        {
            return false;
        }
        texture.label = labels[i];
        [texture replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:pixels[i] bytesPerRow:4];
        tracer.standins[i] = texture;
    }
    return true;
}

// Builds -----------------------------------------------------------------------------------------------------------

/// What a build's command buffer works on, held by its handler: one that outlasts the build's wait still has it.
struct API_AVAILABLE(macos(26.0)) BuildHold
{
    std::shared_ptr<SceneCore> scene;
    std::vector<id<NSObject>> objects; ///< heaps, structures and buffers of the build only
};

API_AVAILABLE(macos(26.0))
Estimate estimateScene(TracerCore& tracer, const SceneDesc& desc)
{
    Estimate estimate{};
    const std::string refusal = sceneRefusal(desc);
    if (!tracer.metal || !refusal.empty())
    {
        // Nothing to estimate: build() refuses the same scene for the same reason.
        LL_WARNS("LuminousRT") << "Ray tracing: no estimate: " << (refusal.empty() ? "no device" : refusal) << LL_ENDL;
        return estimate;
    }
    @autoreleasepool
    {
        IdMTLDevice device = tracer.metal;
        const BuildLimits limits;
        const auto shared = [](U64 bytes) { return std::max<U64>(alignUp(bytes, 16), 16); }; // newShared's length
        // The geometry's buffers as build() places them: a counting arena over the same streams in the same order.
        Arena arena;
        for (const Mesh& mesh : desc.meshes)
        {
            for (const Geometry& geometry : mesh.geometries)
            {
                arena.left += streamBytes(geometry);
            }
        }
        U64 geometries = 0;
        std::vector<MTLPrimitiveAccelerationStructureDescriptor*> descriptors;
        std::vector<U64> triangles;
        std::vector<U8> refittable;
        std::vector<U64> copies;
        for (const Mesh& mesh : desc.meshes)
        {
            U64 meshTriangles = 0;
            U64 meshCopies = mesh.geometries.size() * GEOMETRY_RECORD_BYTES + MESH_RECORD_BYTES;
            for (const Geometry& geometry : mesh.geometries)
            {
                Placed counted;
                placeGeometry(arena, geometry, counted);
                meshCopies += streamBytes(geometry);
                meshTriangles += geometry.indexCount / 3;
            }
            geometries += mesh.geometries.size();
            descriptors.push_back(describeMesh(mesh, nullptr));
            triangles.push_back(meshTriangles);
            refittable.push_back(mesh.refittable ? 1 : 0);
            copies.push_back(meshCopies);
        }
        MeshSizes sizes;
        sizeMeshes(device, descriptors, triangles, refittable, limits, sizes);
        // A refittable mesh described without its buffers is sized by Metal without the triangle data the build stores
        // with it: TRIANGLE_DATA_BYTES a triangle (the primitive data each triangle is given) added to its structure as
        // built (kept as built, outside the batches' heaps), and beside it REFIT_MARGIN_BYTES a triangle, the
        // allowance for the build scratch and triangle data those sizes still leave out
        U64 refitTriangles = 0;
        for (size_t m = 0; m < descriptors.size(); ++m)
        {
            if (refittable[m])
            {
                const U64 data = triangles[m] * TRIANGLE_DATA_BYTES;
                sizes.sizes[m].accelerationStructureSize += data;
                sizes.built += data;
                sizes.refittable += data;
                estimate.triangleDataBytes += data;
                refitTriangles += triangles[m];
            }
        }
        estimate.marginBytes = refitTriangles * REFIT_MARGIN_BYTES;
        // What compaction leaves of each batch's other meshes, in the heap the batch keeps: COMPACTED_SHARE of each
        // structure at the heap's alignment.
        U64 compacted = 0;
        for (const Batch& batch : sizes.batches)
        {
            U64 heap = 0;
            for (size_t m = batch.first; m < batch.end; ++m)
            {
                if (!refittable[m])
                {
                    const U64 left = U64(std::ceil(F64(sizes.sizes[m].accelerationStructureSize) * COMPACTED_SHARE));
                    const MTLSizeAndAlign heapSize = [device heapAccelerationStructureSizeAndAlignWithSize:left];
                    heap += alignUp(heapSize.size, std::max<U64>(heapSize.align, 1));
                }
            }
            compacted += heap ? heapBytesFor(heap) : 0;
        }
        const U32 instances = U32(desc.instances.size());
        const MTLAccelerationStructureSizes top =
            [device accelerationStructureSizesWithDescriptor:describeTop(nil, nil, instances)];
        const U64 topBytes = std::max<U64>(top.accelerationStructureSize, U64(instances) * 128);
        const U64 topScratch = std::max<U64>(top.buildScratchBufferSize, 256);
        const U64 faceCount = desc.faceRecords.size() / FACE_RECORD_BYTES;
        const U64 textureSlots = textureCapacityFor(faceCount);
        estimate.geometryBytes = arena.bytes + shared(geometries * GEOMETRY_RECORD_BYTES) +
                                 shared(desc.meshes.size() * MESH_RECORD_BYTES);
        estimate.tableBytes = shared(U64(instances) * INSTANCE_RECORD_BYTES) +
                              shared(U64(instances) * sizeof(MTLAccelerationStructureInstanceDescriptor)) +
                              shared(desc.faceRecords.size()) + shared(textureSlots * sizeof(MTLResourceID)) +
                              shared(textureSlots * 4) + shared(SCENE_ARGS_BYTES);
        estimate.builtBytes = sizes.built + topBytes;
        estimate.compactedBytes = compacted + sizes.refittable + topBytes;
        estimate.scratchPeakBytes = std::max(sizes.scratchPeak, topScratch);
        // The build's most at once: the geometry, the tables, the scratch, every structure as it stays (compacted, or
        // as built when refittable), the largest batch's heap before its compaction, the instance structure's
        // scratch, and the refittable meshes' allowance.
        estimate.peakBytes = estimate.geometryBytes + estimate.tableBytes + std::max<U64>(sizes.scratchPeak, 256) +
                             estimate.compactedBytes + sizes.largestHeap + topScratch + estimate.marginBytes;
        estimate.meshBytes.resize(desc.meshes.size());
        for (size_t m = 0; m < desc.meshes.size(); ++m)
        {
            estimate.meshBytes[m] = sizes.sizes[m].accelerationStructureSize + copies[m] +
                                    (refittable[m] ? triangles[m] * REFIT_MARGIN_BYTES : 0);
        }
    }
    return estimate;
}

class API_AVAILABLE(macos(26.0)) MetalScene;

API_AVAILABLE(macos(26.0))
Ref<Scene> buildScene(const std::shared_ptr<TracerCore>& held, const SceneDesc& desc, const BuildLimits& limits,
                      const std::function<bool()>& between, std::string& why);

/// The instance buffers and structure made able to take count instances of the scene's meshes as they stand now:
/// larger ones (half again over the count) when the count passes what they hold, and the structure and its scratch
/// asked again after meshes changed. The old ones leave the scene's set; nothing of the tracer's is in flight.
API_AVAILABLE(macos(26.0))
bool fitInstances(TracerCore& tracer, SceneCore& core, U32 count, std::string& why)
{
    if (count <= core.instanceCapacity && !core.topStale)
    {
        return true;
    }
    IdMTLDevice device = tracer.metal;
    const U32 capacity = count <= core.instanceCapacity ? core.instanceCapacity : std::max(count, count + count / 2);
    if (capacity > core.instanceCapacity)
    {
        IdMTLBuffer descriptors = newShared(device, U64(capacity) * sizeof(MTLAccelerationStructureInstanceDescriptor),
                                            @"Ray tracing instance descriptors");
        IdMTLBuffer records = newShared(device, U64(capacity) * INSTANCE_RECORD_BYTES, @"Ray tracing instances");
        if (!descriptors || !records)
        {
            why = "no memory for " + std::to_string(capacity) + " instances";
            return false;
        }
        if (core.instanceRecords)
        {
            core.residency.retire(core.instanceRecords);
        }
        core.descriptors = descriptors;
        core.instanceRecords = records;
        core.residency.admit(records, "ray tracing records");
    }
    const MTLAccelerationStructureSizes sizes =
        [device accelerationStructureSizesWithDescriptor:describeTop(core.instanced, core.descriptors, capacity)];
    if (!core.top || core.top.size < sizes.accelerationStructureSize)
    {
        IdMTLAccelerationStructure top = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
        if (!top)
        {
            why = "no memory for the instance structure of " + std::to_string(capacity) + " instances";
            return false;
        }
        top.label = @"Ray tracing scene";
        if (core.top)
        {
            core.residency.retire(core.top);
        }
        core.top = top;
        core.residency.admit(top, "ray tracing scene");
    }
    const U64 scratch = std::max<U64>(sizes.buildScratchBufferSize, 256);
    if (!core.topScratch || core.topScratch.length < scratch)
    {
        IdMTLBuffer made = [device newBufferWithLength:scratch options:MTLResourceStorageModePrivate];
        if (!made)
        {
            why = "no memory for the instance structure's scratch";
            return false;
        }
        made.label = @"Ray tracing instance scratch";
        core.topScratch = made;
    }
    if (capacity > core.instanceCapacity)
    {
        LL_INFOS("LuminousRT") << "Ray tracing: the instance buffers grew from " << core.instanceCapacity << " to "
                               << capacity << " instances" << LL_ENDL;
    }
    core.instanceCapacity = capacity;
    core.topStale = false;
    core.residency.commitIfChanged();
    return true;
}

API_AVAILABLE(macos(26.0))
bool setInstancesOf(TracerCore& tracer, const std::shared_ptr<SceneCore>& core, std::span<const Instance> instances,
                    std::span<const std::byte> records, BuildStats& stats, std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    if (instances.empty())
    {
        why = "no instance to trace";
        return false;
    }
    if (records.size() != instances.size() * INSTANCE_RECORD_BYTES)
    {
        why = "the instance records have " + std::to_string(records.size()) + " bytes for " +
              std::to_string(instances.size()) + " instances";
        return false;
    }
    for (size_t i = 0; i < instances.size(); ++i)
    {
        if (instances[i].mesh >= core->meshCount)
        {
            why = "instance " + std::to_string(i) + " names mesh " + std::to_string(instances[i].mesh) + " of " +
                  std::to_string(core->meshCount);
            return false;
        }
    }
    if (!fitInstances(tracer, *core, U32(instances.size()), why))
    {
        return false;
    }
    // Nothing of the tracer's is on the GPU (usable), so the buffers the last batch read can be rewritten.
    std::memcpy(core->instanceRecords.contents, records.data(), records.size());
    U32 mirrored = 0;
    U64 placed = 0;
    writeDescriptors(*core, instances, mirrored, placed);
    F64 gpuMs = 0.0;
    if (!buildTop(tracer, core, U32(instances.size()), FRAME_WAIT_MS, gpuMs, why))
    {
        return false;
    }
    core->instanceCount = U32(instances.size());
    stats.instances = instances.size();
    stats.instancesMirrored = mirrored;
    stats.placedTriangles = placed;
    return true;
}

/// A shared buffer of the scene holding at least bytes, its first kept bytes carried over: the same one when it is
/// large enough, else a larger one (half again) that takes the old one's place in the scene's set. False without memory.
API_AVAILABLE(macos(26.0))
bool growShared(TracerCore& tracer, SceneCore& core, __strong IdMTLBuffer& buffer, U64 bytes, U64 kept, NSString* label)
{
    if (buffer && buffer.length >= bytes)
    {
        return true;
    }
    IdMTLBuffer grown = newShared(tracer.metal, bytes + bytes / 2, label);
    if (!grown)
    {
        return false;
    }
    if (buffer)
    {
        std::memcpy(grown.contents, buffer.contents, std::min<U64>(kept, buffer.length));
        core.residency.retire(buffer);
    }
    buffer = grown;
    core.residency.admit(grown, "ray tracing records");
    return true;
}

/// A mesh placed anew: its geometry records where the old ones were when the count is the same, else after every
/// record written so far, and its mesh record.
API_AVAILABLE(macos(26.0))
bool writeMeshRecords(TracerCore& tracer, SceneCore& core, U32 mesh, const std::vector<Placed>& placed, std::string& why)
{
    const U32 count = U32(placed.size());
    MeshRecord* meshes = static_cast<MeshRecord*>(core.meshRecords.contents);
    U32 first = core.geometryUsed;
    if (mesh < core.meshCount && meshes[mesh].geometryCount == count)
    {
        first = meshes[mesh].firstGeometry;
    }
    else
    {
        if (!growShared(tracer, core, core.geometryRecords, U64(first + count) * GEOMETRY_RECORD_BYTES,
                        U64(first) * GEOMETRY_RECORD_BYTES, @"Ray tracing geometry records"))
        {
            why = "no memory for " + std::to_string(first + count) + " geometry records";
            return false;
        }
        core.geometryCapacity = U32(core.geometryRecords.length / GEOMETRY_RECORD_BYTES);
        core.geometryUsed = first + count;
    }
    if (!growShared(tracer, core, core.meshRecords, U64(mesh + 1) * MESH_RECORD_BYTES, U64(core.meshCount) * MESH_RECORD_BYTES,
                    @"Ray tracing mesh records"))
    {
        why = "no memory for " + std::to_string(mesh + 1) + " mesh records";
        return false;
    }
    core.meshCapacity = U32(core.meshRecords.length / MESH_RECORD_BYTES);
    GeometryRecord* records = static_cast<GeometryRecord*>(core.geometryRecords.contents);
    for (U32 g = 0; g < count; ++g)
    {
        records[first + g] = placed[g].record;
    }
    meshes = static_cast<MeshRecord*>(core.meshRecords.contents);
    meshes[mesh].firstGeometry = first;
    meshes[mesh].geometryCount = count;
    return true;
}

/// One mesh's part of an update: refitted in place, or placed anew and built into a structure of its own.
struct API_AVAILABLE(macos(26.0)) MeshWork
{
    U32 mesh = 0;
    bool refit = false;
    bool append = false;
    MTLPrimitiveAccelerationStructureDescriptor* descriptor = nil;
    MTLAccelerationStructureSizes sizes{};
    std::vector<Placed> placed;      ///< placed anew (not a refit)
    std::vector<IdMTLBuffer> own;    ///< the buffers it was placed in
    U64 ownBytes = 0;
    U64 triangles = 0;
    bool refittable = false;
    std::string label;
    IdMTLAccelerationStructure structure = nil; ///< built anew
};

API_AVAILABLE(macos(26.0))
bool updateMeshesOf(TracerCore& tracer, const std::shared_ptr<SceneCore>& core, std::span<const MeshUpdate> updates,
                    std::span<const std::byte> faceRecords, const std::function<bool()>& between, UpdateStats& stats,
                    BuildStats& sceneStats, std::string& why)
{
    const Clock::time_point began = Clock::now();
    stats = UpdateStats{};
    if (!usable(tracer, why))
    {
        return false;
    }
    if (!faceRecords.empty() && faceRecords.size() % FACE_RECORD_BYTES != 0)
    {
        why = "the face records have " + std::to_string(faceRecords.size()) + " bytes";
        return false;
    }
    // Every update checked before anything is written: an append takes the next index, the others name a mesh there is.
    U32 next = core->meshCount;
    for (const MeshUpdate& update : updates)
    {
        const std::string name = "mesh " + std::to_string(update.mesh);
        if (update.change == MeshChange::Append ? update.mesh != next++ : update.mesh >= core->meshCount)
        {
            why = "an update names " + name + " where the scene has " + std::to_string(core->meshCount) + " meshes";
            return false;
        }
        if (update.desc.geometries.empty())
        {
            why = "the update of " + name + " has no geometry";
            return false;
        }
        for (size_t g = 0; g < update.desc.geometries.size(); ++g)
        {
            const std::string refusal = geometryRefusal(update.desc.geometries[g]);
            if (!refusal.empty())
            {
                why = "geometry " + std::to_string(g) + " of the update of " + name + " " + refusal;
                return false;
            }
        }
    }

    IdMTLDevice device = tracer.metal;
    const BuildLimits limits;
    U64 held = 0; ///< bytes this call holds beside the scene as it stood
    std::vector<MeshWork> work(updates.size());
    for (size_t u = 0; u < updates.size(); ++u)
    {
        const MeshUpdate& update = updates[u];
        MeshWork& w = work[u];
        w.mesh = update.mesh;
        w.append = update.change == MeshChange::Append;
        w.refittable = update.desc.refittable;
        w.label = update.desc.label.empty() ? "Ray tracing mesh " + std::to_string(update.mesh) : update.desc.label;
        for (const Geometry& geometry : update.desc.geometries)
        {
            w.triangles += geometry.indexCount / 3;
        }
        if (update.change == MeshChange::Refit)
        {
            const MeshState& state = core->meshStates[update.mesh];
            const std::string refusal = refitRefusal(update.desc, state);
            w.refit = refusal.empty();
            if (w.refit)
            {
                rewriteInPlace(update.desc, state);
                w.descriptor = describeMesh(update.desc, &state.placed);
            }
            else
            {
                LL_INFOS("LuminousRT") << "Ray tracing: mesh " << update.mesh << " is built again, not refitted: "
                                       << refusal << LL_ENDL;
            }
        }
        if (!w.refit)
        {
            Arena arena;
            arena.device = device;
            for (const Geometry& geometry : update.desc.geometries)
            {
                arena.left += streamBytes(geometry);
            }
            w.placed.resize(update.desc.geometries.size());
            for (size_t g = 0; g < update.desc.geometries.size(); ++g)
            {
                const std::string refusal = placeGeometry(arena, update.desc.geometries[g], w.placed[g]);
                if (!refusal.empty())
                {
                    why = "geometry " + std::to_string(g) + " of the update of mesh " + std::to_string(update.mesh) + " " +
                          refusal;
                    return false;
                }
            }
            w.own = arena.buffers;
            w.ownBytes = arena.bytes;
            held += arena.bytes;
            w.descriptor = describeMesh(update.desc, &w.placed);
        }
        w.sizes = [device accelerationStructureSizesWithDescriptor:w.descriptor];
    }

    // Batches as the build's: within one command buffer's triangles and the scratch the meshes of one share.
    struct Span { size_t first = 0, end = 0; U64 triangles = 0, scratch = 0; };
    std::vector<Span> spans;
    U64 scratchPeak = 0;
    for (size_t u = 0; u < work.size(); ++u)
    {
        const U64 scratch = alignUp(work[u].refit ? work[u].sizes.refitScratchBufferSize
                                                  : work[u].sizes.buildScratchBufferSize, 256);
        if (spans.empty() || spans.back().triangles + work[u].triangles > limits.batchTriangles ||
            spans.back().scratch + scratch > limits.scratchBytes)
        {
            spans.push_back({ u, u, 0, 0 });
        }
        spans.back().end = u + 1;
        spans.back().triangles += work[u].triangles;
        spans.back().scratch += scratch;
        scratchPeak = std::max(scratchPeak, spans.back().scratch);
    }
    IdMTLBuffer scratch = work.empty() ? nil : [device newBufferWithLength:std::max<U64>(scratchPeak, 256)
                                                                   options:MTLResourceStorageModePrivate];
    if (!work.empty() && !scratch)
    {
        why = "no memory for the update's scratch (" + std::to_string(scratchPeak >> 20) + " MB)";
        return false;
    }
    scratch.label = @"Ray tracing update scratch";
    held += scratch ? scratch.length : 0;
    stats.peakBytes = held;

    for (size_t b = 0; b < spans.size(); ++b)
    {
        const Span& span = spans[b];
        @autoreleasepool
        {
            std::shared_ptr<BuildHold> hold = std::make_shared<BuildHold>();
            hold->scene = core;
            hold->objects.push_back(scratch);
            for (size_t u = span.first; u < span.end; ++u)
            {
                MeshWork& w = work[u];
                for (IdMTLBuffer buffer : w.own)
                {
                    hold->objects.push_back(buffer);
                }
                if (w.refit)
                {
                    continue;
                }
                w.structure = [device newAccelerationStructureWithSize:w.sizes.accelerationStructureSize];
                if (!w.structure)
                {
                    why = "Metal refused the allocation of mesh " + std::to_string(w.mesh) + "'s structure (" +
                          std::to_string(w.sizes.accelerationStructureSize >> 20) + " MB)";
                    return false;
                }
                w.structure.label = metalString(w.label);
                hold->objects.push_back(w.structure);
                held += w.sizes.accelerationStructureSize;
            }
            stats.peakBytes = std::max(stats.peakBytes, held);

            IdMTLCommandBuffer buffer = newCommandBuffer(tracer, [NSString stringWithFormat:@"Ray tracing update %zu", b]);
            IdMTLStructureEncoder encoder = buffer ? [buffer accelerationStructureCommandEncoder] : nil;
            if (!encoder)
            {
                why = "Metal gave no encoder for update batch " + std::to_string(b);
                return false;
            }
            encoder.label = buffer.label;
            U64 scratchUsed = 0;
            for (size_t u = span.first; u < span.end; ++u)
            {
                const MeshWork& w = work[u];
                if (w.refit)
                {
                    [encoder refitAccelerationStructure:core->structures[w.mesh]
                                             descriptor:w.descriptor
                                            destination:nil
                                          scratchBuffer:scratch
                                    scratchBufferOffset:scratchUsed];
                    scratchUsed += alignUp(w.sizes.refitScratchBufferSize, 256);
                }
                else
                {
                    [encoder buildAccelerationStructure:w.structure
                                             descriptor:w.descriptor
                                          scratchBuffer:scratch
                                    scratchBufferOffset:scratchUsed];
                    scratchUsed += alignUp(w.sizes.buildScratchBufferSize, 256);
                }
            }
            [encoder endEncoding];
            F64 gpuMs = 0.0;
            if (!finished(tracer, buffer, "update batch " + std::to_string(b), hold, limits.waitMs, gpuMs, why))
            {
                return false;
            }
            stats.gpuMs += gpuMs;

            // The batch is done and nothing is in flight: the new structures and geometry take the old ones' places,
            // and the old ones leave the scene's set (a structure in one of the build's heaps leaves its room there).
            for (size_t u = span.first; u < span.end; ++u)
            {
                MeshWork& w = work[u];
                stats.triangles += w.triangles;
                if (w.refit)
                {
                    ++stats.refitted;
                    continue;
                }
                if (!writeMeshRecords(tracer, *core, w.mesh, w.placed, why))
                {
                    return false;
                }
                if (w.append)
                {
                    core->structures.push_back(w.structure);
                    core->meshStates.emplace_back();
                    core->meshTriangles.push_back(0);
                    core->meshCount = U32(core->structures.size());
                    ++stats.appended;
                }
                else
                {
                    IdMTLAccelerationStructure old = core->structures[w.mesh];
                    const auto found = std::find(core->unheaped.begin(), core->unheaped.end(), old);
                    if (found != core->unheaped.end())
                    {
                        core->residency.retire(old);
                        core->unheaped.erase(found);
                    }
                    core->structures[w.mesh] = w.structure;
                    for (IdMTLBuffer buffer : core->meshStates[w.mesh].own)
                    {
                        core->residency.retire(buffer);
                    }
                    ++stats.rebuilt;
                }
                MeshState& state = core->meshStates[w.mesh];
                state.placed = std::move(w.placed);
                state.own = std::move(w.own);
                state.refittable = w.refittable;
                core->meshTriangles[w.mesh] = w.triangles;
                core->unheaped.push_back(w.structure);
                core->residency.admit(w.structure, "ray tracing structure");
                for (IdMTLBuffer buffer : state.own)
                {
                    core->residency.admit(buffer, "ray tracing geometry");
                }
                core->topStale = true;
                w.structure = nil;
            }
        }
        if (between && b + 1 < spans.size())
        {
            bool goOn = false;
            try
            {
                goOn = between();
            }
            catch (...)
            {
                goOn = false;
            }
            if (!goOn)
            {
                why = "the update was stopped after batch " + std::to_string(b + 1) + " of " + std::to_string(spans.size());
                return false;
            }
        }
    }

    // The face records, the table larger when it grew.
    if (!faceRecords.empty())
    {
        if (!growShared(tracer, *core, core->faces, faceRecords.size(), 0, @"Ray tracing faces"))
        {
            why = "no memory for " + std::to_string(faceRecords.size() / FACE_RECORD_BYTES) + " face records";
            return false;
        }
        std::memcpy(core->faces.contents, faceRecords.data(), faceRecords.size());
        std::memset(static_cast<std::byte*>(core->faces.contents) + faceRecords.size(), 0,
                    core->faces.length - faceRecords.size());
        core->faceCount = U32(faceRecords.size() / FACE_RECORD_BYTES);
    }
    if (core->topStale)
    {
        NSMutableArray* instanced = [NSMutableArray arrayWithCapacity:core->structures.size()];
        for (IdMTLAccelerationStructure structure : core->structures)
        {
            [instanced addObject:structure];
        }
        core->instanced = instanced;
    }
    core->residency.commitIfChanged();
    sceneStats.meshes = core->meshCount;
    stats.wallMs = msSince(began);
    return true;
}

API_AVAILABLE(macos(26.0))
bool setTexturesOf(TracerCore& tracer, SceneCore& core, std::span<const TextureRef> refs, BuildStats& stats,
                   std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    if (!ensureStandins(tracer))
    {
        why = "no memory for the stand-in textures";
        return false;
    }
    const U64 need = FIRST_TEXTURE_SLOT + refs.size();
    if (need > core.textureCapacity)
    {
        // More textures than the table was made for: a larger one, and the scene args must take its new addresses.
        const U32 capacity = U32(alignUp(need * 2, 256));
        IdMTLBuffer table = newShared(tracer.metal, U64(capacity) * sizeof(MTLResourceID), @"Ray tracing texture table");
        IdMTLBuffer info = newShared(tracer.metal, U64(capacity) * 4, @"Ray tracing texture info");
        if (!table || !info)
        {
            why = "no memory for a texture table of " + std::to_string(capacity) + " slots";
            return false;
        }
        core.residency.retire(core.textureTable);
        core.residency.retire(core.textureInfo);
        core.textureTable = table;
        core.textureInfo = info;
        core.textureCapacity = capacity;
        core.residency.admit(table, "ray tracing texture table");
        core.residency.admit(info, "ray tracing texture info");
        LL_INFOS("LuminousRT") << "Ray tracing: the texture table grew to " << capacity << " slots" << LL_ENDL;
    }
    MTLResourceID* ids = static_cast<MTLResourceID*>(core.textureTable.contents);
    U32* info = static_cast<U32*>(core.textureInfo.contents);
    for (U32 s = 0; s < FIRST_TEXTURE_SLOT; ++s)
    {
        ids[s] = tracer.standins[s].gpuResourceID;
        info[s] = RT_TEX_STANDIN;
    }
    // Each texture as its RHI texture holds it now: a replaced Metal texture is read anew every traced frame. A texture
    // that is not 2D, or not resident through the viewer's set, gets its stand-in.
    std::vector<IdMTLTexture> held;
    held.reserve(refs.size());
    U32 bound = 0;
    U32 missing = 0;
    MetalResidency& viewer = tracer.device->residency();
    for (size_t i = 0; i < refs.size(); ++i)
    {
        const TextureRef& ref = refs[i];
        IdMTLTexture texture = ref.texture ? metalTexture(ref.texture) : nil;
        if (texture && (texture.textureType != MTLTextureType2D || !viewer.containsTexture(texture)))
        {
            texture = nil;
        }
        const size_t slot = FIRST_TEXTURE_SLOT + i;
        if (!texture)
        {
            const U32 standin = ref.standin == Standin::FlatNormal ? STANDIN_FLAT_NORMAL
                                : ref.standin == Standin::Clear    ? STANDIN_CLEAR
                                                                   : STANDIN_WHITE;
            ids[slot] = tracer.standins[standin].gpuResourceID;
            info[slot] = RT_TEX_STANDIN;
            missing += ref.texture ? 1 : 0;
            continue;
        }
        ids[slot] = texture.gpuResourceID;
        info[slot] = formatInfo(texture.pixelFormat);
        held.push_back(texture);
        ++bound;
    }
    core.frameTextures.swap(held);
    core.textureCount = U32(need);
    stats.texturesBound = bound;
    stats.texturesMissing = missing;
    return true;
}

API_AVAILABLE(macos(26.0))
bool setArgsOf(TracerCore& tracer, SceneCore& core, std::span<const std::byte> args, std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    if (args.size() != SCENE_ARGS_BYTES)
    {
        why = "the scene args have " + std::to_string(args.size()) + " bytes, not " + std::to_string(SCENE_ARGS_BYTES);
        return false;
    }
    SceneArgs given;
    std::memcpy(&given, args.data(), sizeof(given));
    if (given.layoutVersion != LAYOUT_VERSION)
    {
        why = "the scene args have layout version " + std::to_string(given.layoutVersion);
        return false;
    }
    std::memcpy(core.args.contents, args.data(), args.size());
    return true;
}

/// A scene buffer's bytes, written at once (usable() means nothing of the tracer's is on the GPU). The buffer grows
/// when the bytes do, the old one leaving the scene's set; what follows the bytes is zeroed, so a shorter table
/// leaves no stale records behind it.
API_AVAILABLE(macos(26.0))
bool setBufferOf(TracerCore& tracer, SceneCore& core, U32 slot, std::span<const std::byte> bytes, std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    if (slot < SLOT_SCENE_BUFFER_FIRST || slot > SLOT_SCENE_BUFFER_LAST)
    {
        why = "slot " + std::to_string(slot) + " is not a scene buffer's";
        return false;
    }
    __strong IdMTLBuffer& buffer = core.sceneBuffers[slot - SLOT_SCENE_BUFFER_FIRST];
    const U64 need = std::max<U64>(bytes.size(), SCENE_BUFFER_MIN_BYTES);
    if (!buffer || buffer.length < need)
    {
        IdMTLBuffer grown = newShared(tracer.metal, alignUp(need, 4096),
                                      metalString("Ray tracing scene buffer " + std::to_string(slot)));
        if (!grown)
        {
            why = "no memory for " + std::to_string(need) + " bytes at scene buffer slot " + std::to_string(slot);
            return false;
        }
        if (buffer)
        {
            core.residency.retire(buffer);
        }
        buffer = grown;
        core.residency.admit(buffer, "ray tracing scene buffer");
    }
    std::byte* cpu = static_cast<std::byte*>(buffer.contents);
    if (!bytes.empty())
    {
        std::memcpy(cpu, bytes.data(), bytes.size());
    }
    std::memset(cpu + bytes.size(), 0, buffer.length - bytes.size());
    return true;
}

// Kernels ----------------------------------------------------------------------------------------------------------

API_AVAILABLE(macos(26.0))
bool loadKernelsOf(TracerCore& tracer, const KernelSet& set, std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    if (set.layoutVersion != LAYOUT_VERSION)
    {
        why = "the kernels have layout version " + std::to_string(set.layoutVersion) + ", the backend " +
              std::to_string(LAYOUT_VERSION);
        return false;
    }
    if (set.source.text.empty() || set.kernels.empty())
    {
        why = "no kernel source or no kernels";
        return false;
    }
    const bool intersects = std::any_of(set.kernels.begin(), set.kernels.end(),
                                        [](const KernelDesc& kernel) { return kernel.intersects; });
    if (intersects && (set.maskedFunction.empty() || set.blendedFunction.empty()))
    {
        why = "an intersecting kernel without both intersection functions";
        return false;
    }
    if (tracer.status == CompileStatus::Pending)
    {
        return true; // the earlier load goes on
    }
    IdMTL4Compiler compiler = tracer.device->compiler();
    if (!compiler)
    {
        why = "Metal has no shader compiler";
        return false;
    }
    if (!ensureStandins(tracer))
    {
        why = "no memory for the stand-in textures";
        return false;
    }
    tracer.set = set;
    tracer.compile = std::make_shared<KernelState>();
    tracer.status = CompileStatus::Pending;
    tracer.log.clear();
    tracer.pipelinesAsked = false;
    tracer.kernels.clear();
    tracer.masked = nil;
    tracer.blended = nil;
    @autoreleasepool
    {
        // The viewer's options for native programs (MSL 4.0 and its math), with the defines as macros.
        MTLCompileOptions* options = metalCompileOptions(false);
        if (!set.source.defines.empty())
        {
            NSMutableDictionary<NSString*, NSObject*>* macros = [NSMutableDictionary new];
            for (const auto& [name, value] : set.source.defines)
            {
                macros[metalString(name)] = metalString(value);
            }
            options.preprocessorMacros = macros;
        }
        MTL4LibraryDescriptor* descriptor = [MTL4LibraryDescriptor new];
        descriptor.source = metalString(set.source.text);
        descriptor.options = options;
        descriptor.name = metalString(set.source.name);
        __block std::shared_ptr<KernelState> state = tracer.compile;
        [compiler newLibraryWithDescriptor:descriptor
                         completionHandler:^(IdMTLLibrary made, NSError* error) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->library = made;
                state->libraryDone = true;
                state->failed = !made;
                if (error)
                {
                    state->log = std::string(error.localizedDescription ? error.localizedDescription.UTF8String : "");
                }
            }
            state.reset();
        }];
    }
    LL_INFOS("LuminousRT") << "Ray tracing: compiling the kernels of '" << set.source.name << "'" << LL_ENDL;
    return true;
}

API_AVAILABLE(macos(26.0))
void failKernels(TracerCore& tracer, const std::string& why)
{
    tracer.status = CompileStatus::Failed;
    tracer.log = why;
    tracer.kernels.clear();
    LL_WARNS("LuminousRT") << "Ray tracing: the kernels of '" << tracer.set.source.name << "' failed: " << why << LL_ENDL;
}

/// Moves the kernels' compile on: once the library is there, the classic pipelines are asked for (those that
/// intersect with both intersection functions linked); once all are there, each intersecting one gets its table.
/// Main thread.
API_AVAILABLE(macos(26.0))
void advanceKernels(TracerCore& tracer)
{
    if (tracer.status != CompileStatus::Pending || !tracer.compile || !tracer.metal)
    {
        return;
    }
    std::shared_ptr<KernelState> state = tracer.compile;
    IdMTLLibrary library = nil;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->libraryDone || state->pending > 0)
        {
            return;
        }
        if (state->failed)
        {
            const std::string log = state->log;
            failKernels(tracer, log.empty() ? std::string("the library did not compile") : log);
            return;
        }
        library = state->library;
    }
    @autoreleasepool
    {
        if (!tracer.pipelinesAsked)
        {
            tracer.pipelinesAsked = true;
            const bool intersects = std::any_of(tracer.set.kernels.begin(), tracer.set.kernels.end(),
                                                [](const KernelDesc& kernel) { return kernel.intersects; });
            if (intersects)
            {
                tracer.masked = [library newFunctionWithName:metalString(tracer.set.maskedFunction)];
                tracer.blended = [library newFunctionWithName:metalString(tracer.set.blendedFunction)];
                if (!tracer.masked || !tracer.blended)
                {
                    failKernels(tracer, "the library has no intersection function '" +
                                            (tracer.masked ? tracer.set.blendedFunction : tracer.set.maskedFunction) + "'");
                    return;
                }
            }
            for (const KernelDesc& kernel : tracer.set.kernels)
            {
                IdMTLFunction function = [library newFunctionWithName:metalString(kernel.function)];
                if (!function)
                {
                    failKernels(tracer, "the library has no kernel '" + kernel.function + "'");
                    return;
                }
                MTLComputePipelineDescriptor* descriptor = [MTLComputePipelineDescriptor new];
                descriptor.computeFunction = function;
                descriptor.label = metalString(kernel.function);
                if (kernel.intersects)
                {
                    MTLLinkedFunctions* linked = [MTLLinkedFunctions linkedFunctions];
                    linked.functions = @[ tracer.masked, tracer.blended ];
                    descriptor.linkedFunctions = linked;
                }
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    ++state->pending;
                }
                __block std::shared_ptr<KernelState> waiting = state;
                const std::string name = kernel.function;
                [tracer.metal newComputePipelineStateWithDescriptor:descriptor
                                                            options:MTLPipelineOptionNone
                                                  completionHandler:^(IdMTLComputePipelineState made,
                                                                      MTLComputePipelineReflection* reflection,
                                                                      NSError* error) {
                    (void)reflection;
                    {
                        std::lock_guard<std::mutex> lock(waiting->mutex);
                        if (made)
                        {
                            waiting->pipelines[name] = made;
                        }
                        else
                        {
                            waiting->failed = true;
                            waiting->log += name + ": " +
                                            (error && error.localizedDescription ? error.localizedDescription.UTF8String
                                                                                 : "no pipeline") + "\n";
                        }
                        --waiting->pending;
                    }
                    waiting.reset();
                }];
            }
            return;
        }

        // Every pipeline is there: the kernels, and a table for each intersecting one (a table belongs to one pipeline),
        // entry FUNCTION_MASKED and FUNCTION_BLENDED; its buffer slot FUNCTION_SLOT_SCENE is the scene args, bound at
        // each submit.
        std::unordered_map<std::string, IdMTLComputePipelineState> pipelines;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            pipelines = state->pipelines;
        }
        std::unordered_map<std::string, Kernel> kernels;
        for (const KernelDesc& desc : tracer.set.kernels)
        {
            const auto found = pipelines.find(desc.function);
            if (found == pipelines.end() || !found->second)
            {
                failKernels(tracer, "no pipeline for '" + desc.function + "'");
                return;
            }
            Kernel kernel;
            kernel.pipeline = found->second;
            kernel.threads = desc.threadsPerThreadgroup;
            kernel.intersects = desc.intersects;
            if (desc.intersects)
            {
                MTLIntersectionFunctionTableDescriptor* tableDescriptor = [MTLIntersectionFunctionTableDescriptor new];
                tableDescriptor.functionCount = 2;
                kernel.table = [kernel.pipeline newIntersectionFunctionTableWithDescriptor:tableDescriptor];
                id<MTLFunctionHandle> masked = [kernel.pipeline functionHandleWithFunction:tracer.masked];
                id<MTLFunctionHandle> blended = [kernel.pipeline functionHandleWithFunction:tracer.blended];
                if (!kernel.table || !masked || !blended)
                {
                    failKernels(tracer, "no intersection function table for '" + desc.function + "'");
                    return;
                }
                kernel.table.label = metalString("Ray tracing functions of " + desc.function);
                [kernel.table setFunction:masked atIndex:FUNCTION_MASKED];
                [kernel.table setFunction:blended atIndex:FUNCTION_BLENDED];
            }
            kernels[desc.function] = kernel;
        }
        tracer.kernels.swap(kernels);
        tracer.status = CompileStatus::Ready;
        tracer.log.clear();
        LL_INFOS("LuminousRT") << "Ray tracing: " << tracer.kernels.size() << " kernels of '" << tracer.set.source.name
                               << "' are ready" << LL_ENDL;
    }
}

// Batches ----------------------------------------------------------------------------------------------------------

/// What a batch's command buffer reads beyond what its encoder was given, held by its handler.
struct API_AVAILABLE(macos(26.0)) BatchHold
{
    std::shared_ptr<SceneCore> scene;
    IdMTLBuffer constants = nil;
};

API_AVAILABLE(macos(26.0))
std::shared_ptr<SceneCore> coreOfScene(TracerCore& tracer, Scene* scene);

API_AVAILABLE(macos(26.0))
BatchReport submitBatch(TracerCore& tracer, const BatchDesc& batch, const std::function<void()>& during)
{
    BatchReport report;
    const Clock::time_point began = Clock::now();
    const auto refuse = [&report, &batch, began](const std::string& why)
    {
        report.status = Status::Refused;
        report.error = why;
        report.wallMs = msSince(began);
        LL_WARNS("LuminousRT") << "Ray tracing: batch '" << batch.label << "' refused: " << why << LL_ENDL;
        return report;
    };
    std::string why;
    if (!usable(tracer, why))
    {
        return refuse(why);
    }
    advanceKernels(tracer);
    if (tracer.status != CompileStatus::Ready)
    {
        return refuse("the kernels are not ready");
    }
    if (batch.dispatches.empty())
    {
        return refuse("no dispatch");
    }
    std::shared_ptr<SceneCore> core = coreOfScene(tracer, batch.scene);
    if (batch.scene && !core)
    {
        return refuse("the scene is not this tracer's");
    }

    // The checks, before anything is encoded.
    U64 constantBytes = 0;
    std::vector<const Kernel*> kernels;
    for (const Dispatch& dispatch : batch.dispatches)
    {
        const auto found = tracer.kernels.find(dispatch.kernel);
        if (found == tracer.kernels.end())
        {
            return refuse("no kernel '" + dispatch.kernel + "'");
        }
        const Kernel& kernel = found->second;
        kernels.push_back(&kernel);
        if ((dispatch.useScene || kernel.intersects) && !core)
        {
            return refuse("'" + dispatch.kernel + "' needs a scene");
        }
        if (dispatch.frameConstants.size() > NATIVE_BYTES_MAX)
        {
            return refuse("the frame constants of '" + dispatch.kernel + "' have " +
                          std::to_string(dispatch.frameConstants.size()) + " bytes");
        }
        constantBytes += alignUp(std::max<U64>(dispatch.frameConstants.size(), 16), CONSTANTS_ALIGN);
        const DispatchSize threads = dispatch.threadsPerGroup.count() > 1 ? dispatch.threadsPerGroup : kernel.threads;
        if (threads.count() == 0 || threads.count() > kernel.pipeline.maxTotalThreadsPerThreadgroup ||
            dispatch.grid.count() == 0)
        {
            return refuse("'" + dispatch.kernel + "' has a grid or threadgroup of no or too many threads");
        }
        for (const TextureBinding& binding : dispatch.textures)
        {
            if (binding.slot >= NATIVE_TEXTURE_SLOTS || !binding.texture || !metalTexture(binding.texture))
            {
                return refuse("no texture at slot " + std::to_string(binding.slot) + " of '" + dispatch.kernel + "'");
            }
            if (binding.access != Access::Read && !(binding.texture->desc().usage & TEXTURE_STORAGE))
            {
                return refuse("the texture at slot " + std::to_string(binding.slot) + " is written without storage use");
            }
        }
        for (const BufferBinding& binding : dispatch.buffers)
        {
            if (binding.slot < SLOT_FIRST_CALLER || binding.slot > SLOT_LAST || !binding.buffer ||
                !metalAllocation(binding.buffer).buffer)
            {
                return refuse("no buffer at slot " + std::to_string(binding.slot) + " of '" + dispatch.kernel + "'");
            }
            if ((dispatch.useScene || kernel.intersects) && binding.slot >= SLOT_SCENE_BUFFER_FIRST &&
                binding.slot <= SLOT_SCENE_BUFFER_LAST)
            {
                return refuse("slot " + std::to_string(binding.slot) + " of '" + dispatch.kernel +
                              "' is the scene's own buffer");
            }
            const BufferDesc& desc = binding.buffer->desc();
            if (desc.dynamic || binding.offset >= desc.size)
            {
                return refuse("the buffer at slot " + std::to_string(binding.slot) + " is dynamic or too small");
            }
            if (binding.access != Access::Read && !(desc.usage & BUFFER_STORAGE))
            {
                return refuse("the buffer at slot " + std::to_string(binding.slot) + " is written without storage use");
            }
        }
    }

    // Every scene buffer slot is bound in a dispatch with the scene: one never set gets its zeroed minimum.
    if (core)
    {
        for (U32 s = 0; s < SCENE_BUFFER_COUNT; ++s)
        {
            if (!core->sceneBuffers[s] && !setBufferOf(tracer, *core, SLOT_SCENE_BUFFER_FIRST + s, {}, why))
            {
                return refuse(why);
            }
        }
    }

    // The test time-out: a batch the caller marks reports TimedOut and runs nothing on the GPU.
    if (core)
    {
        ++core->submits;
    }
    if (batch.testTimedOut)
    {
        report.status = Status::TimedOut;
        report.error = "a test time-out at batch " + std::to_string(core ? core->submits : 0) + " (LuminousRTTestFail 2)";
        report.wallMs = msSince(began);
        markLost(tracer, report.error);
        return report;
    }

    // Each dispatch's frame constants at their own place in one buffer, the test's spin in its field.
    if (!tracer.constants || tracer.constants.length < constantBytes)
    {
        tracer.constants = newShared(tracer.metal, std::max(constantBytes, CONSTANTS_MIN_BYTES), @"Ray tracing constants");
        if (!tracer.constants)
        {
            return refuse("no memory for the frame constants");
        }
    }
    std::vector<U64> offsets;
    {
        std::byte* cpu = static_cast<std::byte*>(tracer.constants.contents);
        U64 at = 0;
        for (const Dispatch& dispatch : batch.dispatches)
        {
            offsets.push_back(at);
            if (!dispatch.frameConstants.empty())
            {
                std::memcpy(cpu + at, dispatch.frameConstants.data(), dispatch.frameConstants.size());
                if (batch.spin != 0 && dispatch.frameConstants.size() >= SPIN_OFFSET + sizeof(U32))
                {
                    const U32 spin = batch.spin;
                    std::memcpy(cpu + at + SPIN_OFFSET, &spin, sizeof(spin));
                }
            }
            at += alignUp(std::max<U64>(dispatch.frameConstants.size(), 16), CONSTANTS_ALIGN);
        }
    }

    std::shared_ptr<Report> sent;
    @autoreleasepool
    {
        if (core)
        {
            // The tables the kernels use are in the scene's set; its admissions are committed before the command buffer.
            for (const Kernel* kernel : kernels)
            {
                if (kernel->table && !core->residency.contains(kernel->table))
                {
                    core->residency.admit(kernel->table, "ray tracing function table");
                }
            }
            core->residency.commitIfChanged();
        }
        IdMTLCommandBuffer buffer = newCommandBuffer(tracer, metalString("Ray tracing " + batch.label));
        IdMTLComputeCommandEncoder encoder = buffer ? [buffer computeCommandEncoder] : nil;
        if (!buffer || !encoder)
        {
            report.status = Status::Failed;
            report.error = "Metal gave no command buffer for batch '" + batch.label + "'";
            report.wallMs = msSince(began);
            failureLine(tracer, report.error);
            return report;
        }
        encoder.label = buffer.label;
        for (size_t i = 0; i < batch.dispatches.size(); ++i)
        {
            const Dispatch& dispatch = batch.dispatches[i];
            const Kernel& kernel = *kernels[i];
            if (i > 0)
            {
                // What the dispatches before wrote is visible to this one, tracked or not.
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
            }
            [encoder setComputePipelineState:kernel.pipeline];
            [encoder setBuffer:tracer.constants offset:offsets[i] atIndex:SLOT_FRAME];
            if (dispatch.useScene || kernel.intersects)
            {
                [encoder setBuffer:core->args offset:0 atIndex:SLOT_SCENE];
                [encoder setAccelerationStructure:core->top atBufferIndex:SLOT_ACCEL];
                for (U32 s = 0; s < SCENE_BUFFER_COUNT; ++s)
                {
                    // setBuffer's tables (lights, grid, projectors, probe data); a slot never set holds zeros.
                    [encoder setBuffer:core->sceneBuffers[s] offset:0 atIndex:SLOT_SCENE_BUFFER_FIRST + s];
                }
                if (kernel.table)
                {
                    // Nothing of the tracer's is on the GPU, so the table's binding can change between command buffers.
                    [kernel.table setBuffer:core->args offset:0 atIndex:FUNCTION_SLOT_SCENE];
                    [encoder setIntersectionFunctionTable:kernel.table atBufferIndex:SLOT_FUNCTIONS];
                }
            }
            for (const TextureBinding& binding : dispatch.textures)
            {
                [encoder setTexture:metalTexture(binding.texture) atIndex:binding.slot];
            }
            for (const BufferBinding& binding : dispatch.buffers)
            {
                const MetalAllocation allocation = metalAllocation(binding.buffer);
                [encoder setBuffer:allocation.buffer offset:allocation.offset + binding.offset atIndex:binding.slot];
            }
            const DispatchSize threads = dispatch.threadsPerGroup.count() > 1 ? dispatch.threadsPerGroup : kernel.threads;
            [encoder dispatchThreads:MTLSizeMake(dispatch.grid.x, dispatch.grid.y, dispatch.grid.z)
               threadsPerThreadgroup:MTLSizeMake(threads.x, threads.y, threads.z)];
        }
        [encoder endEncoding];
        std::shared_ptr<BatchHold> hold = std::make_shared<BatchHold>();
        hold->scene = core;
        hold->constants = tracer.constants;
        sent = commitReported(tracer, buffer, hold);
    }

    Report ended;
    const U32 waitMs = std::max<U32>(batch.waitMs, 1);
    if (!awaitSliced(*tracer.reports, sent, waitMs, during, ended))
    {
        report.status = Status::NoReport;
        report.error = "batch '" + batch.label + "' gave no report within " + std::to_string(waitMs) + " ms";
        report.wallMs = msSince(began);
        markLost(tracer, report.error);
        return report;
    }
    report.wallMs = msSince(began);
    report.gpuMs = gpuMsOf(ended) + std::max(batch.testExtraMs, 0.0);
    if (ended.status != MTLCommandBufferStatusCompleted)
    {
        report.error = "batch '" + batch.label + "' failed on the GPU: " + ended.error;
        if (ended.timeout)
        {
            report.status = Status::TimedOut;
            markLost(tracer, report.error);
        }
        else
        {
            report.status = Status::Failed;
            if (ended.losesDevice)
            {
                markLost(tracer, report.error);
            }
            else
            {
                failureLine(tracer, report.error);
            }
        }
        return report;
    }
    const std::string ran = "batch '" + batch.label + "' ran " + std::to_string(U64(report.gpuMs)) + " ms on the GPU" +
                            (batch.testExtraMs > 0.0 ? " (" + std::to_string(U64(batch.testExtraMs)) +
                                                           " ms of it added for a test)"
                                                     : std::string());
    if (report.gpuMs > OVERRAN_MS)
    {
        report.status = Status::Overran;
        report.error = ran + ", over " + std::to_string(U64(OVERRAN_MS)) + " ms";
        LL_WARNS("LuminousRT") << "Ray tracing: " << report.error << LL_ENDL;
        return report;
    }
    report.status = Status::Done;
    if (report.gpuMs > SLOW_MS)
    {
        report.slow = true;
        report.error = ran + ", over " + std::to_string(U64(SLOW_MS)) + " ms";
        LL_WARNS("LuminousRT") << "Ray tracing: " << report.error << "; its rays are kept" << LL_ENDL;
    }
    return report;
}

/// The list in batches: one command buffer at a time, the caller's poll between batches and during long waits, each
/// next batch sized from the GPU time the last one took per entry (aimed at targetMs, at most GROW times the last).
/// The first batch is the small one, and the one after a batch over BATCH_MAX_MS is no larger. A slow batch (over
/// SLOW_MS) is kept; SLOW_IN_A_ROW of them in a row end the list Overran.
API_AVAILABLE(macos(26.0))
ListResult traceListOf(TracerCore& tracer, const ListDesc& list)
{
    ListResult result;
    const Clock::time_point began = Clock::now();
    if (list.count == 0)
    {
        result.complete = true;
        return result;
    }
    if (!list.make)
    {
        result.worst = Status::Refused;
        result.error = "no batches";
        return result;
    }
    const F64 target = std::clamp<F64>(list.targetMs, 1.0, BATCH_MAX_MS);
    const U32 most = std::max<U32>(list.maxBatch, 1);
    const U32 first = std::clamp<U32>(list.firstBatch, 1, most);
    bool stop = false;
    const auto poll = [&list, &stop, &result]()
    {
        if (!list.poll || stop)
        {
            return;
        }
        try
        {
            stop = list.poll() == Poll::Stop;
        }
        catch (...)
        {
            // any type, read by name (currentError); the list fails with the text, it does not merely stop
            const CurrentError error = currentError();
            stop = true;
            result.worst = worse(result.worst, Status::Refused);
            result.error = (error.memory ? "not enough memory: the poll ended with " : "the poll ended with ") + error.text();
        }
    };
    U32 size = first;
    U32 slowInRow = 0;
    while (result.done < list.count && !stop)
    {
        const U32 count = std::min(size, list.count - result.done);
        BatchDesc batch;
        try
        {
            batch = list.make(result.done, count);
        }
        catch (...)
        {
            // any type, read by name (currentError); the list fails with the text, it does not merely stop
            const CurrentError error = currentError();
            stop = true;
            result.worst = worse(result.worst, Status::Refused);
            result.error = (error.memory ? "not enough memory: making a batch ended with " : "making a batch ended with ") +
                           error.text();
            break;
        }
        const BatchReport report = submitBatch(tracer, batch, poll);
        ++result.batches;
        result.gpuMs += report.gpuMs;
        result.maxBatchMs = std::max(result.maxBatchMs, report.gpuMs);
        result.worst = worse(result.worst, report.status);
        if (report.status != Status::Done)
        {
            result.error = report.error;
            break;
        }
        result.done += count;
        if (report.slow)
        {
            ++result.slow;
            if (++slowInRow >= SLOW_IN_A_ROW)
            {
                result.worst = worse(result.worst, Status::Overran);
                result.error = std::to_string(SLOW_IN_A_ROW) + " batches in a row ran over " +
                               std::to_string(U64(SLOW_MS)) + " ms on the GPU, the last: " + report.error;
                LL_WARNS("LuminousRT") << "Ray tracing: " << result.error << LL_ENDL;
                break;
            }
        }
        else
        {
            slowInRow = 0;
        }
        poll();
        if (report.gpuMs > 0.0)
        {
            const F64 perEntry = report.gpuMs / F64(count);
            size = U32(std::clamp(target / perEntry, 1.0, std::min(F64(count) * GROW, F64(most))));
            if (report.gpuMs > BATCH_MAX_MS)
            {
                size = std::min(size, first);
            }
        }
        else
        {
            size = U32(std::min<U64>(U64(count) * 2, most));
        }
    }
    result.stopped = stop;
    result.complete = result.done == list.count && result.worst == Status::Done;
    result.wallMs = msSince(began);
    LL_DEBUGS("LuminousRT") << "Ray tracing list: " << result.done << " of " << list.count << " entries in "
                            << result.batches << " batches (" << result.slow << " slow), " << result.gpuMs
                            << " ms on the GPU (longest " << result.maxBatchMs << " ms), " << result.wallMs << " ms in all"
                            << (result.complete ? "" : result.stopped ? ", stopped" : ", cut short") << LL_ENDL;
    return result;
}

API_AVAILABLE(macos(26.0))
bool handOffOf(TracerCore& tracer, std::string& why)
{
    if (!usable(tracer, why))
    {
        return false;
    }
    // The viewer sends what it has recorded; its queue signals the event when the GPU has finished that, and the CPU
    // waits for it here with the device's limit, so the first batch of the frame finds the viewer's work done.
    const MetalDevice::HandOff viewer = tracer.device->sendForHandOff();
    if (!viewer.event)
    {
        why = "the viewer's frame could not be sent";
        return false;
    }
    const U32 limit = tracer.device->waitLimitMs();
    if (![viewer.event waitUntilSignaledValue:viewer.value timeoutMS:limit])
    {
        why = "the viewer's frame did not finish on the GPU within " + std::to_string(limit) + " ms";
        LL_WARNS("LuminousRT") << "Ray tracing: " << why << LL_ENDL;
        return false;
    }
    return true;
}

API_AVAILABLE(macos(26.0))
bool readOf(TracerCore& tracer, Buffer& buffer, U64 offset, std::span<std::byte> out)
{
    if (inFlight(*tracer.reports) != 0 || offset + out.size() > buffer.desc().size)
    {
        return false;
    }
    const MetalAllocation allocation = metalAllocation(&buffer);
    if (!allocation.buffer || !allocation.buffer.contents)
    {
        return false;
    }
    std::memcpy(out.data(), static_cast<const std::byte*>(allocation.buffer.contents) + allocation.offset + offset,
                out.size());
    return true;
}

/// What an alpha read's command buffer holds until its handler has run.
struct API_AVAILABLE(macos(26.0)) AlphaHold
{
    IdMTLBuffer words = nil;
    std::vector<IdMTLTexture> textures;
};

/// Whether the alpha kernel's sample reads a texture of this pixel format as float: integer, depth, stencil and
/// packed video formats do not.
bool readsAsFloat(MTLPixelFormat format)
{
    switch (format)
    {
    case MTLPixelFormatInvalid:
    case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
    case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint: case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint:
    case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatGBGR422: case MTLPixelFormatBGRG422:
    case MTLPixelFormatDepth16Unorm: case MTLPixelFormatDepth32Float: case MTLPixelFormatStencil8:
    case MTLPixelFormatDepth32Float_Stencil8: case MTLPixelFormatX32_Stencil8:
        return false;
    default:
        return true;
    }
}

/// The lowest and highest alpha of each texture's level 0: one dispatch of the alpha-range kernel per texture, each
/// into its own two words (255 and 0 to start), in command buffers of at most ALPHA_BATCH_TEXELS texels, each waited
/// for on the CPU. The viewer's recorded work is sent and finished first, so a texture's upload is done before it is
/// read (a new texture holds whatever its memory held until then).
API_AVAILABLE(macos(26.0))
bool alphaRangesOf(TracerCore& tracer, std::span<Texture* const> textures, std::span<AlphaRange> out, std::string& why)
{
    if (out.size() < textures.size())
    {
        why = "room for " + std::to_string(out.size()) + " alpha ranges, not " + std::to_string(textures.size());
        return false;
    }
    std::fill(out.begin(), out.begin() + textures.size(), AlphaRange{});
    if (textures.empty())
    {
        return true;
    }
    if (!usable(tracer, why))
    {
        return false;
    }
    advanceKernels(tracer);
    if (tracer.status != CompileStatus::Ready)
    {
        why = "the kernels are not ready";
        return false;
    }
    const auto found = tracer.kernels.find(ALPHA_RANGE_KERNEL);
    if (found == tracer.kernels.end())
    {
        why = std::string("no kernel '") + ALPHA_RANGE_KERNEL + "'";
        return false;
    }
    const Kernel& kernel = found->second;
    DispatchSize threads = kernel.threads.count() > 1 ? kernel.threads : DispatchSize{ 16, 16, 1 };
    if (threads.count() > kernel.pipeline.maxTotalThreadsPerThreadgroup)
    {
        threads = DispatchSize{ U32(kernel.pipeline.threadExecutionWidth), 1, 1 };
    }

    // The textures a sample can read: 2D, with memory, sampled by shaders, of a pixel format that reads as float.
    // Any other stays not valid; a pixel format refused is named once.
    std::vector<std::pair<size_t, IdMTLTexture>> reads;
    for (size_t i = 0; i < textures.size(); ++i)
    {
        IdMTLTexture texture = textures[i] ? metalTexture(textures[i]) : nil;
        if (texture && !readsAsFloat(texture.pixelFormat))
        {
            static std::unordered_set<NSUInteger> told;
            if (told.insert(NSUInteger(texture.pixelFormat)).second)
            {
                LL_INFOS("LuminousRT") << "Ray tracing: textures of pixel format " << U32(texture.pixelFormat)
                                       << " do not read as float; their alpha stays unread" << LL_ENDL;
            }
            continue;
        }
        if (texture && texture.textureType == MTLTextureType2D && texture.storageMode != MTLStorageModeMemoryless &&
            (texture.usage & MTLTextureUsageShaderRead) && texture.width > 0 && texture.height > 0)
        {
            reads.emplace_back(i, texture);
        }
    }
    if (reads.empty())
    {
        return true;
    }
    if (!handOffOf(tracer, why))
    {
        why = "before the alpha read: " + why;
        return false;
    }

    size_t first = 0;
    while (first < reads.size())
    {
        // One command buffer: textures from first until the texel limit (at least one).
        size_t end = first;
        U64 texels = 0;
        while (end < reads.size() && (end == first || texels + U64(reads[end].second.width) * reads[end].second.height <=
                                                          ALPHA_BATCH_TEXELS))
        {
            texels += U64(reads[end].second.width) * reads[end].second.height;
            ++end;
        }
        std::shared_ptr<AlphaHold> hold = std::make_shared<AlphaHold>();
        hold->words = newShared(tracer.metal, (end - first) * 2 * sizeof(U32), @"Ray tracing alpha ranges");
        if (!hold->words)
        {
            why = "no memory for the alpha ranges";
            return false;
        }
        U32* words = static_cast<U32*>(hold->words.contents);
        for (size_t r = first; r < end; ++r)
        {
            words[(r - first) * 2] = 255;
            words[(r - first) * 2 + 1] = 0;
        }
        F64 gpuMs = 0.0;
        @autoreleasepool
        {
            IdMTLCommandBuffer buffer = newCommandBuffer(tracer, @"Ray tracing alpha ranges");
            IdMTLComputeCommandEncoder encoder = buffer ? [buffer computeCommandEncoder] : nil;
            if (!buffer || !encoder)
            {
                why = "Metal gave no command buffer for the alpha ranges";
                failureLine(tracer, why);
                return false;
            }
            encoder.label = buffer.label;
            [encoder setComputePipelineState:kernel.pipeline];
            for (size_t r = first; r < end; ++r)
            {
                IdMTLTexture texture = reads[r].second;
                hold->textures.push_back(texture);
                [encoder setTexture:texture atIndex:0];
                [encoder setBuffer:hold->words offset:(r - first) * 2 * sizeof(U32) atIndex:ALPHA_RANGE_SLOT];
                [encoder dispatchThreads:MTLSizeMake(texture.width, texture.height, 1)
                   threadsPerThreadgroup:MTLSizeMake(threads.x, threads.y, 1)];
            }
            [encoder endEncoding];
            if (!finished(tracer, buffer, "the alpha ranges", hold, ALPHA_WAIT_MS, gpuMs, why))
            {
                return false;
            }
        }
        for (size_t r = first; r < end; ++r)
        {
            const U32 low = words[(r - first) * 2];
            const U32 high = words[(r - first) * 2 + 1];
            AlphaRange& range = out[reads[r].first];
            range.minAlpha = U8(std::min<U32>(low, 255));
            range.maxAlpha = U8(std::min<U32>(high, 255));
            range.valid = low <= high;
        }
        first = end;
    }
    return true;
}

/// Lets go of the tracer's Metal objects once nothing of its own is on the GPU (or after the device's wait limit);
/// every call after it is refused. Main thread.
API_AVAILABLE(macos(26.0))
void releaseTracerCore(TracerCore& tracer)
{
    if (tracer.released)
    {
        return;
    }
    {
        const U32 limit = tracer.device ? tracer.device->waitLimitMs() : METAL_WAIT_MS;
        std::unique_lock<std::mutex> lock(tracer.reports->mutex);
        if (!tracer.reports->changed.wait_for(lock, std::chrono::milliseconds(limit),
                                              [&tracer]() { return tracer.reports->inFlight == 0; }))
        {
            LL_WARNS("LuminousRT") << "Ray tracing: " << tracer.reports->inFlight
                                   << " command buffer(s) still on the GPU as the tracer is released" << LL_ENDL;
        }
    }
    for (const std::weak_ptr<SceneCore>& scene : tracer.scenes)
    {
        if (std::shared_ptr<SceneCore> core = scene.lock())
        {
            detachScene(tracer, *core);
        }
    }
    tracer.scenes.clear();
    for (const std::shared_ptr<SceneCore>& core : tracer.retired)
    {
        detachScene(tracer, *core);
    }
    tracer.retired.clear();
    if (tracer.device && tracer.queue)
    {
        tracer.device->residency().detachClassic(tracer.queue);
    }
    tracer.kernels.clear();
    tracer.compile.reset();
    tracer.masked = nil;
    tracer.blended = nil;
    for (__strong IdMTLTexture& standin : tracer.standins)
    {
        standin = nil;
    }
    tracer.constants = nil;
    tracer.queue = nil;
    tracer.device = nullptr;
    tracer.status = CompileStatus::Failed;
    tracer.log = "the ray tracer has been released";
    tracer.released = true;
    LL_INFOS("LuminousRT") << "Ray tracing: the tracer is released" << LL_ENDL;
}

// The RHI objects ----------------------------------------------------------------------------------------------------

class API_AVAILABLE(macos(26.0)) MetalScene final : public Scene
{
public:
    MetalScene(std::shared_ptr<TracerCore> tracer, std::shared_ptr<SceneCore> core, const BuildStats& stats)
    :   mTracer(std::move(tracer)), mCore(std::move(core)), mStats(stats)
    {
    }

    ~MetalScene() override
    {
        // The memory goes once the queue is idle; the scene's set leaves the queue then.
        retireScene(*mTracer, std::move(mCore));
    }

    const BuildStats& stats() const override { return mStats; }
    U64 bytes() const override { return mCore ? bytesOf(*mCore) : 0; }

    bool setInstances(std::span<const Instance> instances, std::span<const std::byte> records,
                      std::string& why) override
    {
        return setInstancesOf(*mTracer, mCore, instances, records, mStats, why);
    }

    bool updateMeshes(std::span<const MeshUpdate> updates, std::span<const std::byte> faceRecords,
                      const std::function<bool()>& between, UpdateStats& stats, std::string& why) override
    {
        // Held for the update: `between` runs viewer code, which may let go of this scene meanwhile
        const std::shared_ptr<TracerCore> tracer = mTracer;
        const std::shared_ptr<SceneCore> core = mCore;
        return updateMeshesOf(*tracer, core, updates, faceRecords, between, stats, mStats, why);
    }

    bool setTextures(std::span<const TextureRef> refs, std::string& why) override
    {
        return setTexturesOf(*mTracer, *mCore, refs, mStats, why);
    }

    bool setSceneArgs(std::span<const std::byte> args, std::string& why) override
    {
        return setArgsOf(*mTracer, *mCore, args, why);
    }

    bool setBuffer(U32 slot, std::span<const std::byte> bytes, std::string& why) override
    {
        return setBufferOf(*mTracer, *mCore, slot, bytes, why);
    }

    Addresses addresses() const override { return addressesOf(*mCore); }

    const TracerCore* tracer() const { return mTracer.get(); }
    const std::shared_ptr<SceneCore>& core() const { return mCore; }

private:
    std::shared_ptr<TracerCore> mTracer;
    std::shared_ptr<SceneCore> mCore;
    BuildStats mStats;
};

std::shared_ptr<SceneCore> coreOfScene(TracerCore& tracer, Scene* scene)
{
    // Only this file makes scenes; the tracer that built one is the only one that takes it.
    MetalScene* metal = static_cast<MetalScene*>(scene);
    return metal && metal->tracer() == &tracer ? metal->core() : nullptr;
}

class API_AVAILABLE(macos(26.0)) MetalTracer final : public Tracer
{
public:
    explicit MetalTracer(std::shared_ptr<TracerCore> core) : mCore(std::move(core)) {}
    ~MetalTracer() override { releaseTracerCore(*mCore); }

    bool loadKernels(const KernelSet& set, std::string& why) override { return loadKernelsOf(*mCore, set, why); }

    CompileStatus kernelStatus() const override
    {
        advanceKernels(*mCore);
        return mCore->status;
    }

    std::string kernelLog() const override { return mCore->log; }

    Estimate estimate(const SceneDesc& desc) const override { return estimateScene(*mCore, desc); }

    Ref<Scene> build(const SceneDesc& desc, const BuildLimits& limits, const std::function<bool()>& between,
                     std::string& why) override
    {
        return buildScene(mCore, desc, limits, between, why);
    }

    bool handOff(std::string& why) override { return handOffOf(*mCore, why); }

    BatchReport submit(const BatchDesc& batch) override { return submitBatch(*mCore, batch, std::function<void()>()); }

    ListResult traceList(const ListDesc& list) override { return traceListOf(*mCore, list); }

    bool read(Buffer& buffer, U64 offset, std::span<std::byte> out) override
    {
        return readOf(*mCore, buffer, offset, out);
    }

    bool alphaRanges(std::span<Texture* const> textures, std::span<AlphaRange> out, std::string& why) override
    {
        return alphaRangesOf(*mCore, textures, out, why);
    }

    bool lost() const override
    {
        return mCore->lost || mCore->released || (mCore->device && mCore->device->deviceLost());
    }

    void collect() override { reap(*mCore); }

    U64 bytes() const override
    {
        U64 bytes = 0;
        for (const auto& [name, kernel] : mCore->kernels)
        {
            bytes += kernel.table ? kernel.table.allocatedSize : 0;
        }
        for (IdMTLTexture standin : mCore->standins)
        {
            bytes += standin ? standin.allocatedSize : 0;
        }
        bytes += mCore->constants ? mCore->constants.allocatedSize : 0;
        return bytes;
    }

private:
    std::shared_ptr<TracerCore> mCore;
};

Ref<Scene> buildScene(const std::shared_ptr<TracerCore>& held, const SceneDesc& desc, const BuildLimits& limits,
                      const std::function<bool()>& between, std::string& why)
{
    TracerCore& tracer = *held;
    const Clock::time_point wallStart = Clock::now();
    if (!usable(tracer, why))
    {
        return nullptr;
    }
    if (testFailure() == TEST_BUILD)
    {
        why = "a test failure of the build (LuminousRTTestFail 1)";
        LL_WARNS("LuminousRT") << "Ray tracing: " << why << LL_ENDL;
        return nullptr;
    }
    why = sceneRefusal(desc);
    if (!why.empty())
    {
        return nullptr;
    }
    IdMTLDevice device = tracer.metal;
    const U64 allocatedBefore = device.currentAllocatedSize;
    const size_t meshCount = desc.meshes.size();
    const U32 instanceCount = U32(desc.instances.size());
    BuildStats stats{};

    std::shared_ptr<SceneCore> core = std::make_shared<SceneCore>();
    const auto fail = [&tracer, &core, &why](const std::string& reason) -> Ref<Scene>
    {
        why = reason;
        LL_WARNS("LuminousRT") << "Ray tracing: no scene: " << reason << LL_ENDL;
        retireScene(tracer, std::move(core));
        return nullptr;
    };
    if (!core->residency.create(device, "Ray tracing scene") || !core->residency.attachClassic(tracer.queue))
    {
        return fail("Metal gave no residency set for the scene");
    }
    core->attached = true;
    tracer.scenes.push_back(core);
    core->meshCount = U32(meshCount);
    core->faceCount = U32(desc.faceRecords.size() / FACE_RECORD_BYTES);

    // The geometry, copied for the builds and for the kernels: positions, normals and tangents 16 bytes a vertex,
    // colours 4, the indices as given, and each triangle's data.
    Clock::time_point start = Clock::now();
    Arena arena;
    arena.device = device;
    U64 geometryCount = 0;
    for (const Mesh& mesh : desc.meshes)
    {
        for (const Geometry& geometry : mesh.geometries)
        {
            arena.left += streamBytes(geometry);
        }
        geometryCount += mesh.geometries.size();
    }
    std::vector<std::vector<Placed>> placed(meshCount);
    core->meshTriangles.assign(meshCount, 0);
    for (size_t m = 0; m < meshCount; ++m)
    {
        const Mesh& mesh = desc.meshes[m];
        placed[m].resize(mesh.geometries.size());
        for (size_t g = 0; g < mesh.geometries.size(); ++g)
        {
            const std::string refusal = placeGeometry(arena, mesh.geometries[g], placed[m][g]);
            if (!refusal.empty())
            {
                return fail("geometry " + std::to_string(g) + " of mesh " + std::to_string(m) + " " + refusal);
            }
            core->meshTriangles[m] += placed[m][g].record.triangleCount;
        }
        stats.triangles += core->meshTriangles[m];
    }
    core->arenas = arena.buffers;

    // The geometry records in mesh order, and each mesh's first and count: a hit's record is
    // meshes[mesh].firstGeometry + geometry_id.
    core->geometryRecords = newShared(device, geometryCount * GEOMETRY_RECORD_BYTES, @"Ray tracing geometry records");
    core->meshRecords = newShared(device, meshCount * MESH_RECORD_BYTES, @"Ray tracing mesh records");
    if (!core->geometryRecords || !core->meshRecords)
    {
        return fail("no memory for the geometry records");
    }
    {
        GeometryRecord* records = static_cast<GeometryRecord*>(core->geometryRecords.contents);
        MeshRecord* meshes = static_cast<MeshRecord*>(core->meshRecords.contents);
        U32 next = 0;
        for (size_t m = 0; m < meshCount; ++m)
        {
            meshes[m].firstGeometry = next;
            meshes[m].geometryCount = U32(placed[m].size());
            for (const Placed& p : placed[m])
            {
                records[next++] = p.record;
            }
        }
    }
    core->geometryCapacity = U32(core->geometryRecords.length / GEOMETRY_RECORD_BYTES);
    core->geometryUsed = U32(geometryCount);
    core->meshCapacity = U32(core->meshRecords.length / MESH_RECORD_BYTES);
    stats.geometryBytes = arena.bytes + core->geometryRecords.length + core->meshRecords.length;
    stats.copyMs = msSince(start);

    // Metal's sizes, and the batches.
    std::vector<MTLPrimitiveAccelerationStructureDescriptor*> descriptors(meshCount, nil);
    std::vector<U8> refittable(meshCount, 0);
    for (size_t m = 0; m < meshCount; ++m)
    {
        descriptors[m] = describeMesh(desc.meshes[m], &placed[m]);
        refittable[m] = desc.meshes[m].refittable ? 1 : 0;
    }
    MeshSizes sizes;
    sizeMeshes(device, descriptors, core->meshTriangles, refittable, limits, sizes);
    stats.builtBytes = sizes.built;
    // The refittable meshes as the estimate sizes them, without their buffers: what that leaves out of their
    // structures, measured (the estimate takes it as their triangle data)
    for (size_t m = 0; m < meshCount; ++m)
    {
        if (refittable[m])
        {
            const MTLAccelerationStructureSizes bare =
                [device accelerationStructureSizesWithDescriptor:describeMesh(desc.meshes[m], nullptr)];
            stats.triangleDataBytes += S64(sizes.sizes[m].accelerationStructureSize) - S64(bare.accelerationStructureSize);
        }
    }
    {
        // What the build asks for at most against the device's recommended working set less what it holds now.
        const U64 bound = sizes.scratchPeak + sizes.built + sizes.largestHeap;
        const U64 workingSet = device.recommendedMaxWorkingSetSize;
        const U64 allocated = device.currentAllocatedSize;
        const U64 room = workingSet > allocated ? workingSet - allocated : 0;
        LL_INFOS("LuminousRT") << "Ray tracing: the build asks for at most " << (bound >> 20) << " MB beside "
                               << (arena.bytes >> 20) << " MB of geometry; the device holds " << (allocated >> 20)
                               << " MB of its recommended " << (workingSet >> 20) << " MB" << LL_ENDL;
        if (bound > room)
        {
            LL_WARNS("LuminousRT") << "Ray tracing: the build may ask for " << ((bound - room) >> 20)
                                   << " MB more than the device recommends holding" << LL_ENDL;
        }
    }
    IdMTLBuffer scratch = [device newBufferWithLength:std::max<U64>(sizes.scratchPeak, 256)
                                              options:MTLResourceStorageModePrivate];
    IdMTLBuffer compactedSizes = newShared(device, std::max<size_t>(sizes.mostMeshes, 1) * sizeof(U64),
                                           @"Ray tracing compacted sizes");
    if (!scratch || !compactedSizes)
    {
        return fail("no memory for the builds' scratch (" + std::to_string(sizes.scratchPeak >> 20) + " MB)");
    }
    scratch.label = @"Ray tracing build scratch";
    stats.scratchBytes = scratch.length;
    core->structures.assign(meshCount, nil);

    // Batch by batch: build into a heap of the batch's own, read what compaction leaves, compact into a heap that stays,
    // and let the first heap go. So the most held at once is the scene so far and one batch before compaction. Each
    // step is a command buffer of its own that the CPU waits for. A refittable mesh is built into memory of its own
    // and kept as built: a refit needs the structure it was built as.
    U64 kept = 0;
    for (size_t b = 0; b < sizes.batches.size(); ++b)
    {
        const Batch& batch = sizes.batches[b];
        const size_t count = batch.end - batch.first;
        F64 batchMs = 0.0;
        @autoreleasepool
        {
            std::vector<IdMTLAccelerationStructure> built(count, nil);
            IdMTLHeap buildHeap =
                batch.heap ? newStructureHeap(device, batch.heap, [NSString stringWithFormat:@"Ray tracing build %zu", b]) : nil;
            U64 building = buildHeap ? buildHeap.size : 0;
            std::shared_ptr<BuildHold> hold = std::make_shared<BuildHold>();
            hold->scene = core;
            hold->objects.push_back(scratch);
            hold->objects.push_back(compactedSizes);
            if (buildHeap)
            {
                hold->objects.push_back(buildHeap);
            }
            for (size_t i = 0; i < count; ++i)
            {
                const size_t m = batch.first + i;
                if (limits.testRefuseAllocation)
                {
                    // The test: this allocation is taken as Metal's refusal; what the build made goes with the scene.
                    return fail("Metal refused the allocation of mesh " + std::to_string(m) +
                                "'s structure (a test: LuminousRTTestFail 6)");
                }
                const U64 size = sizes.sizes[m].accelerationStructureSize;
                if (refittable[m])
                {
                    built[i] = [device newAccelerationStructureWithSize:size];
                    kept += built[i] ? size : 0;
                }
                else
                {
                    built[i] = buildHeap ? [buildHeap newAccelerationStructureWithDescriptor:descriptors[m]] : nil;
                    if (!built[i])
                    {
                        // The heap gave none: memory of its own
                        built[i] = [device newAccelerationStructureWithSize:size];
                        building += size;
                    }
                }
                if (!built[i])
                {
                    return fail("Metal refused the allocation of mesh " + std::to_string(m) + "'s structure (" +
                                std::to_string(size >> 20) + " MB) in batch " + std::to_string(b));
                }
                hold->objects.push_back(built[i]);
            }
            stats.peakBytes = std::max<U64>(stats.peakBytes, stats.geometryBytes + scratch.length + kept + building);

            // The builds, each with its own part of the scratch.
            F64 gpuMs = 0.0;
            {
                IdMTLCommandBuffer buffer = newCommandBuffer(tracer, [NSString stringWithFormat:@"Ray tracing build %zu", b]);
                IdMTLStructureEncoder encoder = buffer ? [buffer accelerationStructureCommandEncoder] : nil;
                if (!encoder)
                {
                    return fail("Metal gave no encoder for build batch " + std::to_string(b));
                }
                U64 scratchUsed = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    const size_t m = batch.first + i;
                    [encoder buildAccelerationStructure:built[i]
                                             descriptor:descriptors[m]
                                          scratchBuffer:scratch
                                    scratchBufferOffset:scratchUsed];
                    scratchUsed += alignUp(sizes.sizes[m].buildScratchBufferSize, 256);
                }
                [encoder endEncoding];
                if (!finished(tracer, buffer, "build batch " + std::to_string(b), hold, limits.waitMs, gpuMs, why))
                {
                    return fail(why);
                }
            }
            batchMs += gpuMs;

            // The refittable ones stay as built.
            std::vector<size_t> compact;
            for (size_t i = 0; i < count; ++i)
            {
                const size_t m = batch.first + i;
                if (!refittable[m])
                {
                    compact.push_back(i);
                    continue;
                }
                built[i].label = metalString(desc.meshes[m].label.empty() ? "Ray tracing mesh " + std::to_string(m)
                                                                          : desc.meshes[m].label);
                core->structures[m] = built[i];
                core->unheaped.push_back(built[i]);
                stats.structureBytes += sizes.sizes[m].accelerationStructureSize;
            }

            // What compaction leaves of each other one, 64 bits each, read once the command buffer has completed.
            if (!compact.empty())
            {
                IdMTLCommandBuffer buffer = newCommandBuffer(tracer, [NSString stringWithFormat:@"Ray tracing sizes %zu", b]);
                IdMTLStructureEncoder encoder = buffer ? [buffer accelerationStructureCommandEncoder] : nil;
                if (!encoder)
                {
                    return fail("Metal gave no encoder for the sizes of batch " + std::to_string(b));
                }
                for (size_t j = 0; j < compact.size(); ++j)
                {
                    [encoder writeCompactedAccelerationStructureSize:built[compact[j]]
                                                            toBuffer:compactedSizes
                                                              offset:j * sizeof(U64)
                                                        sizeDataType:MTLDataTypeULong];
                }
                [encoder endEncoding];
                if (!finished(tracer, buffer, "the compacted sizes of batch " + std::to_string(b), hold, limits.waitMs,
                              gpuMs, why))
                {
                    return fail(why);
                }
                batchMs += gpuMs;
            }
            std::vector<U64> compacted(compact.size());
            std::memcpy(compacted.data(), compactedSizes.contents, compact.size() * sizeof(U64));
            U64 heapBytes = 0;
            for (size_t j = 0; j < compact.size(); ++j)
            {
                if (compacted[j] == 0)
                {
                    return fail("Metal gave no compacted size for mesh " + std::to_string(batch.first + compact[j]));
                }
                const MTLSizeAndAlign heapSize = [device heapAccelerationStructureSizeAndAlignWithSize:compacted[j]];
                heapBytes += alignUp(heapSize.size, std::max<U64>(heapSize.align, 1));
            }

            // Their final place, and the copies into it.
            IdMTLHeap heap = compact.empty() ? nil
                                             : newStructureHeap(device, heapBytes,
                                                                [NSString stringWithFormat:@"Ray tracing structures %zu", b]);
            if (heap)
            {
                core->heaps.push_back(heap);
                kept += heap.size;
            }
            if (!compact.empty())
            {
                IdMTLCommandBuffer buffer = newCommandBuffer(tracer, [NSString stringWithFormat:@"Ray tracing compact %zu", b]);
                IdMTLStructureEncoder encoder = buffer ? [buffer accelerationStructureCommandEncoder] : nil;
                if (!encoder)
                {
                    return fail("Metal gave no encoder for the compaction of batch " + std::to_string(b));
                }
                for (size_t j = 0; j < compact.size(); ++j)
                {
                    const size_t m = batch.first + compact[j];
                    IdMTLAccelerationStructure small = heap ? [heap newAccelerationStructureWithSize:compacted[j]] : nil;
                    if (!small)
                    {
                        small = [device newAccelerationStructureWithSize:compacted[j]];
                        if (small)
                        {
                            core->unheaped.push_back(small);
                            kept += compacted[j];
                        }
                    }
                    if (!small)
                    {
                        [encoder endEncoding];
                        return fail("no memory for the compacted structures of batch " + std::to_string(b));
                    }
                    small.label = metalString(desc.meshes[m].label.empty() ? "Ray tracing mesh " + std::to_string(m)
                                                                           : desc.meshes[m].label);
                    [encoder copyAndCompactAccelerationStructure:built[compact[j]] toAccelerationStructure:small];
                    core->structures[m] = small;
                    stats.structureBytes += compacted[j];
                }
                [encoder endEncoding];
                stats.peakBytes = std::max<U64>(stats.peakBytes, stats.geometryBytes + scratch.length + kept + building);
                if (!finished(tracer, buffer, "the compaction of batch " + std::to_string(b), hold, limits.waitMs, gpuMs,
                              why))
                {
                    return fail(why);
                }
                batchMs += gpuMs;
            }
            stats.buildGpuMs += batchMs;
            stats.maxBatchGpuMs = std::max(stats.maxBatchGpuMs, batchMs);
            ++stats.batches;
        }
        bool goOn = true;
        if (between)
        {
            try
            {
                goOn = between();
            }
            catch (...)
            {
                goOn = false;
            }
        }
        if (!goOn)
        {
            return fail("the build was stopped after batch " + std::to_string(b + 1) + " of " +
                        std::to_string(sizes.batches.size()));
        }
    }
    scratch = nil;
    compactedSizes = nil;
    stats.heaps = U32(core->heaps.size());

    // The instance structure, made for the first frame's instances and rebuilt in place each traced frame.
    @autoreleasepool
    {
        NSMutableArray* instanced = [NSMutableArray arrayWithCapacity:meshCount];
        for (size_t m = 0; m < meshCount; ++m)
        {
            [instanced addObject:core->structures[m]];
        }
        core->instanced = instanced;
        core->instanceCapacity = instanceCount;
        core->descriptors = newShared(device, U64(instanceCount) * sizeof(MTLAccelerationStructureInstanceDescriptor),
                                      @"Ray tracing instance descriptors");
        core->instanceRecords = newShared(device, U64(instanceCount) * INSTANCE_RECORD_BYTES, @"Ray tracing instances");
        if (!core->descriptors || !core->instanceRecords)
        {
            return fail("no memory for the instances");
        }
        std::memcpy(core->instanceRecords.contents, desc.instanceRecords.data(), desc.instanceRecords.size());
        const MTLAccelerationStructureSizes topSizes =
            [device accelerationStructureSizesWithDescriptor:describeTop(core->instanced, core->descriptors, instanceCount)];
        core->top = [device newAccelerationStructureWithSize:topSizes.accelerationStructureSize];
        core->topScratch = [device newBufferWithLength:std::max<U64>(topSizes.buildScratchBufferSize, 256)
                                               options:MTLResourceStorageModePrivate];
        if (!core->top || !core->topScratch)
        {
            return fail("no memory for the instance structure");
        }
        core->top.label = @"Ray tracing scene";
        core->topScratch.label = @"Ray tracing instance scratch";
        stats.scratchBytes = std::max<U64>(stats.scratchBytes, core->topScratch.length);
        U32 mirrored = 0;
        U64 placedTriangles = 0;
        writeDescriptors(*core, desc.instances, mirrored, placedTriangles);
        F64 gpuMs = 0.0;
        if (!buildTop(tracer, core, instanceCount, limits.waitMs, gpuMs, why))
        {
            return fail(why);
        }
        core->instanceCount = instanceCount;
        stats.instancesMirrored = mirrored;
        stats.placedTriangles = placedTriangles;
        stats.buildGpuMs += gpuMs;
        stats.maxBatchGpuMs = std::max(stats.maxBatchGpuMs, gpuMs);
        stats.structureBytes += topSizes.accelerationStructureSize;
        stats.builtBytes += topSizes.accelerationStructureSize;
        kept += topSizes.accelerationStructureSize + core->topScratch.length;
    }

    // The face records, the texture table with its stand-ins, and the scene args with the addresses filled in.
    core->faces = newShared(device, desc.faceRecords.size(), @"Ray tracing faces");
    core->textureCapacity = textureCapacityFor(core->faceCount);
    core->textureTable = newShared(device, U64(core->textureCapacity) * sizeof(MTLResourceID), @"Ray tracing texture table");
    core->textureInfo = newShared(device, U64(core->textureCapacity) * 4, @"Ray tracing texture info");
    core->args = newShared(device, SCENE_ARGS_BYTES, @"Ray tracing scene args");
    if (!core->faces || !core->textureTable || !core->textureInfo || !core->args || !ensureStandins(tracer))
    {
        return fail("no memory for the scene's tables");
    }
    std::memcpy(core->faces.contents, desc.faceRecords.data(), desc.faceRecords.size());
    {
        MTLResourceID* ids = static_cast<MTLResourceID*>(core->textureTable.contents);
        U32* info = static_cast<U32*>(core->textureInfo.contents);
        for (U32 s = 0; s < FIRST_TEXTURE_SLOT; ++s)
        {
            ids[s] = tracer.standins[s].gpuResourceID;
            info[s] = RT_TEX_STANDIN;
        }
        core->textureCount = FIRST_TEXTURE_SLOT;
        const Addresses a = addressesOf(*core);
        SceneArgs args;
        args.instances = a.instances;
        args.geometries = a.geometries;
        args.meshes = a.meshes;
        args.faces = a.faces;
        args.textures = a.textures;
        args.textureInfo = a.textureInfo;
        args.instanceCount = a.instanceCount;
        args.faceCount = a.faceCount;
        args.textureCount = a.textureCount;
        args.meshCount = a.meshCount;
        args.layoutVersion = LAYOUT_VERSION;
        std::memcpy(core->args.contents, &args, sizeof(args));
    }
    stats.tableBytes = core->descriptors.length + core->instanceRecords.length + core->faces.length +
                       core->textureTable.length + core->textureInfo.length + core->args.length;

    // What the kernels reach without a binding of their own, in the scene's set.
    for (IdMTLBuffer buffer : core->arenas)
    {
        core->residency.admit(buffer, "ray tracing geometry");
    }
    for (IdMTLHeap heap : core->heaps)
    {
        core->residency.admit(heap, "ray tracing structures");
    }
    for (IdMTLAccelerationStructure structure : core->unheaped)
    {
        core->residency.admit(structure, "ray tracing structure");
    }
    core->residency.admit(core->top, "ray tracing scene");
    for (IdMTLBuffer buffer : { core->geometryRecords, core->meshRecords, core->instanceRecords, core->faces,
                                core->textureTable, core->textureInfo, core->args })
    {
        core->residency.admit(buffer, "ray tracing records");
    }
    for (IdMTLTexture standin : tracer.standins)
    {
        core->residency.admit(standin, "ray tracing stand-in");
    }
    for (const auto& [name, kernel] : tracer.kernels)
    {
        if (kernel.table)
        {
            core->residency.admit(kernel.table, "ray tracing function table");
        }
    }
    core->residency.commitIfChanged();

    core->meshStates.resize(meshCount);
    for (size_t m = 0; m < meshCount; ++m)
    {
        core->meshStates[m].placed = std::move(placed[m]);
        core->meshStates[m].refittable = refittable[m] != 0;
    }

    stats.meshes = meshCount;
    stats.geometries = geometryCount;
    stats.instances = instanceCount;
    stats.peakBytes = std::max(stats.peakBytes, stats.geometryBytes + stats.tableBytes + kept);
    stats.wallMs = msSince(wallStart);
    LL_INFOS("LuminousRT") << "Ray tracing scene: " << stats.meshes << " meshes, " << stats.geometries << " geometries, "
                           << stats.instances << " instances (" << stats.instancesMirrored << " mirrored), "
                           << stats.triangles << " triangles, " << stats.placedTriangles << " placed; geometry "
                           << (stats.geometryBytes >> 20) << " MB, structures " << (stats.builtBytes >> 20) << " MB built, "
                           << (stats.structureBytes >> 20) << " MB kept, tables " << (stats.tableBytes >> 20)
                           << " MB, peak " << (stats.peakBytes >> 20) << " MB; " << stats.batches << " batches in "
                           << stats.heaps << " heaps, copy " << stats.copyMs << " ms, GPU " << stats.buildGpuMs
                           << " ms (longest " << stats.maxBatchGpuMs << " ms), " << stats.wallMs << " ms in all; device "
                           << (allocatedBefore >> 20) << " -> " << (device.currentAllocatedSize >> 20) << " MB"
                           << LL_ENDL;
    return Ref<Scene>(new MetalScene(held, core, stats));
}

// Creation and release ------------------------------------------------------------------------------------------------

API_AVAILABLE(macos(26.0))
std::vector<std::weak_ptr<TracerCore>>& liveTracers()
{
    static std::vector<std::weak_ptr<TracerCore>> tracers;
    return tracers;
}

API_AVAILABLE(macos(26.0))
void releaseTracers()
{
    for (const std::weak_ptr<TracerCore>& tracer : liveTracers())
    {
        if (std::shared_ptr<TracerCore> core = tracer.lock())
        {
            releaseTracerCore(*core);
        }
    }
    liveTracers().clear();
}

API_AVAILABLE(macos(26.0))
bool supportedOn(Device& device, std::string& why)
{
    if (device.backend() != BackendType::Metal)
    {
        why = "ray tracing needs the Metal backend";
        return false;
    }
    if (!device.capabilities().rayTracing)
    {
        why = "this GPU does not trace rays from compute kernels";
        return false;
    }
    return true;
}

API_AVAILABLE(macos(26.0))
Ref<Tracer> createTracer(Device& device)
{
    std::string why;
    if (!supportedOn(device, why))
    {
        return nullptr;
    }
    std::shared_ptr<TracerCore> core = std::make_shared<TracerCore>();
    core->device = &static_cast<MetalDevice&>(device);
    core->metal = core->device->mtlDevice();
    core->queue = [core->metal newCommandQueue];
    if (!core->queue)
    {
        LL_WARNS("LuminousRT") << "Ray tracing: Metal gave no command queue" << LL_ENDL;
        return nullptr;
    }
    core->queue.label = @"Ray tracing";
    // The viewer's set on this queue too: the G-buffer, the pass's targets and every world texture the kernels read.
    if (!core->device->residency().attachClassic(core->queue))
    {
        return nullptr;
    }
    liveTracers().push_back(core);
    static bool hooked = false;
    if (!hooked)
    {
        hooked = true;
        // After the viewer's own holders have let go of their tracers and scenes, what is left is released before the
        // device goes.
        onViewerDeviceRelease([]()
        {
            if (@available(macOS 26.0, *))
            {
                releaseTracers();
            }
        });
    }
    LL_INFOS("LuminousRT") << "Ray tracing: a queue of its own on " << core->metal.name.UTF8String
                           << (device.capabilities().rayTracingHardware ? ", in hardware" : ", in shader code")
                           << LL_ENDL;
    return Ref<Tracer>(new MetalTracer(core));
}
} // namespace

bool Tracer::supported(Device& device, std::string& why)
{
    if (@available(macOS 26.0, *))
    {
        return supportedOn(device, why);
    }
    why = "ray tracing needs macOS 26";
    return false;
}

Ref<Tracer> Tracer::create(Device& device)
{
    if (@available(macOS 26.0, *))
    {
        return createTracer(device);
    }
    return nullptr;
}
} // namespace LL::RHI::RayTrace

#else // LL_RHI_METAL

namespace LL::RHI::RayTrace
{
bool Tracer::supported(Device&, std::string& why)
{
    why = "ray tracing needs the Metal backend";
    return false;
}

Ref<Tracer> Tracer::create(Device&)
{
    return nullptr;
}
} // namespace LL::RHI::RayTrace

#endif // LL_RHI_METAL
