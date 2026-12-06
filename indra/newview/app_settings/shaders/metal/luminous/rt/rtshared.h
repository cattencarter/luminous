// Records and slots of the ray-traced reflection pass, shared by C++ and MSL.
//
// On MSL the fields are MSL's vector types and device pointers; on C++ the same names are float and unsigned
// arrays and 64-bit GPU addresses, laid out so that every record has one size and one set of offsets on both
// sides (each record is a multiple of 16 bytes, every four-component field starts on a 16-byte boundary).
// Strides in buffers equal sizeof. The backend mirrors the geometry, mesh and scene-argument records with the
// same sizes and RT_LAYOUT_VERSION.

#ifndef LUMINOUS_RT_SHARED_H
#define LUMINOUS_RT_SHARED_H

#if defined(__METAL_VERSION__)
#include <metal_stdlib>
#define RT_PTR(T) device const T*
typedef float2 rt_float2;
typedef float4 rt_float4;
typedef metal::float4x4 rt_float4x4;
typedef half4 rt_half4;
#else
#define RT_PTR(T) unsigned long long
typedef float rt_float2[2];
typedef float rt_float4[4];
typedef float rt_float4x4[16]; ///< column-major, as MSL's float4x4 and glm::mat4
typedef unsigned short rt_half4[4];
#endif

/// The layout's version: the backend refuses kernels built against another.
enum RTLayout : unsigned int
{
    RT_LAYOUT_VERSION = 5,
};

/// Kernel buffer slots. The backend binds 0-3; the pass binds 4 up.
enum RTBufferSlots : unsigned int
{
    RT_SLOT_FRAME = 0,     ///< RTFrameConstants
    RT_SLOT_SCENE = 1,     ///< RTSceneArgs
    RT_SLOT_ACCEL = 2,     ///< the instance acceleration structure
    RT_SLOT_FUNCTIONS = 3, ///< the kernel's intersection function table
    RT_SLOT_ENTRIES = 4,   ///< RTPixelEntry[]
    RT_SLOT_HITS = 5,      ///< RTHit[], per batch slot entry * RT_MAX_RAYS + ray
    RT_SLOT_RESULTS = 6,   ///< RTRayResult[], per batch slot as the hits
    RT_SLOT_COUNTERS = 7,  ///< RTCounters
    RT_SLOT_BATCH = 8,     ///< unused: the batch travels in RTDispatchConstants
    RT_SLOT_LIGHTS = 9,      ///< RTLight[]: a scene buffer
    RT_SLOT_LIGHT_GRID = 10, ///< RTLightGrid, then uint2 cells[nx * ny * nz] = (first, count), then uint indices[]
    RT_SLOT_PROJECTORS = 11, ///< RTProjector[]: a scene buffer
    RT_SLOT_PROBES = 12,     ///< RTProbeData: a scene buffer, written each traced frame
    RT_SLOT_CULPRITS = 13,   ///< uint[2 x instanceCount]: per instance, nearer then farther-or-missed check pixels
    RT_SLOT_LAST = 15,       ///< 14-15 reserved
};

/// Kernel texture slots.
enum RTTextureSlots : unsigned int
{
    RT_TEXTURE_DEPTH = 0,      ///< the frame's depth (Depth32Float), GL's depth range
    RT_TEXTURE_NORMAL = 1,     ///< G-buffer 2: encoded eye-space normal, environment intensity, flag
    RT_TEXTURE_ORM = 2,        ///< G-buffer 1: PBR occlusion, roughness, metal; legacy specular colour and gloss
    RT_TEXTURE_ALBEDO = 3,     ///< G-buffer 0
    RT_TEXTURE_RESULT = 4,     ///< RGBA16F, written: rgb the traced radiance times its share, a the share
    RT_TEXTURE_PIXEL_INFO = 5, ///< R8Uint, read and written: RT_PIXEL_* bits
    RT_TEXTURE_DEBUG = 6,      ///< RGBA16F, written: the debug view's colours
    RT_TEXTURE_PROBES = 7,     ///< texturecube_array: the reflection probes' radiance
    RT_TEXTURE_IRRADIANCE = 8, ///< texturecube_array: the reflection probes' irradiance
    RT_TEXTURE_BRDF = 9,       ///< RG16F 512 x 512: the split-sum BRDF table
    RT_TEXTURE_LIGHT_FUNC = 10, ///< the legacy highlight's lookup
    RT_TEXTURE_GLOW = 11,      ///< R8Unorm, written: the glow mirrored things give the pixel, its share and weight in
    RT_TEXTURE_WATER = 12,     ///< RGBA16F, written: the water plane's traced reflection at pixels whose view ray meets
                               ///< it: rgb the radiance times its share, a how far along the ray it met that (metres),
                               ///< 0 where it met nothing; a -1 where no water ray left the pixel
    RT_TEXTURE_BOUNCE = 13,    ///< RGBA16F, written by the resolve and read by the bounce filter (render size while it
                               ///< runs, else 1x1), at each pixel with an entry: RTRayResult::bounce of its one ray; a 0
                               ///< where the pixel's answer is not filtered and is no neighbour
    RT_TEXTURE_BOUNCE_HIT = 14, ///< RGBA16F, as RT_TEXTURE_BOUNCE where its a is above 0: RTRayResult::hit
    RT_TEXTURE_BOUNCE_SURFACE = 15, ///< R32Uint, as RT_TEXTURE_BOUNCE where its a is above 0: RTRayResult::surface
    RT_TEXTURE_LAST = 15,
};

