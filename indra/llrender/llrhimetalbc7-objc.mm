/**
 * @file llrhimetalbc7-objc.mm
 * @brief The Metal backend's BC7 encoder: TEXTURE_ENCODE_BC7 textures encoded on the GPU from their staging texture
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

#if LL_RHI_METAL

#include "llrhimetal.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <vector>

// A TEXTURE_ENCODE_BC7 texture takes its uploads in a staging texture of the matching uncompressed format
// (metalEncodeStaging). Its generateMipmaps makes the staging texture's mips with the backend's own filter, the same
// as an uncompressed texture's, then one compute pass encodes every level into BC7 blocks in a Shared buffer (one
// thread per 4x4 block, mode 6: llrhimetalbc7.metal.inc), and one encoder of copies moves each level's blocks into the
// texture. The compute pass's end makes the blocks visible to the copies (MetalEncoder::endComputePass), and the
// copies' encoder waits for the queue's earlier work (MetalDevice::openCopies). The buffer and the staging texture
// are released through the frame lifecycle when the GPU has finished with them.
// <Luminous> While the per-texture check is on, a colour texture's level 0 gets a second pass (r3 item 9): level 0's
// dispatch lists the blocks the check counts against the texture (a list after the check's counts in the same buffer),
// and one indirect dispatch right after it, in the same pass, encodes each listed block again with BC7's two-subset
// modes (bc7_encode_two_simd, one SIMD group per block), keeping the better block and moving the check's counts with it.

namespace LL::RHI
{

namespace
{
    const char* const BC7_SOURCE =
#include "llrhimetalbc7.metal.inc"
        ;

    /// The kernel's constants for one level (BC7Level in the MSL). With check (level 0 while the per-texture check is
    /// on) the kernel counts the level's blocks by their errors into the counts after the blocks (BC7Stat); the
    /// check adds 3-5 % to a 1024 texture's encode and up to 0.8 ms to a 2048 one with much alpha (base M4). content
    /// is the texture's EncodeContent (BC7_CONTENT_* in the MSL): how the encoder weighs alpha and what the check
    /// counts.
    struct BC7Level
    {
        U32 width;
        U32 height;
        U32 blocksWide;
        U32 srgb;
        U32 check;
        U32 content;
    };

    /// The kernel's counts for level 0, after the level's blocks (BC7_STAT_* in the MSL): 8 buckets per error (only
    /// buckets 4 to 7 are counted, the ones the rule reads) and the alpha flips.
    enum BC7Stat : U32
    {
        STAT_SEVERE = 8,  // worst channel error (colour: of a texel that is seen; data: any; legacy normal: alpha): over 16, 24, 32, 48, 64, 96, 128 levels
        STAT_FLIPS = 16,  // texels whose alpha crossed 128 (colour only)
        STAT_NORMAL = 17, // worst angle of a normal (BC5 rebuilt, a legacy normal map's): over 2, 4, 8, 12, 16, 24, 32 degrees
        STAT_COUNT = 32
    };
    constexpr U64 STATS_BYTES = STAT_COUNT * 4;

    /// The blocks in a histogram's buckets from bucket on.
    U32 countFrom(const U32* stats, U32 base, U32 bucket)
    {
        U32 n = 0;
        for (U32 b = bucket; b < 8; ++b)
        {
            n += stats[base + b];
        }
        return n;
    }

    /// Whether a texture's counts fail its check (calibrated on the offline corpus of 1792 textures, notes
    /// 2026-11-23/j2c-bc7-r2/quality/check: 4 % of them fail, 2.3 % of their bytes): one block with a texel that is seen
    /// off by more than 96 levels (a sign's edge where three colours meet), blocks off by more than 64 over 1/256 of
    /// them, cut-out edges that move in more texels than a quarter of the blocks; for BC5 one normal turned by more than
    /// 24 degrees, or normals turned by more than 12 degrees in over 1/64 of the blocks. (A colour error measured
    /// against the block's own variation was tried offline and caught nothing the texel error did not.) BC7 whose alpha
    /// is not coverage (r2d, the labelled legacy normal and specular maps of quality/r2d): the same severe counts over
    /// every texel and channel (a specular map), or over the glossiness alone with the normal map's angles judged as
    /// BC5's; no flips.
    bool checkFails(const U32* stats, U32 blocks0, bool bc5, EncodeContent content)
    {
        const bool normalFails =
            countFrom(stats, STAT_NORMAL, 6) > 0 || countFrom(stats, STAT_NORMAL, 4) > std::max(4u, blocks0 / 64);
        if (bc5)
        {
            return normalFails;
        }
        const bool severeFails =
            countFrom(stats, STAT_SEVERE, 6) > 0 || countFrom(stats, STAT_SEVERE, 5) > std::max(1u, blocks0 / 256);
        if (content == EncodeContent::LegacyNormal)
        {
            return normalFails || severeFails;
        }
        if (content == EncodeContent::Data)
        {
            return severeFails;
        }
        return severeFails || stats[STAT_FLIPS] > std::max(16u, blocks0 / 4);
    }

    constexpr U32 BC7_GROUP = 8; // threads per threadgroup side

    /// <Luminous> The second pass (r3 item 9): one threadgroup of one SIMD group per listed block, and the list after
    /// the check's counts: 4 words (the blocks that asked, then the indirect dispatch's threadgroups x, y, z), then 4
    /// words per listed block, at most BC7_TWO_LIST_MAX blocks (the same number in the MSL; a texture whose level 0
    /// lists more keeps the first encode of the others: the offline corpus of 1792 textures lists 1256 at most).
    constexpr U32 BC7_TWO_GROUP = 32;
    constexpr U32 BC7_TWO_LIST_MAX = 4096;
    constexpr U64 BC7_TWO_HEADER_BYTES = 16;
    constexpr U64 BC7_TWO_ENTRY_BYTES = 16;
}

void MetalDevice::pollBC7()
{
    if (mBC7Ready.load() && !mBC5Ready.load() && !mBC5Broken)
    {
        // <Luminous> BC5 (PBR normal maps) from the same library: optional, BC7 works without it
        if (mBC5Pipeline.isNull())
        {
            ComputePipelineDesc desc;
            desc.function = "bc5_encode";
            desc.threadsPerThreadgroup = { BC7_GROUP, BC7_GROUP, 1 };
            mBC5Pipeline = getComputePipeline(*mBC7Library, desc); // compiles in the background
            if (mBC5Pipeline.isNull())
            {
                LL_WARNS("RHI") << "BC5 encoder: no pipeline (PBR normal maps are made BC7)" << LL_ENDL;
                mBC5Broken = true;
                return;
            }
        }
        const CompileStatus bc5 = mBC5Pipeline->status();
        if (bc5 == CompileStatus::Pending)
        {
            return;
        }
        if (bc5 != CompileStatus::Ready)
        {
            LL_WARNS("RHI") << "BC5 encoder: the pipeline was not made (PBR normal maps are made BC7)" << LL_ENDL;
            mBC5Broken = true;
            return;
        }
        LL_INFOS("RHI") << "BC5 encoder ready" << LL_ENDL;
        mBC5Ready = true;
        return;
    }
    if (mBC7Broken || mBC7Ready.load())
    {
        return;
    }
    if (mBC7Library.isNull())
    {
        NativeSource source;
        source.name = "BC7 encoder";
        source.text = BC7_SOURCE;
        mBC7Start = std::chrono::steady_clock::now();
        mBC7Library = createNativeLibrary(source); // compiles in the background
        if (mBC7Library.isNull())
        {
            LL_WARNS("RHI") << "BC7 encoder: no library" << LL_ENDL;
            mBC7Broken = true;
            return;
        }
    }
    const CompileStatus library = mBC7Library->status();
    if (library == CompileStatus::Pending)
    {
        return;
    }
    if (library != CompileStatus::Ready)
    {
        LL_WARNS("RHI") << "BC7 encoder: the library did not compile: " << mBC7Library->log() << LL_ENDL;
        mBC7Broken = true;
        return;
    }
    if (mBC7Pipeline.isNull())
    {
        ComputePipelineDesc desc;
        desc.function = "bc7_encode";
        desc.threadsPerThreadgroup = { BC7_GROUP, BC7_GROUP, 1 };
        mBC7Pipeline = getComputePipeline(*mBC7Library, desc); // compiles in the background
        if (mBC7Pipeline.isNull())
        {
            LL_WARNS("RHI") << "BC7 encoder: no pipeline" << LL_ENDL;
            mBC7Broken = true;
            return;
        }
    }
    // <Luminous> The second pass (bc7_encode_two_simd) compiles beside bc7_encode and is settled before bc7Ready;
    // optional: without it the blocks the check counts keep their first encode
    if (mBC7TwoPipeline.isNull() && !mBC7TwoBroken)
    {
        ComputePipelineDesc desc;
        desc.function = "bc7_encode_two_simd";
        desc.threadsPerThreadgroup = { BC7_TWO_GROUP, 1, 1 };
        mBC7TwoPipeline = getComputePipeline(*mBC7Library, desc); // compiles in the background
        if (mBC7TwoPipeline.isNull())
        {
            LL_WARNS("RHI") << "BC7 encoder: no second-pass pipeline (no two-subset blocks)" << LL_ENDL;
            mBC7TwoBroken = true;
        }
    }
    const CompileStatus pipeline = mBC7Pipeline->status();
    if (pipeline == CompileStatus::Pending)
    {
        return;
    }
    if (pipeline != CompileStatus::Ready)
    {
        LL_WARNS("RHI") << "BC7 encoder: the pipeline was not made" << LL_ENDL;
        mBC7Broken = true;
        return;
    }
    if (!mBC7TwoBroken)
    {
        const CompileStatus two = mBC7TwoPipeline->status();
        if (two == CompileStatus::Pending)
        {
            return;
        }
        // its lanes work together as one SIMD group: a threadgroup must be exactly one
        IdMTLComputePipelineState state =
            two == CompileStatus::Ready ? metalComputePipelineState(mBC7TwoPipeline.get()) : nil;
        if (!state || state.threadExecutionWidth != BC7_TWO_GROUP)
        {
            LL_WARNS("RHI") << "BC7 encoder: the second-pass pipeline was not made"
                            << (state ? " for SIMD groups of 32" : "") << " (no two-subset blocks)" << LL_ENDL;
            mBC7TwoBroken = true;
            mBC7TwoPipeline = nullptr;
        }
    }
    LL_INFOS("RHI") << "BC7 encoder ready after "
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - mBC7Start)
                           .count()
                    << " ms" << LL_ENDL;
    mBC7Ready = true;
}

ComputePipeline* MetalDevice::bc7Pipeline()
{
    return mBC7Ready.load() ? mBC7Pipeline.get() : nullptr;
}

ComputePipeline* MetalDevice::bc5Pipeline()
{
    return mBC5Ready.load() ? mBC5Pipeline.get() : nullptr;
}

ComputePipeline* MetalDevice::bc7TwoPipeline()
{
    return mBC7Ready.load() && !mBC7TwoBroken ? mBC7TwoPipeline.get() : nullptr;
}

bool MetalEncoder::dispatchBC7Indirect(Buffer* arguments, U64 offset, DispatchSize threadsPerGroup)
{
    // encodeDispatch's steps, with Metal's indirect dispatch at the end (MTL4ComputeCommandEncoder.h:109)
    static const char* const call = "dispatchBC7Indirect";
    onRecordingThread(call);
    const MetalAllocation memory = arguments ? metalAllocation(arguments) : MetalAllocation();
    if (!memory.buffer || ((memory.offset + offset) & 3) != 0)
    {
        LL_WARNS("RHI") << call << ": the arguments' buffer has no GPU address 4-byte aligned at " << offset << LL_ENDL;
        return false;
    }
    bool barrier = false;
    if (!accept(call, mTracker.dispatch({ 1, 1, 1 }, threadsPerGroup, barrier)))
    {
        return false;
    }
    if (!mCompute && !openCompute())
    {
        return false;
    }
    IdMTLComputePipelineState state = metalComputePipelineState(mTracker.computePipeline());
    if (!state)
    {
        LL_WARNS("RHI") << call << ": compute pipeline '" << mTracker.computePipeline()->desc().function
                        << "' failed to compile" << LL_ENDL;
        return false;
    }
    if (!bindForDispatch(call))
    {
        return false;
    }
    if (mComputeStamp.wantsProgram)
    {
        mDevice.passTimes().noteProgram(mComputeStamp, state.label);
    }
    if (state != mComputeState)
    {
        [mCompute setComputePipelineState:state];
        mComputeState = state;
    }
    if (barrier)
    {
        // what an earlier dispatch of the pass wrote, the arguments among it, comes first (MTL4CommandEncoder.h:113)
        [mCompute barrierAfterEncoderStages:MTLStageDispatch
                        beforeEncoderStages:MTLStageDispatch
                          visibilityOptions:MTL4VisibilityOptionDevice];
        ++mDispatchBarriers;
    }
    [mCompute dispatchThreadgroupsWithIndirectBuffer:memory.buffer.gpuAddress + memory.offset + offset
                               threadsPerThreadgroup:MTLSizeMake(threadsPerGroup.x, threadsPerGroup.y, threadsPerGroup.z)];
    ++mNativeDispatches;
    markNativeWrites(NativeStage::Compute);
    return true;
}

bool MetalEncoder::encodeBC7(Texture* texture)
{
    onRecordingThread("encodeBC7");
    if (!texture || !(texture->desc().usage & TEXTURE_ENCODE_BC7))
    {
        return false;
    }
    const TextureDesc& desc = texture->desc();
    Ref<Texture> staging = metalEncodeStaging(mDevice, texture, false);
    if (staging.isNull())
    {
        LL_WARNS_ONCE("RHI") << "BC7 encoder: a texture has no uploaded pixels to encode" << LL_ENDL;
        mDevice.noteBC7Failed();
        return false;
    }
    const bool bc5 = desc.format == Format::BC5_RG;
    if (desc.mipLevels > 1)
    {
        generateMipmaps(staging.get()); // the backend's own filter, as for an uncompressed texture
    }
    // An encode that cannot be made leaves the texture unwritten: the staging texture, every level made, goes to the
    // image as its uncompressed texture instead (the check's fallback, given out at the next pollBC7)
    auto fail = [&]()
    {
        mDevice.noteBC7Failed();
        mDevice.queueBC7Fallback(texture, staging);
        metalDropEncodeStaging(texture);
        return false;
    };
    ComputePipeline* pipeline = bc5 ? mDevice.bc5Pipeline() : mDevice.bc7Pipeline();
    if (!pipeline)
    {
        return fail();
    }
    if (mDevice.bc7FailTestDue()) // <Luminous> test only (LuminousTextureBC7FailTest): this fallback, on purpose
    {
        LL_INFOS_ONCE("RHI") << "BC7 encoder: an encode failed on purpose (LuminousTextureBC7FailTest)" << LL_ENDL;
        return fail();
    }
    // Each level's blocks one after another in one buffer.
    std::vector<U64> offsets(desc.mipLevels);
    U64 total = 0;
    U64 texels = 0;
    for (U32 level = 0; level < desc.mipLevels; ++level)
    {
        const U32 width = std::max(1u, desc.width >> level);
        const U32 height = std::max(1u, desc.height >> level);
        offsets[level] = total;
        total += U64((width + 3) / 4) * ((height + 3) / 4) * 16;
        texels += U64(width) * height;
    }
    // The per-texture check's counts after the blocks (level 0's), zeroed here
    const bool check = mDevice.bc7CheckOn();
    const U64 statsOffset = total;
    // <Luminous> r3 item 9: with the check on, a colour BC7 texture's level 0 lists the blocks the check counts against
    // it after the counts (the list is there whenever the kernel may write it, the second pass or not), and the second
    // pass encodes them again; level 0's blocks cap the list below BC7_TWO_LIST_MAX (each block is listed at most once)
    const U32 blocks0 = ((desc.width + 3) / 4) * ((desc.height + 3) / 4);
    const bool listTwo = check && !bc5 && desc.encodeContent == EncodeContent::Colour;
    ComputePipeline* two = listTwo ? mDevice.bc7TwoPipeline() : nullptr;
    const U64 listOffset = statsOffset + STATS_BYTES;
    const U64 listBytes = listTwo ? BC7_TWO_HEADER_BYTES + BC7_TWO_ENTRY_BYTES * std::min(BC7_TWO_LIST_MAX, blocks0) : 0;
    BufferDesc blocksDesc;
    blocksDesc.size = total + STATS_BYTES + listBytes; // the counts always there, so the kernel's counts are always bound
    blocksDesc.usage = BUFFER_STORAGE;
    Ref<Buffer> blocks = mDevice.createBuffer(blocksDesc, {}, "BC7 blocks");
    const MetalAllocation memory = blocks.notNull() ? metalAllocation(blocks.get()) : MetalAllocation();
    if (!memory.buffer)
    {
        LL_WARNS_ONCE("RHI") << "BC7 encoder: no buffer of " << total << " bytes for the blocks" << LL_ENDL;
        return fail();
    }
    if (!memory.cpu)
    {
        LL_WARNS_ONCE("RHI") << "BC7 encoder: the blocks' buffer has no CPU address for the check's counts" << LL_ENDL;
        return fail();
    }
    std::memset(memory.cpu + statsOffset, 0, STATS_BYTES);
    if (listTwo)
    {
        const U32 header[4] = { 0, 0, 1, 1 }; // no block listed; the second dispatch's threadgroups 0 x 1 x 1
        std::memcpy(memory.cpu + listOffset, header, sizeof(header));
    }
    ComputePassDesc pass;
    pass.name = bc5 ? "BC5 encode" : "BC7 encode";
    if (!beginComputePass(pass))
    {
        return fail();
    }
    setComputePipeline(pipeline);
    const bool srgb = desc.format == Format::BC7_RGBA_sRGB;
    for (U32 level = 0; level < desc.mipLevels; ++level)
    {
        BC7Level info;
        info.width = std::max(1u, desc.width >> level);
        info.height = std::max(1u, desc.height >> level);
        info.blocksWide = (info.width + 3) / 4;
        info.srgb = srgb ? 1 : 0;
        info.check = check && level == 0 ? 1 : 0;
        info.content = bc5 ? 0 : U32(desc.encodeContent);
        const U32 blocksHigh = (info.height + 3) / 4;
        setNativeTexture(NativeStage::Compute, 0, staging.get(), Access::Read, TextureRange{ level, 1 });
        setNativeBuffer(NativeStage::Compute, 0, blocks.get(), offsets[level], Access::Write);
        setNativeBuffer(NativeStage::Compute, 2, blocks.get(), statsOffset, Access::ReadWrite);
        if (!bc5)
        {
            // bc7_encode's list: written only at a checked colour level (listTwo); the counts stand in otherwise
            // (bound, never read)
            setNativeBuffer(NativeStage::Compute, 3, blocks.get(), listTwo ? listOffset : statsOffset,
                            listTwo ? Access::ReadWrite : Access::Read);
        }
        setNativeConstants(*this, NativeStage::Compute, 1, info);
        dispatchThreads({ info.blocksWide, blocksHigh, 1 }, { BC7_GROUP, BC7_GROUP, 1 });
        if (level == 0 && two)
        {
            // <Luminous> the second pass, with level 0's bindings: as many threadgroups as level 0 listed (the
            // list's x, y, z). The blocks' buffer, the list in it, is bound and level 0 wrote it, so the tracker puts
            // the barrier before it; the next level's dispatch gets one after it the same way, and the pass's end
            // makes its blocks and counts visible to the copies and the check.
            setComputePipeline(two);
            dispatchBC7Indirect(blocks.get(), listOffset + 4, { BC7_TWO_GROUP, 1, 1 });
            setComputePipeline(pipeline);
        }
    }
    endComputePass();
    IdMTL4ComputeCommandEncoder copies = mDevice.beginUploadCopies(@"BC7 blocks");
    if (!copies)
    {
        return fail();
    }
    for (U32 level = 0; level < desc.mipLevels; ++level)
    {
        const U32 width = std::max(1u, desc.width >> level);
        const U32 height = std::max(1u, desc.height >> level);
        const U32 rowBytes = ((width + 3) / 4) * 16;
        [copies copyFromBuffer:memory.buffer
                  sourceOffset:memory.offset + offsets[level]
             sourceBytesPerRow:rowBytes
           sourceBytesPerImage:U64(rowBytes) * ((height + 3) / 4)
                    sourceSize:MTLSizeMake(width, height, 1)
                     toTexture:metalTexture(texture)
              destinationSlice:0
              destinationLevel:level
             destinationOrigin:MTLOriginMake(0, 0, 0)
                       options:MTLBlitOptionNone];
    }
    mDevice.endCopies();
    for (U32 level = 0; level < desc.mipLevels; ++level)
    {
        metalMarkWritten(texture, level, 0);
    }
    if (check)
    {
        // the staging texture stays with the check until its verdict (pollBC7Checks)
        MetalDevice::BC7Check pending;
        pending.texture = texture;
        pending.staging = staging;
        pending.blocks = blocks;
        pending.statsOffset = statsOffset;
        pending.frame = mDevice.frameNumber();
        pending.blocks0 = blocks0;
        pending.bc5 = bc5;
        pending.content = bc5 ? EncodeContent::Colour : desc.encodeContent;
        mDevice.queueBC7Check(std::move(pending));
    }
    metalDropEncodeStaging(texture);
    mDevice.noteBC7(texels, total);
    return true;
}

void MetalDevice::pollBC7Checks()
{
    if (mBC7Checks.empty())
    {
        return;
    }
    const U64 completed = completedFrame();
    size_t kept = 0;
    for (size_t i = 0; i < mBC7Checks.size(); ++i)
    {
        BC7Check& check = mBC7Checks[i];
        if (check.frame > completed)
        {
            if (kept != i)
            {
                mBC7Checks[kept] = std::move(check);
            }
            ++kept;
            continue;
        }
        const MetalAllocation memory = metalAllocation(check.blocks.get());
        if (!memory.cpu || check.texture->getNumRefs() <= 1)
        {
            continue; // the image let the texture go before the verdict
        }
        U32 stats[STAT_COUNT];
        std::memcpy(stats, memory.cpu + check.statsOffset, sizeof(stats));
        ++mBC7CheckTotals.checked;
        const bool normal = check.content == EncodeContent::LegacyNormal;
        const bool data = check.content == EncodeContent::Data;
        mBC7CheckTotals.checkedNormal += normal ? 1 : 0;
        mBC7CheckTotals.checkedData += data ? 1 : 0;
        if (checkFails(stats, check.blocks0, check.bc5, check.content))
        {
            const U64 bytes = U64(check.texture->desc().width) * check.texture->desc().height * 4;
            ++mBC7CheckTotals.failed;
            mBC7CheckTotals.failedBytes += bytes;
            mBC7CheckTotals.failedBC5 += check.bc5 ? 1 : 0;
            mBC7CheckTotals.failedNormal += normal ? 1 : 0;
            mBC7CheckTotals.failedNormalBytes += normal ? bytes : 0;
            mBC7CheckTotals.failedData += data ? 1 : 0;
            mBC7CheckTotals.failedDataBytes += data ? bytes : 0;
            MetalBC7Fallback fallback;
            fallback.texture = check.texture.get();
            fallback.uncompressed = check.staging;
            fallback.hold = check.texture;
            mBC7Fallbacks.push_back(std::move(fallback));
        }
    }
    mBC7Checks.resize(kept);
}

API_AVAILABLE(macos(26.0)) void metalPollBC7(Device& device, bool compile)
{
    if (device.backend() == BackendType::Metal)
    {
        if (compile)
        {
            static_cast<MetalDevice&>(device).pollBC7();
        }
        static_cast<MetalDevice&>(device).pollBC7Checks();
    }
}

API_AVAILABLE(macos(26.0)) std::vector<MetalBC7Fallback> metalTakeBC7Fallbacks(Device& device)
{
    if (device.backend() != BackendType::Metal)
    {
        return {};
    }
    return static_cast<MetalDevice&>(device).takeBC7Fallbacks();
}

API_AVAILABLE(macos(26.0)) void metalSetBC7Check(Device& device, bool on)
{
    if (device.backend() == BackendType::Metal)
    {
        static_cast<MetalDevice&>(device).setBC7Check(on);
    }
}

API_AVAILABLE(macos(26.0)) void metalSetBC7FailTest(Device& device, U32 every)
{
    if (device.backend() == BackendType::Metal)
    {
        static_cast<MetalDevice&>(device).setBC7FailTest(every);
    }
}

API_AVAILABLE(macos(26.0)) MetalBC7CheckTotals metalBC7CheckTotals(Device& device)
{
    if (device.backend() != BackendType::Metal)
    {
        return {};
    }
    return static_cast<MetalDevice&>(device).bc7CheckTotals();
}

API_AVAILABLE(macos(26.0)) bool metalBC7Ready(Device& device)
{
    return device.backend() == BackendType::Metal && static_cast<MetalDevice&>(device).bc7Ready();
}

API_AVAILABLE(macos(26.0)) bool metalBC5Ready(Device& device)
{
    return device.backend() == BackendType::Metal && static_cast<MetalDevice&>(device).bc5Ready();
}

API_AVAILABLE(macos(26.0)) MetalBC7Totals metalBC7Totals(Device& device)
{
    MetalBC7Totals totals;
    if (device.backend() != BackendType::Metal)
    {
        return totals;
    }
    const MetalDevice::BC7Counts counts = static_cast<MetalDevice&>(device).bc7Counts();
    totals.textures = counts.textures;
    totals.texels = counts.texels;
    totals.bytes = counts.bytes;
    totals.failed = counts.failed;
    totals.stagingBytes = static_cast<MetalDevice&>(device).bc7StagingBytes();
    totals.stagingPeakBytes = static_cast<MetalDevice&>(device).bc7StagingPeak();
    return totals;
}

} // namespace LL::RHI

#endif // LL_RHI_METAL
