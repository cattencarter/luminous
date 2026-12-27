// Second Life's depth of field after MetalFX temporal's scaler (LuminousMetalFXDoFAfter), in a frame drawn for the
// scaler. The scaler is given the frame without the blur; after it, in the present (dofafter.metal, temporal.metal):
// - the circle of confusion pass, at the live view's size: per texel the scaled frame's colour from one bilinear tap at
//   the texel's centre (a box of 2 x 2 of its pixels where the scaled frame is twice the size each way), and the
//   circle of confusion as cofF.glsl makes it, from the frame's depth read where the camera without the jitter saw the
//   place (the four depth texels round it, their circles blended bilinearly); with LuminousMetalFXDoFAfterEdge 1 to 3
//   the circle averaged over the frames instead (the average pass before it, below), with 4 to 6 this frame's, with 7
//   its mean over the jitter cycle (below);
// - the gather, postDeferredF.glsl's rings and weights, at the live view's size times CameraDoFResScale, in texels of
//   the live view;
// - the mix of the scaled frame and the blur by the circle of confusion, by the present, at the world view's size, as
//   dofCombineF.glsl mixes them, its weight and transition in the world view's pixels. The circle of confusion, the
//   blur and the colours that guide the edge (below) are read at the place the present reads the scaled frame.
//
// The average (LuminousMetalFXDoFAfterEdge 1 to 3): the depth's texels are the jittered camera's, so the circle at a
// place along an edge of the depth changes from frame to frame with the jitter, in steps of the live view's texels.
// Averaged over the frames, from the depth texel the place lies in, the circle along an edge settles where the edge
// lies within a texel, and the mix reads it bilinearly; the last average is read where the place was in the last frame
// and kept within this frame's circles round the place, so an edge that moves leaves no trail (dofafter.metal).
//
// Guided by the scaled frame (LuminousMetalFXDoFAfterEdge 2 and 3, the average as with 1): a pixel of the world view
// takes the averaged circles of the four texels round it, each weighted by its bilinear weight times how alike the
// texel's colour (the scaled frame over the texel, from the circle of confusion pass) is to the pixel's own colour in
// the scaled frame. A pixel that looks like the outline in focus takes its circle, one that looks like the background
// beside it the background's, so the line between sharp and blurred lies where the scaled frame's colours change, at
// the world view's pixels, rather than along the live view's texels (luminous_dof_after::mixed). With 3 the same
// weights average the mix weight each texel's circle gives rather than the circle, so a pixel the guide gives partly
// to each side takes that share of the blur, where a small share of a blurred texel's circle already blurs it whole.
//
// The mix weight averaged (LuminousMetalFXDoFAfterEdge 4 and 5): the average pass averages, the same way, the mix weight
// dofCombineF.glsl gives the circle of the depth texel the place lies in, rather than the circle. The weight is whole at
// a fraction of the largest circle, so where a circle between both sides' is turned into a weight the line between
// sharp and blurred is a step on the live view's texels; averaged after it, the weight is the share of the texel the
// blurred side covers, and read bilinearly by the mix it is a ramp about a texel wide across the place the edge lies,
// as the scaler's own coverage of an outline is. With 4 the blur is also read weighted by it: the gather keeps the
// averaged weight at each of its texels in alpha, and the mix takes the four gather texels round a place by their
// bilinear weights times those, normalised, so a gather texel in focus, which holds its own colour, gives nothing to
// the blur mixed in beside it (luminous_dof_after::weightedBlur).
//
// The mix weight's mean over the jitter cycle (LuminousMetalFXDoFAfterEdge 6, the blur read weighted by it as with 4):
// the scaler's jitter repeats every LUMINOUS_TONE_DOF_CYCLE_SLOTS frames, and an average that takes a share of each new
// frame never settles on what repeats: at an edge it moves through the cycle while the view stands still. Instead each
// texel keeps the weights of the last frames, one slot per place in the jitter's cycle, each read where the place was
// in the last frame and kept within this frame's range round the place as the average is, this frame's weight in its
// own slot, and the mix weight is their plain mean (dofafter.metal, luminous_dof_after_cycle_fs): with the camera and
// the scene still, the share of the texel the blurred side covers over the whole cycle, the same every frame; moving,
// the mean of the last frames.
//
// The circle's mean over the jitter cycle too (LuminousMetalFXDoFAfterEdge 7, otherwise as 6): the same pass keeps the
// circle of the depth texel the place lies in the same way, one slot per place in the cycle beside the mix weight's,
// each read where the place was in the last frame and kept within this frame's circles of the 3 x 3 depth texels round
// it, and the circle of confusion pass takes their plain mean as the circle the gather reads
// (luminous_dof_after_cycle_circle_fs, luminous_dof_after_cof_cycle_fs). With the view still, which of the gather's
// samples count near an edge and how far its rings reach stay the same from frame to frame.
//
// What the present shows (LuminousMetalFXDoFAfterShow, a developer tool): the mix, or one of its parts alone in its
// place, every pass drawn as for the mix: the scaled frame unmixed, the blur as the mix reads it, the mix weight as
// grey, or the circle of confusion pass's circle as the gather reads it, as grey (luminous_dof_after::shown).