/// The intersection function table: its buffer slot 0 holds RTSceneArgs (the buffer of kernel slot 1); a
/// geometry's table offset picks one of its two entries.
enum RTFunctions : unsigned int
{
    RT_FUNCTION_SLOT_SCENE = 0,
    RT_FUNCTION_MASKED = 0,
    RT_FUNCTION_BLENDED = 1,
};

/// Instance masks (8 bits) and the rays' masks.
enum RTMasks : unsigned int
{
    RT_MASK_STATIC = 0x01,         ///< rigid prims, opaque or masked
    RT_MASK_AVATAR = 0x02,         ///< avatars and animesh, opaque or masked, worn rigid prims included
    RT_MASK_STATIC_BLENDED = 0x04,
    RT_MASK_AVATAR_BLENDED = 0x08,
    RT_MASK_TERRAIN = 0x10,        ///< a blocker that gives no answer
    RT_MASK_NO_SHADOW = 0x20,      ///< test: seen by reflection rays, not by shadow rays
    RT_RAY_MASK_REFLECTION = 0x3F,
    RT_RAY_MASK_SHADOW = 0x1F,
    RT_RAY_MASK_CHECK = 0x13,      ///< camera rays: no blended faces
};

/// The texture table: slots 0-2 are the backend's stand-ins, the capture's textures follow.
enum RTTextureTable : unsigned int
{
    RT_STANDIN_WHITE = 0,       ///< (1, 1, 1, 1)
    RT_STANDIN_FLAT_NORMAL = 1, ///< (0.5, 0.5, 1, 1)
    RT_STANDIN_CLEAR = 2,       ///< (0, 0, 0, 0)
    RT_FIRST_TEXTURE_SLOT = 3,
    RT_TEX_SRGB_FORMAT = 1,     ///< info word: the format decodes sRGB in the hardware
    RT_TEX_BC5 = 2,             ///< info word: two channels, z rebuilt
    RT_TEX_STANDIN = 4,         ///< info word: a stand-in in place of a missing texture
};

/// RTInstanceRecord::flags and ::kind.
enum RTInstanceBits : unsigned int
{
    RT_INST_AVATAR = 1,
    RT_INST_RIGGED = 2,
    RT_INST_BLENDED = 4,
    RT_INST_DOUBLE_SIDED = 8,
    RT_INST_TERRAIN = 16,
    RT_INST_MIRRORED = 32,             ///< determinant below 0: counted, never flipped
    RT_KIND_SOLID = 0,
    RT_KIND_SOLID_DOUBLE_SIDED = 1,
    RT_KIND_BLENDED = 2,
    RT_KIND_BLENDED_DOUBLE_SIDED = 3,
    RT_KIND_TERRAIN = 4,
};

/// RTGeometryRecord::flags.
enum RTGeometryBits : unsigned int
{
    RT_GEOMETRY_INDEX32 = 1,
};

/// RTFaceRecord::alphaMode and ::flags.
enum RTFaceBits : unsigned int
{
    RT_ALPHA_OPAQUE = 0,
    RT_ALPHA_MASK = 1,
    RT_ALPHA_BLEND = 2,
    RT_FACE_PBR = 1,
    RT_FACE_LEGACY_MATERIAL = 2,
    RT_FACE_FULLBRIGHT = 4,
    RT_FACE_DOUBLE_SIDED = 8,
    RT_FACE_RIGGED = 16,
    RT_FACE_MEDIA = 32,
    RT_FACE_EMISSIVE_MASK = 64,
    RT_FACE_NO_ANSWER = 128,  ///< terrain
    RT_FACE_FORWARD = 256,    ///< drawn in the post-deferred pass: fullbright, fullbright shiny, blended
    RT_FACE_PLANAR = 512,
    RT_FACE_ANIMATED = 1024,
    RT_FACE_TERRAIN = 2048,       ///< a region's ground: detail textures texBase, texNormal, texORM, texEmissive mixed by
                                  ///< texExtra (the alpha ramp) at the triangle's uv (composition value, noise);
                                  ///< RT_ROLE_BASE's transform maps scene x, y to the detail coordinates
    RT_FACE_VERTEX_COLOUR = 4096, ///< base colour and alpha times the geometry's vertex colours (trees, grass, particles)
    RT_FACE_LEGACY_BUMP = 8192,   ///< a legacy bump without a material: texNormal the bump image; gloss specular.a alone
    RT_FACE_TERRAIN_PBR = 16384,  ///< with RT_FACE_TERRAIN: the four materials are the instance's faces 1-4
    RT_ROLE_BASE = 0,         ///< RTFaceRecord::xform rows: base or diffuse
    RT_ROLE_NORMAL = 1,
    RT_ROLE_ORM = 2,          ///< ORM or specular
    RT_ROLE_EMISSIVE = 3,
};

