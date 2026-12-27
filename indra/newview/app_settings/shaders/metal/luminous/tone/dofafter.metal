// Second Life's depth of field after MetalFX temporal's scaler: the circle of confusion pass, its average over the
// frames or its mix weight's mean over the jitter cycle (and its circle's), and the gather (dofafter.h). The mix is the
// present's (temporal.metal).

#include "luminous/common/fullscreen.h"
#include "luminous/tone/dofafter.h"
#include "luminous/tone/toneshared.h"

// The circle of confusion pass, into a target of the live view's size: the picture's colour from one bilinear tap at the
// texel's centre (the scaled frame, or the live view's own picture where the scaler gave none, texel for texel), and the
// circle of confusion in alpha as cofF.glsl writes it, from the depth's four texels round where the camera without the
// jitter saw the place, their circles blended bilinearly (LuminousMetalFXDoFAfterEdge 0, 4 to 6).
fragment float4 luminous_dof_after_cof_fs(LuminousFullscreenOut in [[stage_in]],
                                          constant LuminousDoFAfterConstants& dk [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
                                          texture2d<float> frame [[texture(LUMINOUS_TONE_TEXTURE_FRAME)]],
                                          depth2d<float> depthMap [[texture(LUMINOUS_TONE_TEXTURE_DEPTH)]])
{
    const LuminousDoFAfterConstants d = dk;
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    float4 c = frame.sample(linearClamp, in.uv, level(0.0));
    const int2 size = int2(depthMap.get_width(), depthMap.get_height());
    const int2 last = size - 1;
    const float2 p = (in.uv + d.depthJitter) * float2(size) - 0.5;
    const float2 f = p - floor(p);
    const int2 i = int2(floor(p));
    const float c00 = luminous_dof_after::circleOfConfusion(depthMap.read(uint2(clamp(i, int2(0), last))), d);
    const float c10 = luminous_dof_after::circleOfConfusion(depthMap.read(uint2(clamp(i + int2(1, 0), int2(0), last))), d);
    const float c01 = luminous_dof_after::circleOfConfusion(depthMap.read(uint2(clamp(i + int2(0, 1), int2(0), last))), d);
    const float c11 = luminous_dof_after::circleOfConfusion(depthMap.read(uint2(clamp(i + int2(1, 1), int2(0), last))), d);
    const float sc = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
    c.a = sc / max(d.maxCoF, 1e-6) * 0.5 + 0.5;
    return c;
}

namespace luminous_dof_after
{
// What the average pass averages (averagedOf) at the depth texel n, and the least and the most of it over the 3 x 3 depth
// texels round n (edge: the depth's last texel).
struct Around
{
    float now;
    float lo;
    float hi;
};

inline Around averagedAround(depth2d<float> depthMap, int2 n, int2 edge, thread const LuminousDoFAfterConstants& d)
{
    Around a;
    a.now = averagedOf(depthMap.read(uint2(n)), d);
    a.lo = a.now;
    a.hi = a.now;
    for (int k = 0; k < 9; ++k)
    {
        if (k != 4)
        {
            const int2 t = clamp(n + int2(k % 3, k / 3) - 1, int2(0), edge);
            const float c = averagedOf(depthMap.read(uint2(t)), d);
            a.lo = min(a.lo, c);
            a.hi = max(a.hi, c);
        }
    }
    return a;
}

// Where the place at uv (0 to 1 over the live view) was in the last frame, into at: as far off as the motion texture
// says at the place's depth texel n (d.averageMotion), or where it is. False where that lies outside the last frame or
// the motion is not a number.
inline bool lastPlace(float2 uv, int2 n, texture2d<float> motion, thread const LuminousDoFAfterConstants& d,
                      thread float2& at)
{
    at = uv;
    if (d.averageMotion > 0.5)
    {
        const int2 motionSize = int2(motion.get_width(), motion.get_height());
        const float2 moved = motion.read(uint2(clamp(n, int2(0), motionSize - 1))).rg * d.motionSign;
        if (!all(abs(moved) < float2(motionSize))) // off the last frame, or a NaN
        {
            return false;
        }
        at = uv + moved / float2(motionSize);
    }
    return !(any(at < 0.0) || any(at > 1.0));
}
}

// The circle of confusion averaged over the frames (LuminousMetalFXDoFAfterEdge 1 to 3), into a target of the live
// view's size (R16Float, in texels of the live view), drawn before the circle of confusion pass, which takes its circle
// from it; or, with d.averagedWeight (4, 5), the mix weight each frame's circle gives (luminous_dof_after::averagedOf),
// averaged the same way, which the gather and the present read. What follows says circle for either.
// This frame's circle is the one of the depth texel the place lies in: the jittered camera saw there a point of the
// place's texel, a different one each frame, so over the frames the average becomes the circle over the texel, as the
// scaler makes the picture from the jittered frames, and an edge lies where it does within the texel. (Four texels blended
// bilinearly, as the circle of confusion pass blends them, would spread each frame's circle by a texel more each way, and
// so the blurred side's circle into the outline in focus beside it.) The last average is read bilinearly where the place
// was in the last frame: as far off as the motion texture the scaler was given says at that depth texel (the camera's
// motion and, where it was drawn, a surface's own); where the place is, without it (d.averageMotion 0, a held frame). It
// is then kept within this frame's circles of the 3 x 3 depth texels round the place, so that an edge that moved leaves
// no trail; those nine are the same texels whichever way the jitter falls, so the range does not change with the
// jitter, and an average along an edge is not cut back to one side's circle in some frames. This frame is mixed in by
// d.averageShare, and taken whole where there is no last average or the place was outside the last frame.
fragment float luminous_dof_after_average_fs(LuminousFullscreenOut in [[stage_in]],
                                             constant LuminousDoFAfterConstants& dk [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
                                             depth2d<float> depthMap [[texture(LUMINOUS_TONE_TEXTURE_DEPTH)]],
                                             texture2d<float> last [[texture(LUMINOUS_TONE_TEXTURE_DOF_AVERAGE)]],
                                             texture2d<float> motion [[texture(LUMINOUS_TONE_TEXTURE_MOTION)]])
{
    const LuminousDoFAfterConstants d = dk;
    const int2 size = int2(depthMap.get_width(), depthMap.get_height());
    const int2 edge = size - 1;
    const int2 n = clamp(int2(floor((in.uv + d.depthJitter) * float2(size))), int2(0), edge); // the depth texel
    const luminous_dof_after::Around around = luminous_dof_after::averagedAround(depthMap, n, edge, d);
    float2 at;
    if (d.averageShare >= 1.0 || !luminous_dof_after::lastPlace(in.uv, n, motion, d, at))
    {
        return around.now;
    }
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    const float h = last.sample(linearClamp, at, level(0.0)).r;
    const float most = d.averagedWeight > 0.5 ? 1.0 + 1.0 / 256.0 : d.maxCoF + 1.0;
    if (!(abs(h) <= most)) // a NaN, or no circle (weight) this frame could have
    {
        return around.now;
    }
    return mix(clamp(h, around.lo, around.hi), around.now, d.averageShare);
}

namespace luminous_dof_after
{
// A texel's LUMINOUS_TONE_DOF_CYCLE_SLOTS slots, in 255ths: slots 0 to 3, and 4 to 7.
struct CycleSlots
{
    float4 slots;
    float4 more;
};

// The slots at a texel for this frame, of a value 0 to 1: now (this frame's) in every slot where there is no last
// cycle (kept false); else the last frame's slots read bilinearly at at, each kept within lo to hi, and now in slot.
inline CycleSlots cycleSlots(texture2d<float> lastSlots, texture2d<float> lastMore, bool kept, float2 at, float now,
                             float lo, float hi, uint slot)
{
    const float in255 = rint(saturate(now) * 255.0);
    CycleSlots s;
    s.slots = float4(in255);
    s.more = float4(in255);
    if (kept)
    {
        constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
        s.slots = rint(clamp(lastSlots.sample(linearClamp, at, level(0.0)), float4(lo), float4(hi)) * 255.0);
        s.more = rint(clamp(lastMore.sample(linearClamp, at, level(0.0)), float4(lo), float4(hi)) * 255.0);
        s.slots = select(s.slots, float4(in255), uint4(0, 1, 2, 3) == slot);
        s.more = select(s.more, float4(in255), uint4(4, 5, 6, 7) == slot);
    }
    return s;
}

// The plain mean of a texel's slots, 0 to 1.
inline float cycleMean(thread const CycleSlots& s)
{
    return (s.slots.x + s.slots.y + s.slots.z + s.slots.w + s.more.x + s.more.y + s.more.z + s.more.w)
           / (255.0 * float(LUMINOUS_TONE_DOF_CYCLE_SLOTS));
}

// The slot this frame's value takes (d.cycleSlot).
inline uint cycleSlot(thread const LuminousDoFAfterConstants& d)
{
    return uint(clamp(d.cycleSlot, 0.0, float(LUMINOUS_TONE_DOF_CYCLE_SLOTS - 1)));
}
}

// The mix weight's mean over the jitter cycle (LuminousMetalFXDoFAfterEdge 6), at the live view's size: the weights of
// the last LUMINOUS_TONE_DOF_CYCLE_SLOTS frames, one slot per place in MetalFX temporal's jitter cycle, and their plain
// mean, which the gather and the present read as they read luminous_dof_after_average_fs's average. This frame's weight
// is the one the average pass takes (the depth texel the place lies in) and replaces the slot of its jitter's place in
// the cycle (d.cycleSlot); the other slots are the last frame's, read bilinearly where the place was then and each kept
// within this frame's weights of the 3 x 3 depth texels round the place, as the average pass reads and keeps its last
// average. While the camera and the scene stand still each slot holds the weight its own jitter gives, so the mean is the
// share of the texel the blurred side covers over the whole cycle and stays the same from frame to frame (an average that
// takes a share of each new frame wobbles through the cycle); moving, it is the mean of the last frames, with no trail.
// Every slot takes this frame's weight where there is no last cycle (d.averageShare 1) or the place was outside the last
// frame. The slots are kept in 255ths, as their targets store them, and the mean is taken of those, so a still view gives
// the same mean every frame, bit for bit.
struct LuminousDoFAfterCycle
{
    float mean [[color(0)]];   ///< R16Float, the mix weight the gather and the present read
    float4 slots [[color(1)]]; ///< slots 0 to 3, RGBA8Unorm
    float4 more [[color(2)]];  ///< slots 4 to 7, RGBA8Unorm
};

fragment LuminousDoFAfterCycle luminous_dof_after_cycle_fs(LuminousFullscreenOut in [[stage_in]],
                                                           constant LuminousDoFAfterConstants& dk [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
                                                           depth2d<float> depthMap [[texture(LUMINOUS_TONE_TEXTURE_DEPTH)]],
                                                           texture2d<float> lastSlots [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE)]],
                                                           texture2d<float> lastMore [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_MORE)]],
                                                           texture2d<float> motion [[texture(LUMINOUS_TONE_TEXTURE_MOTION)]])
{
    const LuminousDoFAfterConstants d = dk;
    const int2 size = int2(depthMap.get_width(), depthMap.get_height());
    const int2 edge = size - 1;
    const int2 n = clamp(int2(floor((in.uv + d.depthJitter) * float2(size))), int2(0), edge); // the depth texel
    const luminous_dof_after::Around around = luminous_dof_after::averagedAround(depthMap, n, edge, d);
    float2 at = in.uv;
    const bool kept = d.averageShare < 1.0 && luminous_dof_after::lastPlace(in.uv, n, motion, d, at);
    const luminous_dof_after::CycleSlots s = luminous_dof_after::cycleSlots(lastSlots, lastMore, kept, at, around.now,
                                                                            around.lo, around.hi,
                                                                            luminous_dof_after::cycleSlot(d));
    LuminousDoFAfterCycle out;
    out.mean = luminous_dof_after::cycleMean(s);
    out.slots = s.slots / 255.0;
    out.more = s.more / 255.0;
    return out;
}

