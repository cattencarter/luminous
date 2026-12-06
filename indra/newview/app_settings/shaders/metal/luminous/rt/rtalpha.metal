// Ray-traced reflections: the lowest and highest alpha of a texture as the GPU holds it.
//
// - luminous_rt_alpha_range: one thread per texel of the texture's level 0. Its alpha times 255, rounded, is folded
//   over the SIMD group, and one lane per group takes the group's lowest into out[0] (atomic minimum) and its highest
//   into out[1] (atomic maximum); the caller fills 255 and 0 first. The texel is sampled at its centre with a nearest
//   filter and no mip filter, which reads level 0 of every pixel format a shader may sample (block-compressed ones
//   included) and applies the texture's swizzle as drawing does: a format without alpha reads 1.

#include <metal_stdlib>

using namespace metal;

kernel void luminous_rt_alpha_range(texture2d<float, access::sample> t [[texture(0)]],
                                    device atomic_uint* out [[buffer(4)]],
                                    uint2 p [[thread_position_in_grid]])
{
    constexpr sampler texel(coord::pixel, filter::nearest, mip_filter::none, address::clamp_to_edge);
    if (p.x >= t.get_width() || p.y >= t.get_height())
    {
        return;
    }
    const float alpha = t.sample(texel, float2(p) + 0.5).a;
    const uint a = uint(rint(saturate(alpha) * 255.0));
    const uint low = simd_min(a);
    const uint high = simd_max(a);
    if (simd_is_first())
    {
        atomic_fetch_min_explicit(&out[0], low, memory_order_relaxed);
        atomic_fetch_max_explicit(&out[1], high, memory_order_relaxed);
    }
}