/// RTFaceRecord::shadeKind: the raster program that draws the face, and so how a hit on it is lit.
enum RTShadeKind : unsigned int
{
    RT_SHADE_DEFERRED_PBR = 0,
    RT_SHADE_DEFERRED_LEGACY = 1,
    RT_SHADE_FORWARD_PBR = 2,      ///< blended PBR
    RT_SHADE_FORWARD_LEGACY = 3,   ///< blended without a material
    RT_SHADE_FORWARD_MATERIAL = 4, ///< blended legacy material
    RT_SHADE_FULLBRIGHT = 5,
    RT_SHADE_FULLBRIGHT_SHINY = 6,
    RT_SHADE_NONE = 7,             ///< no answer
};

/// RTFaceRecord::shadowRule: how the shadow pass draws the face, applied to shadow rays.
enum RTShadowRule : unsigned int
{
    RT_SHADOW_OPAQUE = 0,      ///< solid caster
    RT_SHADOW_LEGACY_ALPHA = 1, ///< texture alpha below the cutoff casts nothing; then by face alpha none, half or solid
    RT_SHADOW_PBR_MASK = 2,    ///< texture alpha times the factor below the cutoff casts nothing, else solid
    RT_SHADOW_PBR_BLEND = 3,   ///< by alpha none, half or solid
    RT_SHADOW_NONE = 4,        ///< not drawn in the shadow pass
};

/// RTLight::projector and ::flags; ray kinds of the trace payload.
enum RTLightBits : unsigned int
{
    RT_NO_PROJECTOR = 0xFFFFFFFFu, ///< a point light
    RT_NO_SHADOW_SLOT = 0xFFFFFFFFu, ///< RTLight::shadowSlot: no drawn shadow
    RT_LIGHT_FORWARD = 1,          ///< among the lights a forward pass takes
    RT_RAY_REFLECT = 0,
    RT_RAY_SHADOW = 1,
};

/// RTPixelEntry::packed, the pixel information texture's bits, RTHit::flags and RTRayResult::reason.
enum RTRayBits : unsigned int
{
    RT_MAX_RAYS = 4,                ///< rays an entry may send; hit and result slots per entry
    RT_ENTRY_RAYS = 0x7,            ///< bits 0-2: the entry's ray count
    RT_ENTRY_RIGGED = 0x8,          ///< bit 3: the check's camera ray met a rigged face (unused by the trace)
    RT_ENTRY_METAL = 0x10,          ///< bit 4: the pixel's metalness is 0.5 or more
    RT_ENTRY_LEGACY = 0x20,         ///< bit 5: a legacy pixel's mirror term; its roughness is the entry's, not the ORM
                                    ///< target's
    RT_ENTRY_WATER = 0x40,          ///< bit 6: the entry's one ray leaves the water plane under the pixel, the mirror ray
                                    ///< about the flat plane; its result goes to RT_TEXTURE_WATER
    RT_ENTRY_ROUGH_SHIFT = 8,       ///< bits 8-15: the roughness after the curvature guard, unorm8
    RT_ENTRY_SHARE_SHIFT = 16,      ///< bits 16-31: the traced share, unorm16
    RT_PIXEL_CHECKED = 1,           ///< the camera ray of the check ran
    RT_PIXEL_RIGGED = 2,            ///< the camera ray's first hit is on a rigged instance
    RT_PIXEL_ENTRY = 4,             ///< the pixel sends reflection rays this frame
    RT_PIXEL_REASON_SHIFT = 3,      ///< bits 3-5: the first ray's RTRayResult::reason, after resolve
    RT_PIXEL_CLASS_SHIFT = 6,       ///< bits 6-7: the check's mismatch class (RT_CLASS_*), 0 for the others
    RT_CLASS_NEARER = 1,
    RT_CLASS_FARTHER = 2,
    RT_CLASS_MISSED = 3,
    RT_HIT_MISS = 0xFFFFFFFFu,      ///< RTHit::instance of a ray that hit nothing
    RT_HIT_FRONT = 1,
    RT_HIT_CAPPED = 2,
    RT_HIT_NO_ANSWER = 4,           ///< terrain, the water plane where it is not shaded: blocks, not shadeable
    RT_HIT_FORWARD = 8,
    RT_HIT_RIGGED = 16,
    RT_HIT_DIAL = 32,               ///< no ray sent: the rigged dial leaves the pixel out
    RT_HIT_WATER = 64,              ///< the ray met the water plane from above (distance the plane's): shaded as water
    RT_REASON_ANSWERED = 0,
    RT_REASON_MISS = 1,
    RT_REASON_TERRAIN = 2,          ///< terrain beyond the reach, or terrain shading left out
    RT_REASON_WATER = 3,            ///< the water plane: met from below, water hits left out, or the regions' heights differ
    RT_REASON_CAPPED = 4,
    RT_REASON_NOT_SHADEABLE = 5,
    RT_REASON_HAZE = 6,             ///< the hit lies beyond the haze distance
    RT_REASON_DIAL = 7,             ///< a rigged origin the rigged dial leaves out
};