// The circle's mean over the jitter cycle too (LuminousMetalFXDoFAfterEdge 7): luminous_dof_after_cycle_fs's mix weight,
// its slots and mean as there, and beside them, kept the same way, the circle of the same depth texel, as the circle of
// confusion pass encodes it in alpha (circle / maxCoF * 0.5 + 0.5, 0 to 1), each slot kept within this frame's circles
// of the 3 x 3 depth texels round the place; the circle of confusion pass takes their mean
// (luminous_dof_after_cof_cycle_fs). The mix weight is a function of the circle, so both come from the same nine
// circles.
namespace luminous_dof_after
{
// The circle encoded as the circle of confusion pass writes it in alpha, 0 to 1.
inline float encodedCircle(float circle, thread const LuminousDoFAfterConstants& d)
{
    return circle / max(d.maxCoF, 1e-6) * 0.5 + 0.5;
}

// The circle (encoded) and the mix weight at the depth texel n, and the least and the most of each over the 3 x 3 depth
// texels round n (edge: the depth's last texel).
inline void cycleAround(depth2d<float> depthMap, int2 n, int2 edge, thread const LuminousDoFAfterConstants& d,
                        thread Around& weight, thread Around& circle)
{
    const float c = circleOfConfusion(depthMap.read(uint2(n)), d);
    circle.now = encodedCircle(c, d);
    circle.lo = circle.now;
    circle.hi = circle.now;
    weight.now = mixWeight(c, d);
    weight.lo = weight.now;
    weight.hi = weight.now;
    for (int k = 0; k < 9; ++k)
    {
        if (k != 4)
        {
            const int2 t = clamp(n + int2(k % 3, k / 3) - 1, int2(0), edge);
            const float ck = circleOfConfusion(depthMap.read(uint2(t)), d);
            const float e = encodedCircle(ck, d);
            const float w = mixWeight(ck, d);
            circle.lo = min(circle.lo, e);
            circle.hi = max(circle.hi, e);
            weight.lo = min(weight.lo, w);
            weight.hi = max(weight.hi, w);
        }
    }
}
}