#ifndef LUMINOUS_TONE_DOFAFTER_H
#define LUMINOUS_TONE_DOFAFTER_H

#include "luminous/common/fullscreen.h"
#include "luminous/tone/toneshared.h"

namespace luminous_dof_after
{
// The colour edge in the circle of confusion pass's colours (display-referred, 0 to 1): the range of luma among the four
// texels round a place, below which they count as alike and above which as an edge.
constant float EDGE_ALIKE = 0.03;
constant float EDGE_DIFFERS = 0.12;

// The guide (LuminousMetalFXDoFAfterEdge 2 and 3): a texel's weight falls with the distance between its colour and the
// pixel's (display-referred rgb, 0 to 1) as a Gaussian of this spread. The mix's weight is whole once the circle is a
// fifth of the largest at the usual maximum blur, and sooner at a larger one, so a few hundredths of a blurred
// texel's circle in a pixel's already blur it in part: a texel 0.25 away in colour weighs under 2e-4 of one alike,
// while one 0.02 to 0.05 away, as the texture within a surface lies between a pixel and its texel, keeps 0.7 to 0.95
// of its weight.
constant float GUIDE_SPREAD = 0.06;
// Each texel keeps at least this share of its bilinear weight in the guide, so that where no texel with a bilinear
// weight looks like the pixel the four are blended bilinearly.
constant float GUIDE_FLOOR = 1e-4;
// The guide is weighed only where the mix weights of the four texels' circles lie further apart than this; nearer,
// any weights give the same mix within it (most of the picture: inside a surface, or across one whose depth changes
// slowly).
constant float GUIDE_LEAST = 1.0 / 512.0;

// The blur weighted by the averaged mix weight (LuminousMetalFXDoFAfterEdge 4, 6, 7): where the four gather texels' weights
// sum to no more than this, all four are in focus, and they are blended bilinearly.
constant float WEIGHTED_BLUR_LEAST = 1e-5;

inline float luma(float3 c)
{
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// cofF.glsl's circle of confusion of a depth buffer value, in texels of the live view: positive nearer than the focus,
// negative beyond it, within maxCoF.
inline float circleOfConfusion(float z, thread const LuminousDoFAfterConstants& d)
{
    const float4 ndc = float4(0.0, 0.0, z * 2.0 - 1.0, 1.0);
    const float depth = dot(d.invProjZ, ndc) / dot(d.invProjW, ndc);
    float sc = (depth - d.focalDistance) / -depth * d.blurConstant;
    sc /= d.magnification;
    const float pixelLength = d.tanPixelAngle * -d.focalDistance;
    sc = sc / pixelLength * 1.414;
    const float lens = sc * d.lensShare;
    sc = clamp(sc, -d.maxCoF, d.maxCoF);
    if (d.lensShare > 0.0)
    {
        const float rest = sqrt(max(sc * sc - lens * lens, 0.0) + lens * lens * d.lensFill * d.lensFill);
        sc = sign(sc) * min(rest, d.maxCoF);
    }
    return sc;
}

// dofCombineF.glsl's mix weight of a circle of confusion (texels of the live view) in the world view's pixels.
inline float mixWeight(float circle, thread const LuminousDoFAfterConstants& d)
{
    const float pixels = abs(circle) * d.outputSize.y / max(d.renderSize.y, 1.0);
    return min(pixels * d.resScale * d.resScale, 1.0);
}

// What the average pass averages of a depth buffer value: the circle of confusion, or with d.averagedWeight its mix
// weight.
inline float averagedOf(float z, thread const LuminousDoFAfterConstants& d)
{
    const float circle = circleOfConfusion(z, d);
    return d.averagedWeight > 0.5 ? mixWeight(circle, d) : circle;
}

// The blur at q (texels of the gather, within its region) weighted by the averaged mix weight (LuminousMetalFXDoFAfterEdge
// 4, 6, 7): the four gather texels round q, each by its bilinear weight times the averaged weight at its centre, which the
// gather keeps in alpha, normalised; where all four are in focus (WEIGHTED_BLUR_LEAST), or a weight is not a number,
// their bilinear blend.
inline float4 weightedBlur(texture2d<float> blurMap, float2 q, float2 region)
{
    const float2 p = q - 0.5;
    const float2 f = p - floor(p);
    const int2 i = int2(floor(p));
    const int2 last = max(int2(region) - 1, int2(0));
    const float4 b00 = blurMap.read(uint2(clamp(i, int2(0), last)));
    const float4 b10 = blurMap.read(uint2(clamp(i + int2(1, 0), int2(0), last)));
    const float4 b01 = blurMap.read(uint2(clamp(i + int2(0, 1), int2(0), last)));
    const float4 b11 = blurMap.read(uint2(clamp(i + int2(1, 1), int2(0), last)));
    const float4 bilinear = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
    const float4 w = bilinear * float4(b00.a, b10.a, b01.a, b11.a);
    const float sum = w.x + w.y + w.z + w.w;
    const float4 k = sum > WEIGHTED_BLUR_LEAST ? w / sum : bilinear;
    return b00 * k.x + b10 * k.y + b01 * k.z + b11 * k.w;
}

// The mix weight at a place from the circle of confusion pass (LuminousMetalFXDoFAfterEdge 0 to 3), dofCombineF.glsl's
// weight in the world view's pixels; at, sharp and outputSize as for mixed below.
//
// The edge: the circle of confusion pass's four texels round the place give its circle. Guided (d.guided, with the
// circle averaged over the frames), where their circles differ (GUIDE_LEAST): their circles weighted by the bilinear
// weights times a Gaussian of how far each texel's colour lies from sharp's (GUIDE_SPREAD), relative to the nearest of
// the four, and normalised; where the four are alike in colour that is the bilinear blend, and a texel across an edge,
// or one the edge runs through, whose colour is a mix of both sides, gives way to the texels on the pixel's own side.
// With d.guided 2 the same weights average the mix weight each texel's circle gives instead of the circle. With the
// circle averaged over the frames alone (d.averaged), their circles blended bilinearly, everywhere. Otherwise, where
// their colours differ the place lies on an edge in the picture, and the sharpest of the four (the smallest circle) is
// taken, so that an outline in focus keeps its edge against the blur beside it however the depth's coarser texels fall
// under it; where their colours are alike, their circles blended bilinearly, as a mistake there does not show.
inline float circleWeight(texture2d<float> cofMap, float2 at, float4 sharp, float2 outputSize,
                          thread const LuminousDoFAfterConstants& d)
{
    const int2 size = int2(cofMap.get_width(), cofMap.get_height());
    const int2 last = size - 1;
    const float2 p = at * float2(size) - 0.5;
    const float2 f = p - floor(p);
    const int2 i = int2(floor(p));
    const float4 t00 = cofMap.read(uint2(clamp(i, int2(0), last)));
    const float4 t10 = cofMap.read(uint2(clamp(i + int2(1, 0), int2(0), last)));
    const float4 t01 = cofMap.read(uint2(clamp(i + int2(0, 1), int2(0), last)));
    const float4 t11 = cofMap.read(uint2(clamp(i + int2(1, 1), int2(0), last)));
    const float4 coc = float4(t00.a, t10.a, t01.a, t11.a) * 2.0 - 1.0;
    const float blended = mix(mix(coc.x, coc.y, f.x), mix(coc.z, coc.w, f.x), f.y);
    float c = blended;
    float4 w = float4(0.0); // the guide's weights, normalised; all 0 where it is not weighed
    if (d.guided > 0.5)
    {
        const float circleRange = max(max(coc.x, coc.y), max(coc.z, coc.w)) - min(min(coc.x, coc.y), min(coc.z, coc.w));
        const float weightPerCircle = d.maxCoF * outputSize.y / max(d.renderSize.y, 1.0) * d.resScale * d.resScale;
        if (circleRange * weightPerCircle > GUIDE_LEAST) // not above: alike, or a NaN
        {
            const float4 apart = float4(distance_squared(sharp.rgb, t00.rgb), distance_squared(sharp.rgb, t10.rgb),
                                        distance_squared(sharp.rgb, t01.rgb), distance_squared(sharp.rgb, t11.rgb));
            const float nearest = min(min(apart.x, apart.y), min(apart.z, apart.w));
            const float4 bilinear = float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
            w = bilinear * (exp((nearest - apart) / (2.0 * GUIDE_SPREAD * GUIDE_SPREAD)) + GUIDE_FLOOR);
            const float sum = w.x + w.y + w.z + w.w;
            w = sum > 0.0 ? w / sum : float4(0.0); // not above 0: a NaN or infinity in the colours
            c = sum > 0.0 ? dot(w, coc) : blended;
        }
    }
    else if (!(d.averaged > 0.5))
    {
        float sharpest = coc.x;
        sharpest = abs(coc.y) < abs(sharpest) ? coc.y : sharpest;
        sharpest = abs(coc.z) < abs(sharpest) ? coc.z : sharpest;
        sharpest = abs(coc.w) < abs(sharpest) ? coc.w : sharpest;
        const float4 l = float4(luma(t00.rgb), luma(t10.rgb), luma(t01.rgb), luma(t11.rgb));
        const float range = max(max(l.x, l.y), max(l.z, l.w)) - min(min(l.x, l.y), min(l.z, l.w));
        const float edge = smoothstep(EDGE_ALIKE, EDGE_DIFFERS, range);
        c = mix(blended, sharpest, edge);
    }

    // dofCombineF.glsl's weight, in the world view's pixels.
    const float res = d.resScale;
    const float pixels = abs(c) * d.maxCoF * outputSize.y / max(d.renderSize.y, 1.0);
    float a = min(pixels * res * res, 1.0);
    if (d.guided > 1.5 && any(w > 0.0))
    {
        const float4 texelPixels = abs(coc) * d.maxCoF * outputSize.y / max(d.renderSize.y, 1.0);
        a = dot(w, min(texelPixels * res * res, 1.0));
    }
    return a;
}

// The mix weight at a place: the average's (d.averagedWeight), the mix weight averaged over the frames or its mean over
// the jitter cycle, read bilinearly at the place as it is; otherwise circleWeight's. at, sharp and outputSize as for
// mixed below.
inline float weightAt(texture2d<float> cofMap, texture2d<float> weightMap, float2 at, float4 sharp, float2 outputSize,
                      thread const LuminousDoFAfterConstants& d)
{
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    return d.averagedWeight > 0.5 ? weightMap.sample(linearClamp, at, level(0.0)).r
                                  : circleWeight(cofMap, at, sharp, outputSize, d);
}

// The blur at a place (0 to 1 over the world view), read bilinearly within the gather's texels, or weighted by the
// averaged mix weight (d.weightedBlur, weightedBlur).
inline float4 blurAt(texture2d<float> blurMap, float2 at, thread const LuminousDoFAfterConstants& d)
{
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    const float2 blurSize = float2(blurMap.get_width(), blurMap.get_height());
    const float2 q = clamp(at * d.region, float2(0.5), max(d.region - 0.5, float2(0.5)));
    return d.weightedBlur > 0.5 ? weightedBlur(blurMap, q, d.region)
                                : blurMap.sample(linearClamp, q / blurSize, level(0.0));
}

// One part of the depth of field alone, in place of the mix (d.show, LuminousMetalFXDoFAfterShow): 1 sharp, the scaled
// frame's colour unmixed; 2 the blur the mix takes at the place; 3 the mix weight there as grey, 0 to 1; 4 the circle of
// confusion pass's circle as the gather reads it (the texel the place lies in, nearest) as grey, |circle| / maxCoF. The
// alpha is sharp's.
inline float4 shown(texture2d<float> cofMap, texture2d<float> blurMap, texture2d<float> weightMap, float2 at,
                    float4 sharp, float2 outputSize, thread const LuminousDoFAfterConstants& d)
{
    float3 c = sharp.rgb;
    if (d.show > 3.5)
    {
        constexpr sampler nearestClamp(filter::nearest, address::clamp_to_edge);
        c = float3(abs(cofMap.sample(nearestClamp, at, level(0.0)).a * 2.0 - 1.0));
    }
    else if (d.show > 2.5)
    {
        const float a = weightAt(cofMap, weightMap, at, sharp, outputSize, d);
        c = float3(a > 0.0 ? min(a, 1.0) : 0.0); // not above 0: in focus, or a NaN
    }
    else if (d.show > 1.5)
    {
        c = blurAt(blurMap, at, d).rgb;
    }
    return float4(c, sharp.a);
}

// The scaled frame's colour at a place mixed with the blur by the circle of confusion there, as dofCombineF.glsl mixes
// them. sharp is the colour the present read of frame at at (0 to 1 over the world view); outputSize is the world
// view's size in pixels; weightMap the mix weight averaged over the frames, or its mean over the jitter cycle
// (d.averagedWeight), else not read. With d.averagedWeight the weight is the average's, read bilinearly at the place as
// it is, and with d.weightedBlur the blur is read weighted by it (weightedBlur); otherwise the weight is circleWeight's.
// With d.show one part alone instead (shown).
inline float4 mixed(texture2d<float> frame, texture2d<float> cofMap, texture2d<float> blurMap, texture2d<float> weightMap,
                    float2 at, float4 sharp, float2 outputSize, thread const LuminousDoFAfterConstants& d)
{
    if (d.show > 0.5)
    {
        return shown(cofMap, blurMap, weightMap, at, sharp, outputSize, d);
    }
    constexpr sampler linearClamp(filter::linear, address::clamp_to_edge);
    const float res = d.resScale;
    const float a = weightAt(cofMap, weightMap, at, sharp, outputSize, d);
    if (!(a > 0.0))
    {
        return sharp;
    }
    float4 diff = sharp;
    if (a > 0.25 && a < 0.75)
    {
        // help out the transition a bit
        const float2 sc = float2(a / res) / outputSize;
        float4 col = frame.sample(linearClamp, at + float2(sc.x, sc.y), level(0.0));
        col += frame.sample(linearClamp, at + float2(-sc.x, sc.y), level(0.0));
        col += frame.sample(linearClamp, at + float2(sc.x, -sc.y), level(0.0));
        col += frame.sample(linearClamp, at + float2(-sc.x, -sc.y), level(0.0));
        diff = mix(diff, col * 0.25, a);
    }
    float4 out = mix(diff, blurAt(blurMap, at, d), a);
    out.a = sharp.a;
    return out;
}
}

#endif // LUMINOUS_TONE_DOFAFTER_H