/// RTCounters' fields as indices, for the kernels' atomics.
enum RTCounterIndex : unsigned int
{
    RT_COUNTER_ENTRIES = 0,
    RT_COUNTER_RAYS = 1,
    RT_COUNTER_CHECK_AGREE = 2,
    RT_COUNTER_CHECK_NEARER = 3,
    RT_COUNTER_CHECK_FARTHER = 4,
    RT_COUNTER_CHECK_MISSED = 5,
    RT_COUNTER_CHECK_EXCLUDED = 6,
    RT_COUNTER_CHECK_SKY = 7,
    RT_COUNTER_CAPPED = 8,
    RT_COUNTER_MAX_CANDIDATES = 9,
    RT_COUNTER_CHECK_SOLID_NEARER = 10,  ///< nearer pixels whose four edge neighbours are nearer too
    RT_COUNTER_CHECK_SOLID_FARTHER = 11, ///< farther or missed pixels whose four edge neighbours are farther or missed
    RT_COUNTER_SHADOW_RAYS = 12,
    RT_COUNTER_BOUNCE_RAYS = 13,
    RT_COUNTER_ORIGIN_FALLBACK = 14,     ///< ray starts whose normal is not the origin ray's triangle
    RT_COUNTER_WATER_ENTRIES = 15,       ///< entries whose ray leaves the water plane
    RT_COUNTER_COUNT = 16,
};

/// RTFrameConstants::mode, RTBatch::kind and the debug views (LuminousRTDebugView).
enum RTModes : unsigned int
{
    RT_MODE_CHECK = 1,
    RT_MODE_REFLECT = 2,
    RT_BATCH_CHECK = 0,
    RT_BATCH_REFLECT = 1,
    RT_VIEW_NONE = 0,
    RT_VIEW_DEPTH_AGREEMENT = 1, ///< green agree, red nearer, blue farther, black missed, grey both sky, magenta excluded
    RT_VIEW_CAMERA_BASE = 2,     ///< the camera ray's hit in its flat base colour
    RT_VIEW_INSTANCE_KIND = 3,
    RT_VIEW_FACING = 4,          ///< green front, red back
    RT_VIEW_CANDIDATES = 5,      ///< alpha candidates of the camera ray
    RT_VIEW_FACE_COLOUR = 6,     ///< the face record's colour
    RT_VIEW_SHARE = 7,           ///< pixels with rays and their share
    RT_VIEW_REASONS = 8,         ///< why a reflection ray gave no answer
    RT_VIEW_RIGGED = 9,          ///< the rigged-pixel bit
    RT_VIEW_RAY_COUNT = 10,      ///< rays per pixel: green 1, yellow 2, red 4
    RT_VIEW_GUARD_SPREAD = 11,   ///< the guard's normal spread, heat
    RT_VIEW_START_NORMAL = 12,   ///< green the origin ray's triangle, yellow depth-derived, red the shaded normal
    RT_VIEW_BOUNCES = 13,        ///< bounces taken
    RT_VIEW_ORIGINS = 14,        ///< pixels with rays: green PBR, blue legacy, cyan legacy as a mirror (roughness 0),
                                 ///< yellow the water plane
    RT_VIEW_BOUNCE_FILTER = 15,  ///< the bounce filter's reach: heat by its longer screen axis (32 pixels red), grey for
                                 ///< pixels with rays it leaves as they are
    RT_VIEW_LAST = 15,
};

/// LuminousRTLeaveOut: what a traced render leaves out, for comparison renders.
enum RTLeaveOut : unsigned int
{
    RT_LEAVE_TERRAIN = 1,
    RT_LEAVE_PLANTS = 2,
    RT_LEAVE_CLASSIC = 4,
    RT_LEAVE_PARTICLES = 8,
    RT_LEAVE_PROJECTOR_SHADOWS = 16,
    RT_LEAVE_GLOW = 32,
    RT_LEAVE_LEGACY = 64,
    RT_LEAVE_TERRAIN_PBR = 128,
    RT_LEAVE_WATER = 256,        ///< no rays from the water plane: Linden's water keeps its probes
    RT_LEAVE_WATER_HIT = 512,    ///< the water plane seen in mirrors answers nothing
};

/// Per triangle, stored with its primitive structure (primitiveDataStride = primitiveDataElementSize = 32); its
/// geometry record points at the same copy.
struct RTTriangle
{
    rt_float2 uv0;       ///< the face's texture coordinates at the three corners
    rt_float2 uv1;
    rt_float2 uv2;
    unsigned int face;   ///< in its instance's face list: face record = instance.firstFace + face
    unsigned int number; ///< bits 0-23: the triangle's number within its face; bits 24-31: its texture density
                         ///< q = round((log2(sqrt(uv_area / area)) + 16) * 8) in the structure's own space, 0 unknown
};

/// Per instance; the index is the instance descriptor's place (instance_id).
struct RTInstanceRecord
{
    rt_float4 objectToScene[3]; ///< rows of the 3x4: x' = dot(row.xyz, p) + row.w
    rt_float4 normalToScene[3]; ///< rows of the inverse-transpose 3x3, w 0
    unsigned int firstFace;
    unsigned int mesh;          ///< meshes[mesh].firstGeometry + geometry_id is the geometry record
    unsigned int flags;         ///< RT_INST_*
    unsigned int owner;         ///< avatar number, 1-based, 0 none
    unsigned int faceCount;
    unsigned int kind;          ///< RT_KIND_*
    unsigned int reserved[2];
};