struct LuminousDoFAfterCycleCircle
{
    float mean [[color(0)]];          ///< R16Float, the mix weight the gather and the present read
    float4 slots [[color(1)]];        ///< the mix weight's slots 0 to 3, RGBA8Unorm
    float4 more [[color(2)]];         ///< ... and 4 to 7
    float4 circles [[color(3)]];      ///< the circle's slots 0 to 3, RGBA8Unorm, encoded
    float4 circlesMore [[color(4)]];  ///< ... and 4 to 7
};

fragment LuminousDoFAfterCycleCircle luminous_dof_after_cycle_circle_fs(
    LuminousFullscreenOut in [[stage_in]],
    constant LuminousDoFAfterConstants& dk [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
    depth2d<float> depthMap [[texture(LUMINOUS_TONE_TEXTURE_DEPTH)]],
    texture2d<float> lastSlots [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE)]],
    texture2d<float> lastMore [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_MORE)]],
    texture2d<float> lastCircles [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_CIRCLE)]],
    texture2d<float> lastCirclesMore [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_CIRCLE_MORE)]],
    texture2d<float> motion [[texture(LUMINOUS_TONE_TEXTURE_MOTION)]])
{
    const LuminousDoFAfterConstants d = dk;
    const int2 size = int2(depthMap.get_width(), depthMap.get_height());
    const int2 edge = size - 1;
    const int2 n = clamp(int2(floor((in.uv + d.depthJitter) * float2(size))), int2(0), edge); // the depth texel
    luminous_dof_after::Around weight;
    luminous_dof_after::Around circle;
    luminous_dof_after::cycleAround(depthMap, n, edge, d, weight, circle);
    float2 at = in.uv;
    const bool kept = d.averageShare < 1.0 && luminous_dof_after::lastPlace(in.uv, n, motion, d, at);
    const uint slot = luminous_dof_after::cycleSlot(d);
    const luminous_dof_after::CycleSlots w = luminous_dof_after::cycleSlots(lastSlots, lastMore, kept, at, weight.now,
                                                                            weight.lo, weight.hi, slot);
    const luminous_dof_after::CycleSlots c = luminous_dof_after::cycleSlots(lastCircles, lastCirclesMore, kept, at,
                                                                            circle.now, circle.lo, circle.hi, slot);
    LuminousDoFAfterCycleCircle out;
    out.mean = luminous_dof_after::cycleMean(w);
    out.slots = w.slots / 255.0;
    out.more = w.more / 255.0;
    out.circles = c.slots / 255.0;
    out.circlesMore = c.more / 255.0;
    return out;
}