/// Per geometry, written by the backend. Vertices are in the instance's object space.
struct RTGeometryRecord
{
    RT_PTR(void) indices;           ///< 16- or 32-bit by RT_GEOMETRY_INDEX32
    RT_PTR(rt_float4) positions;
    RT_PTR(rt_float4) normals;      ///< 0: none
    RT_PTR(rt_float4) tangents;     ///< w the sign; 0: none
    RT_PTR(uchar4) colors;          ///< RGBA8; 0: none
    RT_PTR(RTTriangle) triangles;   ///< the triangles' records as the primitive structure holds them, one per triangle
    unsigned int vertexCount;
    unsigned int triangleCount;
    unsigned int flags;             ///< RT_GEOMETRY_*
    unsigned int pad;
};

/// Per primitive structure, written by the backend.
struct RTMeshRecord
{
    unsigned int firstGeometry;
    unsigned int geometryCount;
};

/// Per face, from what the raster's shaders read.
struct RTFaceRecord
{
    rt_float4 xform[4][2];     ///< per RT_ROLE_*: u' = dot(r0.xy, uv) + r0.z, v' = dot(r1.xy, uv) + r1.z
    rt_float4 baseColor;       ///< PBR: linear factor; legacy: the face colour as the vertex stream holds it; a alpha
    rt_float4 emissive;        ///< rgb the emissive factor (linear), a glow
    rt_float4 specular;        ///< legacy: rgb the specular colour, a glossiness
    float roughness;
    float metallic;
    float alphaCutoff;
    float envIntensity;
    unsigned int texBase;      ///< texture table slots, a stand-in's when absent
    unsigned int texNormal;
    unsigned int texORM;
    unsigned int texEmissive;
    unsigned int alphaMode;    ///< RT_ALPHA_*: the raster pass's
    unsigned int flags;        ///< RT_FACE_*
    unsigned int seed;         ///< stable per face
    unsigned int pass;         ///< the raster's pass key
    rt_float4 legacy;          ///< x emissive brightness, y the shadow pass's alpha cutoff, z and w 0
    unsigned int shadeKind;    ///< RT_SHADE_*
    unsigned int shadowRule;   ///< RT_SHADOW_*
    unsigned int texExtra;     ///< RT_FACE_TERRAIN: the alpha ramp's texture table slot; else RT_STANDIN_WHITE
    unsigned int pad;
};

/// One light; scene space.
struct RTLight
{
    rt_float4 centreSize;    ///< xyz centre; w the light's size (its radius x 1.5)
    rt_float4 colourFalloff; ///< rgb the linear colour with the list's scale and fade; a the falloff
    rt_float4 axis;          ///< projectors: xyz the projection axis; w 0
    unsigned int projector;  ///< RTProjector index, RT_NO_PROJECTOR for a point light
    unsigned int flags;      ///< RT_LIGHT_*
    unsigned int shadowSlot; ///< 0 or 1: one of the two projectors the raster draws shadows for; RT_NO_SHADOW_SLOT
    float shadowFade;        ///< the raster's fade of that projector's shadow, 0-1
};

/// One projector light's projection, scene space.
struct RTProjector
{
    rt_float4x4 sceneToProjector; ///< scene space to the projection's texture space
    rt_float4 nearP;              ///< xyz a point on the near plane; w the near distance
    rt_float4 normalRange;        ///< xyz the projection axis; w the range
    rt_float4 originFocus;        ///< xyz the projection's origin; w the focus
    float lod;                    ///< the projection texture's levels
    float ambiance;
    unsigned int texture;         ///< texture table slot; the white stand-in when missing
    unsigned int pad;
};

/// The lights' grid: the cells that a light's sphere touches list it.
struct RTLightGrid
{
    rt_float4 origin;        ///< xyz the grid's lowest corner; w the cell size in metres
    unsigned int dims[3];
    unsigned int lightCount;
};

/// The reflection probes' block, byte for byte as the raster's ReflectionProbes uniform block; eye space of the
/// frame. Matrices are column-major.
struct RTProbeData
{
    rt_float4x4 refBox[256];  ///< box probes: eye space to the box's [-1, 1] cube
    rt_float4x4 heroBox;
    rt_float4 refSphere[256]; ///< xyz origin, w radius
    rt_float4 refParams[256]; ///< x irradiance scale, y radiance scale, z fade in, w near
    rt_float4 heroSphere;
    int refIndex[256][4];     ///< cube array index, first neighbour (in fours), neighbour count, priority (sign: box)
    int refNeighbor[4096];
    int refBucket[256][4];    ///< x the first probe for a view depth
    int refmapCount;
    int heroShape;
    int heroMipCount;
    int heroProbeCount;
};

/// One entry of the texture table: the texture's 8-byte resource id.
struct RTTexture
{
#if defined(__METAL_VERSION__)
    metal::texture2d<float> tex;
#else
    unsigned long long id;
#endif
};

/// What every kernel and intersection function reads of the scene; the pass writes it each traced frame.
struct RTSceneArgs
{
    RT_PTR(RTInstanceRecord) instances;
    RT_PTR(RTGeometryRecord) geometries;
    RT_PTR(RTMeshRecord) meshes;
    RT_PTR(RTFaceRecord) faces;
    RT_PTR(RTTexture) textures;
    RT_PTR(unsigned int) textureInfo; ///< RT_TEX_* per table slot
    unsigned int instanceCount;
    unsigned int faceCount;
    unsigned int textureCount;
    unsigned int meshCount;
    unsigned int candidateCap;        ///< intersection-function calls a ray may make before it ends
    unsigned int frameKey;            ///< the frame's index plus the debug offset
    unsigned int flags;
    unsigned int layoutVersion;       ///< RT_LAYOUT_VERSION
    rt_float4 reserved;
};

/// One pixel that sends reflection rays.
struct RTPixelEntry
{
    unsigned int pixel;  ///< x | y << 16, render pixels, GL's row order
    unsigned int packed; ///< RT_ENTRY_*
};

/// One ray's closest hit.
struct RTHit
{
    float distance;
    unsigned int instance;   ///< RT_HIT_MISS: nothing hit
    unsigned int geometry;
    unsigned int primitive;
    float footprint;         ///< the footprint's major axis across the hit surface, metres; 0: texture level 0
    unsigned int spare;      ///< the footprint's minor axis, metres, as float bits
    unsigned int candidates; ///< intersection-function calls the ray made
    unsigned int flags;      ///< RT_HIT_*
    rt_float2 uv;            ///< the triangle's texture coordinates at the hit, before the face's transforms
    unsigned int face;       ///< RTTriangle::face
    unsigned int number;     ///< RTTriangle::number: mask bits 0-23 for the triangle's number
    rt_float2 bary;          ///< the hit's barycentric coordinates (weights of corners 1 and 2)
    unsigned int direction;  ///< the ray's direction, scene space, octahedral snorm16 x 2 (x low); 0: not written
    unsigned int axis;       ///< the footprint's major axis across the hit surface, scene space, octahedral as
                             ///< direction; 0: not written
};

/// One ray's answer.
struct RTRayResult
{
    rt_half4 radiance;   ///< a: 1 answered, 0.5 answered by the probes in the ray's direction, 0 no answer
    unsigned int reason; ///< bits 0-7 RT_REASON_*; bits 8-15 the first hit's glow through the haze, unorm8
    unsigned int debug;
    rt_half4 bounce;     ///< with RTFrameConstants::bounceFilter, for a one-ray entry: rgb the part of the radiance that
                         ///< came through the first hit's bounce ray (the radiance less that of the same path with the
                         ///< first hit's gloss its probe, both after every clamp), over a; a that hit's reflection weight's
                         ///< luminance times its traced share; 0 where the first hit sent no bounce ray
    rt_half4 hit;        ///< with bounce's a above 0: xyz the first hit less the origin pixel's point, eye space, metres;
                         ///< w the blur the bounce's lobe gives at the first hit, metres: the bounce ray's length (the
                         ///< haze distance where it met nothing) times the lobe of the hit's roughness. For an
                         ///< answered water entry: w how far along its ray it met what it shows, metres
    unsigned int surface; ///< with bounce's a above 0: bits 0-23 the first hit's interpolated normal (turned to the side
                          ///< its ray came from), eye space, octahedral unorm12 x 2 (x low); bits 24-31 its roughness,
                          ///< unorm8
    unsigned int surfacePad;
};

/// Atomic counts of one traced frame, in RT_COUNTER_* order.
struct RTCounters
{
    unsigned int entries;
    unsigned int rays;
    unsigned int checkAgree;
    unsigned int checkNearer;
    unsigned int checkFarther;
    unsigned int checkMissed;
    unsigned int checkExcluded;
    unsigned int checkSky;
    unsigned int capped;
    unsigned int maxCandidates;
    unsigned int checkSolidNearer;
    unsigned int checkSolidFartherOrMissed;
    unsigned int shadowRays;
    unsigned int bounceRays;
    unsigned int originFallback;
    unsigned int waterEntries;
};

/// The entries one dispatch covers.
struct RTBatch
{
    unsigned int first;
    unsigned int count;
    unsigned int kind; ///< RT_BATCH_*
    unsigned int pad;
};