// The circle of confusion pass with the circle's mean over the jitter cycle (LuminousMetalFXDoFAfterEdge 7): the
// picture's colour as luminous_dof_after_cof_fs takes it, and in alpha the plain mean of this frame's circle slots at
// the texel (luminous_dof_after_cycle_circle_fs), which are encoded as alpha is.
fragment float4 luminous_dof_after_cof_cycle_fs(LuminousFullscreenOut in [[stage_in]],
                                                texture2d<float> frame [[texture(LUMINOUS_TONE_TEXTURE_FRAME)]],
                                                texture2d<float> circles [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_CIRCLE)]],
                                                texture2d<float> circlesMore [[texture(LUMINOUS_TONE_TEXTURE_DOF_CYCLE_CIRCLE_MORE)]])
{
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    float4 c = frame.sample(linearClamp, in.uv, level(0.0));
    const int2 size = int2(circles.get_width(), circles.get_height());
    const uint2 t = uint2(clamp(int2(in.position.xy), int2(0), size - 1));
    luminous_dof_after::CycleSlots s;
    s.slots = rint(circles.read(t) * 255.0);
    s.more = rint(circlesMore.read(t) * 255.0);
    c.a = luminous_dof_after::cycleMean(s);
    return c;
}

// The circle of confusion pass with the circle averaged over the frames (luminous_dof_after_average_fs): the picture's
// colour as above, the average's circle at the texel in alpha.
fragment float4 luminous_dof_after_cof_averaged_fs(LuminousFullscreenOut in [[stage_in]],
                                                   constant LuminousDoFAfterConstants& d [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
                                                   texture2d<float> frame [[texture(LUMINOUS_TONE_TEXTURE_FRAME)]],
                                                   texture2d<float> average [[texture(LUMINOUS_TONE_TEXTURE_DOF_AVERAGE)]])
{
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    float4 c = frame.sample(linearClamp, in.uv, level(0.0));
    const int2 size = int2(average.get_width(), average.get_height());
    const float sc = average.read(uint2(clamp(int2(in.position.xy), int2(0), size - 1))).r;
    c.a = sc / max(d.maxCoF, 1e-6) * 0.5 + 0.5;
    return c;
}

namespace luminous_dof_after
{
// Second Life's clampHDRRange: infinities to 1, NaNs to 0, the rest within 0 to 11.2.
inline float3 clampHDRRange(float3 c)
{
    c = select(c, float3(1.0), isinf(c));
    c = select(c, float3(0.0), isnan(c));
    return clamp(c, 0.0, 11.2);
}
}

// postDeferredF.glsl's gather, into the lower left of its target (the viewport is the gather's region, which spans the
// whole live view): rings of samples within the circle of confusion, read nearest from the circle of confusion pass, in
// texels of the live view. Nearer than the focus every sample counts; beyond it only those more out of focus than the
// ring, so the background does not spread over what is in focus. With d.weightedBlur (LuminousMetalFXDoFAfterEdge 4,
// 6, 7) alpha is the averaged mix weight read bilinearly at the texel's centre, by which the present weighs the texel's
// blur (luminous_dof_after::weightedBlur); bound in any case.
fragment float4 luminous_dof_after_gather_fs(LuminousFullscreenOut in [[stage_in]],
                                             constant LuminousDoFAfterConstants& d [[buffer(LUMINOUS_TONE_BUFFER_DOF)]],
                                             texture2d<float> cofMap [[texture(LUMINOUS_TONE_TEXTURE_DOF_COF)]],
                                             texture2d<float> average [[texture(LUMINOUS_TONE_TEXTURE_DOF_AVERAGE)]])
{
    constexpr sampler nearestClamp(filter::nearest, address::clamp_to_edge);
    constexpr float PI = 3.14159265358979323846264;
    const float2 tc = in.uv;
    float4 diff = cofMap.sample(nearestClamp, tc, level(0.0));
    float w = 1.0;
    float sc = (diff.a * 2.0 - 1.0) * d.maxCoF;
    // sample quite uniformly spaced points within a circle, for a circular 'bokeh'
    if (sc > 0.5)
    {
        while (sc > 0.5)
        {
            const int its = int(max(1.0, sc * 3.7));
            for (int i = 0; i < its; ++i)
            {
                const float ang = sc + float(i) * 2.0 * PI / float(its); // sc is added for rotary perturbance
                const float2 samp = sc * float2(sin(ang), cos(ang));
                const float4 s = cofMap.sample(nearestClamp, tc + samp / d.renderSize, level(0.0));
                // de-weight dull areas to make highlights 'pop'
                const float wg = 0.25 + s.r + s.g + s.b;
                diff += wg * s;
                w += wg;
            }
            sc -= 1.0;
        }
    }
    else if (sc < -0.5)
    {
        sc = abs(sc);
        while (sc > 0.5)
        {
            const int its = int(max(1.0, sc * 3.7));
            for (int i = 0; i < its; ++i)
            {
                const float ang = sc + float(i) * 2.0 * PI / float(its); // sc is added for rotary perturbance
                const float2 samp = sc * float2(sin(ang), cos(ang));
                const float4 s = cofMap.sample(nearestClamp, tc + samp / d.renderSize, level(0.0));
                // sampled pixel is more "out of focus" than current sample radius
                if (abs(s.a * 2.0 - 1.0) * d.maxCoF > sc)
                {
                    const float wg = 0.25 + s.r + s.g + s.b;
                    diff += wg * s;
                    w += wg;
                }
            }
            sc -= 1.0;
        }
    }
    diff /= w;
    diff.rgb = luminous_dof_after::clampHDRRange(diff.rgb);
    if (d.weightedBlur > 0.5)
    {
        constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
        const float weight = average.sample(linearClamp, tc, level(0.0)).r;
        diff.a = weight > 0.0 ? min(weight, 1.0) : 0.0; // not above 0: in focus, or a NaN
    }
    return diff;
}