/// The pass's constants for one traced frame.
struct RTFrameConstants
{
    rt_float4x4 sceneFromView;      ///< eye space to scene space (agent space less the scene's origin)
    rt_float4x4 invProj;            ///< this frame's projection inverted, jitter and lens included
    unsigned int frameWidth;        ///< render pixels
    unsigned int frameHeight;
    unsigned int frameIndex;
    unsigned int frames;
    unsigned int coreX;             ///< the picture inside the margin: the only pixels with rays
    unsigned int coreY;
    unsigned int coreWidth;
    unsigned int coreHeight;
    unsigned int mode;              ///< RT_MODE_*
    unsigned int debugView;         ///< RT_VIEW_*
    unsigned int candidateCap;
    unsigned int spin;              ///< test: turns of an idle loop each thread makes
    unsigned int rayMaskReflection;
    unsigned int rayMaskCheck;
    unsigned int frameKey;
    unsigned int flags;
    float roughLimit;               ///< roughness above which a pixel sends nothing
    float roughFade;                ///< roughness from which the traced share fades to none at the limit
    float minWeight;                ///< reflection weight under which a pixel sends nothing
    float strength;                 ///< multiplies the traced share
    float startBias;                ///< metres a ray starts off its surface, plus startBiasPerMetre per metre away
    float startBiasPerMetre;
    float riggedStart;              ///< metres more on rigged faces
    float checkTolerance;           ///< the check agrees within checkTolerance x distance + checkToleranceMetres
    float checkToleranceMetres;
    float waterHeight;              ///< scene space z of the water plane
    float hasWater;                 ///< 1: the water plane is drawn (camera below 1024 m) and blocks reflection rays
    float bounceRoughLimit;         ///< roughness above which a hit sends no bounce ray (at most roughLimit)
    rt_float4 sunDirection;         ///< toward the sun or moon, scene space, without the frame's jitter: the hit
                                    ///< lighting's light direction; w 0
    rt_float4 shadowClip;           ///< x, y the drawn sun shadows' first two splits (eye depth, metres); z 2 x the
                                    ///< drawn lookup's shadow offset (metres toward the light at N.L 0); w 2 x its
                                    ///< depth bias toward the light (a cascade's normalised depth, at least 0)
    float shadowDistance;           ///< the drawn sun shadows' far distance (shadow_clip.w, eye depth, metres)
    unsigned int bounces;           ///< bounce rays a hit may send on
    float shadowSplit;              ///< the drawn sun shadows' last split (shadow_clip.z, eye depth, metres)
    unsigned int frameOffset;       ///< offsets the sample sequence: another independent set of directions
    rt_float4x4 viewFromScene;      ///< scene space to this frame's eye space
    rt_float4 envMat[3];            ///< rows of the eye-to-environment rotation the probes are sampled with, w 0
    rt_float4 shadowDirection;      ///< xyz toward this frame's point on the sun or moon disc; w 1 sun shadows drawn
    rt_float4 sunlit;               ///< rgb the sky's sunlit before ambient lighting and linearising; w sunlight scale
    rt_float4 amblit;               ///< rgb the sky's amblit as sunlit; w ambient scale
    unsigned int classicMode;       ///< 1: the classic lighting branch
    unsigned int probeLevel;        ///< the reflection probes' detail (RenderReflectionProbeLevel)
    unsigned int lightCount;        ///< RTLight entries
    unsigned int forwardLights;     ///< lights a forward pass takes
    float maxProbeLod;              ///< the probes' highest level
    float shadowLift;               ///< shadows mixed toward 1 by this much
    float shadowStart;              ///< metres a shadow ray starts off its surface, plus startBiasPerMetre per metre
    float shadowStartRigged;        ///< metres more on rigged faces
    float hazeLimit;                ///< camera-to-pixel distance plus ray length beyond which a hit gives no answer
    float clampMax;                 ///< a mirror ray's highest luminance
    float clampRough;               ///< the highest luminance at the roughness limit
    float guardCap;                 ///< the roughness the curvature guard may add at most
    float rays2From;                ///< roughness from which a pixel sends 2 rays
    float rays4From;                ///< roughness from which a pixel sends 4 rays
    float mirrorBelow;              ///< roughness below which the ray takes the exact mirror direction
    float guardScale;               ///< roughness added per radian of normal spread
    unsigned int riggedDial;        ///< 1: rays from rigged faces only for metal or smooth pixels
    unsigned int shadeTerm;         ///< test: 0 the whole hit shading, else one term alone
    unsigned int mutation;          ///< test: the mutation number
    unsigned int anisotropy;        ///< the samplers' anisotropy, 1 off
    // The drawn haze (calcAtmosphericVars, applied as the haze pass does) folded into constants; all 0 where the hits
    // get no haze (no sky)
    rt_float4 hazeExtinction;       ///< rgb the haze's extinction per metre (combined density x both multipliers); w max_y
    rt_float4 hazeBase;             ///< rgb the haze colour without the sun's glow (sRGB-like, before (1 - atten)); w sky_hdr_scale
    rt_float4 hazeGlow;             ///< rgb the haze colour per unit of the glow term; w glow.x
    rt_float4 hazeLightNorm;        ///< xyz lightnorm as the haze pass gets it; w glow.z
    rt_float4 shadowRows[8];        ///< sun cascade c: [2c] and [2c + 1] rows z and w of its eye-to-shadow-map matrix
    // A render in pieces: frame pixel p is pixel p + (pieceX, pieceY) of the whole frame. Every sample sequence and
    // hash keyed to a pixel takes the whole frame's pixel, so a piece's rays are those of the same pixels in one piece;
    // the frame's own pixels still address its targets. In one piece 0, 0 and the frame's own size.
    int pieceX;                     ///< this frame's origin in the whole frame, render pixels (negative in an overlap
    int pieceY;                     ///< outside the whole frame)
    unsigned int wholeWidth;        ///< the whole frame, picture and margin, render pixels
    unsigned int wholeHeight;
    float reach;                    ///< metres (scene distance from the camera) the captured scene reaches; a terrain
                                    ///< hit farther gives no answer
    float legacyRough;              ///< the roughness legacy pixels' mirror term sends rays at
    unsigned int lampClassicMode;   ///< 1: the lamps' classic branch (the sky's canAutoAdjust(), as the lamp passes
                                    ///< read it)
    unsigned int leaveOut;          ///< RT_LEAVE_*
    rt_float4 waterFog;             ///< rgb the water fog colour (sRGB, as waterFogColor), w its density (waterFogDensity)
    rt_float4 waterSurface;         ///< x fresnelScale, y fresnelOffset, z the water's perceptual roughness (the blur
                                    ///< multiplier x 2, as the water program gets it), w waterFogKS
    rt_float4 waterLight;           ///< rgb the water's highlight colour (the water program's `specular`), w refScale
                                    ///< above water (the ripples' screen offset)
    unsigned int waterRays;         ///< 1: pixels whose view ray meets the water plane within the reach send its mirror ray
    unsigned int waterHits;         ///< 1: a ray that meets the water plane from above is shaded as water
    unsigned int bounceFilter;      ///< 1: the part of a one-ray entry's answer that came through its first hit's bounce
                                    ///< ray is kept apart and filtered over the neighbours whose first hits share its
                                    ///< surface (luminous_rt_bounce_filter)
    unsigned int framePad;
};

/// What one dispatch reads at RT_SLOT_FRAME: the frame's constants and the batch it covers. A dispatch's own
/// bytes are its only per-batch input, so the batch travels here and RT_SLOT_BATCH stays free.
struct RTDispatchConstants
{
    RTFrameConstants frame;
    RTBatch batch;
};

static_assert(sizeof(RTTriangle) == 32, "RTTriangle must be 32 bytes in C++ and MSL");
static_assert(sizeof(RTInstanceRecord) == 128, "RTInstanceRecord must be 128 bytes in C++ and MSL");
static_assert(sizeof(RTGeometryRecord) == 64, "RTGeometryRecord must be 64 bytes in C++ and MSL");
static_assert(sizeof(RTMeshRecord) == 8, "RTMeshRecord must be 8 bytes in C++ and MSL");
static_assert(sizeof(RTFaceRecord) == 256, "RTFaceRecord must be 256 bytes in C++ and MSL");
static_assert(sizeof(RTTexture) == 8, "RTTexture must be 8 bytes in C++ and MSL");
static_assert(sizeof(RTSceneArgs) == 96, "RTSceneArgs must be 96 bytes in C++ and MSL");
static_assert(sizeof(RTPixelEntry) == 8, "RTPixelEntry must be 8 bytes in C++ and MSL");
static_assert(sizeof(RTHit) == 64, "RTHit must be 64 bytes in C++ and MSL");
static_assert(sizeof(RTRayResult) == 40, "RTRayResult must be 40 bytes in C++ and MSL");
static_assert(sizeof(RTCounters) == 64, "RTCounters must be 64 bytes in C++ and MSL");
static_assert(sizeof(RTBatch) == 16, "RTBatch must be 16 bytes in C++ and MSL");
static_assert(sizeof(RTFrameConstants) == 816, "RTFrameConstants must be 816 bytes in C++ and MSL");
static_assert(sizeof(RTDispatchConstants) == 832, "RTDispatchConstants must be 832 bytes in C++ and MSL");
static_assert(sizeof(RTLight) == 64, "RTLight must be 64 bytes in C++ and MSL");
static_assert(sizeof(RTProjector) == 128, "RTProjector must be 128 bytes in C++ and MSL");
static_assert(sizeof(RTLightGrid) == 32, "RTLightGrid must be 32 bytes in C++ and MSL");
static_assert(sizeof(RTProbeData) == 49248, "RTProbeData must be 49248 bytes in C++ and MSL");
static_assert(sizeof(RTCounters) == RT_COUNTER_COUNT * 4, "RTCounters holds RT_COUNTER_COUNT words");
static_assert(__builtin_offsetof(RTFrameConstants, spin) == 172, "RTFrameConstants::spin is at 172");
static_assert(__builtin_offsetof(RTFrameConstants, sunDirection) == 240, "RTFrameConstants::sunDirection is at 240");
static_assert(__builtin_offsetof(RTFrameConstants, viewFromScene) == 288, "RTFrameConstants::viewFromScene is at 288");
static_assert(__builtin_offsetof(RTFrameConstants, shadowDirection) == 400, "RTFrameConstants::shadowDirection is at 400");
static_assert(__builtin_offsetof(RTFrameConstants, classicMode) == 448, "RTFrameConstants::classicMode is at 448");
static_assert(__builtin_offsetof(RTFrameConstants, riggedDial) == 512, "RTFrameConstants::riggedDial is at 512");
static_assert(__builtin_offsetof(RTFrameConstants, shadowClip) == 256, "RTFrameConstants::shadowClip is at 256");
static_assert(__builtin_offsetof(RTFrameConstants, shadowRows) == 592, "RTFrameConstants::shadowRows is at 592");
static_assert(__builtin_offsetof(RTFrameConstants, pieceX) == 720, "RTFrameConstants::pieceX is at 720");
static_assert(__builtin_offsetof(RTFrameConstants, reach) == 736, "RTFrameConstants::reach is at 736");
static_assert(__builtin_offsetof(RTFrameConstants, waterFog) == 752, "RTFrameConstants::waterFog is at 752");
static_assert(__builtin_offsetof(RTFaceRecord, texExtra) == 248, "RTFaceRecord::texExtra is at 248");
static_assert(__builtin_offsetof(RTLight, shadowSlot) == 56, "RTLight::shadowSlot is at 56");
static_assert(__builtin_offsetof(RTFaceRecord, legacy) == 224, "RTFaceRecord::legacy is at 224");
static_assert(__builtin_offsetof(RTProbeData, refmapCount) == 49232, "RTProbeData::refmapCount is at 49232");

#endif // LUMINOUS_RT_SHARED_H
