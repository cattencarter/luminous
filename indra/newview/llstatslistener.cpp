/**
 * @file llstatslistener.cpp
 * @brief EventAPI interface for querying performance statistics
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2026, Linden Research, Inc.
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

#include "llstatslistener.h"

#include "llinventorymodel.h"
#include "llinventorymodelbackgroundfetch.h"
#include "llimagegl.h"
#include "llviewerstats.h"
// <Luminous> the texture measurement (memory and time to sharp)
#include "llappviewer.h"
#include "llimagej2c.h"
#include "llimageworker.h"
#include "llrhi.h"
#include "llrhimetal.h"
#include "lltexturefetch.h"
#include "llviewertexture.h"
#include "llvertexbuffer.h" // <Luminous/> getPerfData: vertex_bytes
#include "llviewertexturelist.h"
#include "lldrawpoolwater.h" // <Luminous/>
#include "pipeline.h" // <Luminous/>
// </Luminous>

namespace
{
template <typename STAT, typename EXTRACTOR>
LLSD collectPeriodArray(LLTrace::PeriodicRecording& recording,
                        size_t num_periods,
                        const STAT& stat,
                        EXTRACTOR extractor)
{
    LLSD values = LLSD::emptyArray();
    for (size_t i = 1; i <= num_periods; ++i)
    {
        LLTrace::Recording& period = recording.getPrevRecording(i);
        if (period.hasValue(stat))
        {
            values.append((F64)extractor(period, stat));
        }
    }
    return values;
}

template <typename STAT, typename EXTRACTOR>
void setPeriodArray(LLSD& out,
                    const char* key,
                    LLTrace::Recording& last,
                    LLTrace::PeriodicRecording& recording,
                    size_t num_periods,
                    const STAT& stat,
                    EXTRACTOR extractor)
{
    if (last.hasValue(stat))
    {
        out[key] = collectPeriodArray(recording, num_periods, stat, extractor);
    }
}
}

LLStatsListener::LLStatsListener()
    : LLEventAPI("LLStats", "Query performance statistics")
{
    add("getPerfData",
        "Get performance data from the frame recording buffer, plus texture memory\n"
        "and inventory loading timing information.\n"
        "Reply contains [\"stats\"] with nested group maps.",
        &LLStatsListener::getPerfData,
        llsd::map("reply", LLSD()));
    // <Luminous> the offline quality check's labels
    add("getTextureRoles",
        "Fetched textures with a material role (LLImageGL::TextureRole bits), or in view above the level wanted,\n"
        "with the format of their texture now and their state.\n"
        "Reply contains [\"textures\"]: a map of UUID to [\"roles\"] and [\"format\"] (bc7, bc5 or other).",
        &LLStatsListener::getTextureRoles,
        llsd::map("reply", LLSD()));
}

// <Luminous>
void LLStatsListener::getTextureRoles(LLSD const & evt)
{
    LLEventAPI::Response response(LLSD(), evt);
    LLSD textures = LLSD::emptyMap();
    for (const LLPointer<LLViewerFetchedTexture>& entry : gTextureList)
    {
        LLViewerFetchedTexture* image = entry.get();
        LLImageGL* gl = image ? image->getGLTexture() : nullptr;
        if (!gl)
        {
            continue;
        }
        // in view above the level wanted (getPerfData's images_not_sharp)
        const S32 desired = image->getDesiredDiscardLevel();
        const S32 current = image->getDiscardLevel();
        const bool not_sharp = image->getMaxVirtualSize() > 0.f && desired >= 0 && (current < 0 || current > desired);
        if (gl->getTextureRoles() == 0 && !not_sharp)
        {
            continue;
        }
        LLSD info;
        info["roles"] = (LLSD::Integer)gl->getTextureRoles();
        info["not_sharp"] = not_sharp;
        info["desired"] = (LLSD::Integer)desired;
        info["allow_bc7"] = gl->getAllowBC7();
        info["fetching"] = image->hasFetcher();
        info["boost"] = (LLSD::Integer)image->getBoostLevel();
        info["size"] = llformat("%dx%d", image->getFullWidth(), image->getFullHeight());
        const LL::RHI::Texture* texture = gl->getRHITexture();
        info["format"] = !gl->isBC7() || !texture ? "other"
                         : texture->desc().format == LL::RHI::Format::BC5_RG ? "bc5" : "bc7";
        // what the encoder took the channels for (LL::RHI::EncodeContent: 0 colour, 1 data, 2 legacy normal)
        info["content"] = texture ? (LLSD::Integer)texture->desc().encodeContent : 0;
        info["discard"] = (LLSD::Integer)image->getDiscardLevel();
        textures[image->getID().asString()] = info;
    }
    response["textures"] = textures;
}
// </Luminous>

void LLStatsListener::getPerfData(LLSD const & evt)
{
    LLEventAPI::Response response(LLSD(), evt);

    // get_frame_recording() is a PeriodicRecording with 200 periods
    LLTrace::PeriodicRecording& recording = LLTrace::get_frame_recording();
    LLTrace::Recording& last = recording.getLastRecording();

    size_t num_periods = recording.getNumRecordedPeriods();
    F64 total_duration = recording.getDuration().value();

    LLSD stats;
    stats["total_periods_duration"] = total_duration;
    stats["num_periods"] = (LLSD::Integer)num_periods;

    LLSD frametime;

    setPeriodArray(frametime, "fps", last, recording, num_periods, LLStatViewer::FPS,
        [](LLTrace::Recording& period, const auto& stat) { return period.getPerSec(stat); });

    setPeriodArray(frametime, "frame_time_ms", last, recording, num_periods, LLStatViewer::FRAMETIME,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    setPeriodArray(frametime, "do_frame_time_us", last, recording, num_periods, LLStatViewer::DOFRAME_TIME_US,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    setPeriodArray(frametime, "frame_time_jitter_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    // Normalized jitter - scalar samples updated per frame
    // report the current (last) value since they are session/period rolling stats
    if (last.hasValue(LLStatViewer::NOTRMALIZED_FRAMETIME_JITTER_SESSION))
    {
        frametime["normalized_jitter_session"] = last.getLastValue(LLStatViewer::NOTRMALIZED_FRAMETIME_JITTER_SESSION);
    }
    if (last.hasValue(LLStatViewer::NORMALIZED_FRAMTIME_JITTER_PERIOD))
    {
        frametime["normalized_jitter_period"] = last.getLastValue(LLStatViewer::NORMALIZED_FRAMTIME_JITTER_PERIOD);
    }
    if (last.hasValue(LLStatViewer::NFTV))
    {
        frametime["normalized_frametime_variation"] = last.getLastValue(LLStatViewer::NFTV);
    }

    // Jitter event minute counters: running avg per minute and count in last completed minute
    // These are already minute-window aggregates, so sending single value, not arrays
    if (last.hasValue(LLStatViewer::FRAMETIME_JITTER_EVENTS_PER_MINUTE))
    {
        frametime["frame_time_jitter_events_per_minute"] = (F64)last.getLastValue(LLStatViewer::FRAMETIME_JITTER_EVENTS_PER_MINUTE);
    }
    if (last.hasValue(LLStatViewer::FRAMETIME_JITTER_EVENTS_LAST_MINUTE))
    {
        frametime["frame_time_jitter_events_last_minute"] = (F64)last.getLastValue(LLStatViewer::FRAMETIME_JITTER_EVENTS_LAST_MINUTE);
    }

    // Jitter percentiles / cumulative
    setPeriodArray(frametime, "jitter_cumulative_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER_CUMULATIVE,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(frametime, "jitter_99th_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER_99TH,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(frametime, "jitter_95th_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER_95TH,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(frametime, "jitter_stddev_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER_STDDEV,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    // Frame time percentiles
    setPeriodArray(frametime, "frametime_99th_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_99TH,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(frametime, "frametime_95th_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_95TH,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(frametime, "frametime_stddev_ms", last, recording, num_periods, LLStatViewer::FRAMETIME_STDDEV,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    // Frametime jitter event count
    setPeriodArray(frametime, "frametime_jitter_events", last, recording, num_periods, LLStatViewer::FRAMETIME_JITTER_EVENTS,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    stats["frametime"] = frametime;

    LLSD other;

    // Packet loss
    setPeriodArray(other, "packet_loss_percent", last, recording, num_periods, LLStatViewer::PACKETS_LOST_PERCENT,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    // Sim ping
    setPeriodArray(other, "sim_ping_ms", last, recording, num_periods, LLStatViewer::SIM_PING,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    // Triangle rendering
    setPeriodArray(other, "ktris_per_frame", last, recording, num_periods, LLStatViewer::TRIANGLES_DRAWN,
        [](LLTrace::Recording& period, const auto& stat) { return period.getSum(stat); });
    setPeriodArray(other, "ktris_per_sec", last, recording, num_periods, LLStatViewer::TRIANGLES_DRAWN,
        [](LLTrace::Recording& period, const auto& stat) { return period.getPerSec(stat); });

    // Object counts
    setPeriodArray(other, "num_objects", last, recording, num_periods, LLStatViewer::NUM_OBJECTS,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });
    setPeriodArray(other, "num_active_objects", last, recording, num_periods, LLStatViewer::NUM_ACTIVE_OBJECTS,
        [](LLTrace::Recording& period, const auto& stat) { return period.getMean(stat); });

    stats["other"] = other;

    // texture memory usage
    LLSD memory;
    memory["texture_bytes_alloc_mb"] = (F64)LLImageGL::getTextureBytesAllocated() / 1024.0 / 512.0;
    // <Luminous> The texture measurement: the bytes as counted, the device's own allocation (Metal), the discard
    // bias, the fetched textures (in view: a size asked for this frame; not sharp: in view above the level wanted),
    // the queues, the decoder's totals and the textures stored compressed
    memory["texture_bytes"] = (F64)LLImageGL::getTextureBytesAllocated();
#if LL_RHI_METAL
    if (LL::RHI::Device* device = LL::RHI::viewerDevice())
    {
        memory["device_allocated_bytes"] = (F64)LL::RHI::metalAllocatedBytes(*device);
        const LL::RHI::MetalBC7Totals bc7 = LL::RHI::metalBC7Totals(*device);
        memory["bc7_textures"] = (F64)bc7.textures;
        memory["bc7_mtexels"] = (F64)bc7.texels / 1.0e6;
        memory["bc7_bytes"] = (F64)bc7.bytes;
        memory["bc7_failed"] = (F64)bc7.failed;
        memory["bc7_staging_mb"] = (F64)bc7.stagingBytes / 1048576.0;          // encode staging textures alive now
        memory["bc7_staging_peak_mb"] = (F64)bc7.stagingPeakBytes / 1048576.0; // and the most since start
        const LL::RHI::MetalBC7CheckTotals check = LL::RHI::metalBC7CheckTotals(*device);
        memory["check_done"] = (F64)check.checked;
        memory["check_failed"] = (F64)check.failed;
        memory["check_failed_mb"] = (F64)check.failedBytes / 1048576.0;
        memory["check_failed_bc5"] = (F64)check.failedBC5;
        // BC7 with alpha not coverage (EncodeContent): legacy normal maps by angle, specular maps as plain channels
        memory["check_done_normal"] = (F64)check.checkedNormal;
        memory["check_failed_normal"] = (F64)check.failedNormal;
        memory["check_failed_normal_mb"] = (F64)check.failedNormalBytes / 1048576.0;
        memory["check_done_data"] = (F64)check.checkedData;
        memory["check_failed_data"] = (F64)check.failedData;
        memory["check_failed_data_mb"] = (F64)check.failedDataBytes / 1048576.0;
        memory["check_swaps"] = (F64)LLImageGL::sTextureCheckSwaps;
        memory["role_remakes"] = (F64)LLImageGL::sRoleRemakes; // a role added to a texture that no longer fits
        memory["role_remakes_landed"] = (F64)LLImageGL::sRoleRemakesLanded; // of those, found when a creation landed
    }
#endif
    memory["desired_discard_bias"] = LLViewerTexture::sDesiredDiscardBias;
    // <Luminous> block-compressed textures made, by why (LLImageGL::EEncodeCause), and the scale-downs
    memory["bc7_cause_first"] = (F64)LLImageGL::sEncodeCauses[LLImageGL::CAUSE_FIRST];
    memory["bc7_cause_up_after_scale_down"] = (F64)LLImageGL::sEncodeCauses[LLImageGL::CAUSE_UP_AFTER_SCALE_DOWN];
    memory["bc7_cause_up_loading"] = (F64)LLImageGL::sEncodeCauses[LLImageGL::CAUSE_UP_LOADING];
    memory["bc7_cause_same_level"] = (F64)LLImageGL::sEncodeCauses[LLImageGL::CAUSE_SAME_LEVEL];
    memory["bc7_cause_down"] = (F64)LLImageGL::sEncodeCauses[LLImageGL::CAUSE_DOWN];
    memory["made_cause_first"] = (F64)LLImageGL::sMadeCauses[LLImageGL::CAUSE_FIRST];
    memory["made_cause_up_after_scale_down"] = (F64)LLImageGL::sMadeCauses[LLImageGL::CAUSE_UP_AFTER_SCALE_DOWN];
    memory["made_cause_up_loading"] = (F64)LLImageGL::sMadeCauses[LLImageGL::CAUSE_UP_LOADING];
    memory["made_cause_same_level"] = (F64)LLImageGL::sMadeCauses[LLImageGL::CAUSE_SAME_LEVEL];
    memory["made_cause_down"] = (F64)LLImageGL::sMadeCauses[LLImageGL::CAUSE_DOWN];
    // </Luminous>
    // <Luminous> what the bias follows (LLViewerTexture::updateClass): its count of vertex buffer bytes beside
    // texture_bytes (used = 2 x (texture + vertex) MB) and the room it leaves under its target (target - used, 0 when
    // over)
    memory["vertex_bytes"] = (F64)LLVertexBuffer::getBytesAllocated();
    memory["vram_free_mb"] = LLViewerTexture::sFreeVRAMMegabytes;
    memory["texture_bc7_setting"] = LLImageGL::sTextureBC7;
    memory["normal_z_rebuild"] = LLImageGL::sNormalZRebuild; // <Luminous/> latched at startup
    {
        U64 counts[LLImageGL::BC7_REFUSAL_COUNT];
        U64 bytes[LLImageGL::BC7_REFUSAL_COUNT];
        LLImageGL::bc7Choices(counts, bytes);
        const char* const names[LLImageGL::BC7_REFUSAL_COUNT] = { "bc7", "off", "kept", "nomips", "size", "format",
                                                                  "device", "bc5", "path", "mixed" };
        for (U32 i = 0; i < LLImageGL::BC7_REFUSAL_COUNT; ++i)
        {
            memory[std::string("made_") + names[i]] = (F64)counts[i];
            memory[std::string("made_") + names[i] + "_mb"] = (F64)bytes[i] / 1048576.0;
        }
        // the material roles: made, and made block-compressed (level 0 as RGBA8)
        U64 role_made[LLImageGL::ROLE_COUNTS];
        U64 role_compressed[LLImageGL::ROLE_COUNTS];
        LLImageGL::roleChoices(role_made, role_compressed);
        const char* const roles[LLImageGL::ROLE_COUNTS] = { "pbr_normal", "legacy_normal", "specular", "orm" };
        for (U32 i = 0; i < LLImageGL::ROLE_COUNTS; ++i)
        {
            memory[std::string("role_") + roles[i] + "_made_mb"] = (F64)role_made[i] / 1048576.0;
            memory[std::string("role_") + roles[i] + "_compressed_mb"] = (F64)role_compressed[i] / 1048576.0;
        }
    }
    memory["scale_downs"] = (F64)LLImageGL::sScaleDowns;
    memory["scale_downs_refused"] = (F64)LLImageGL::sScaleDownsRefused;
    {
        S32 images = 0;
        S32 in_view = 0;
        S32 not_sharp = 0;
        S32 fetching = 0;
        S32 above_one = 0;
        S32 local_made = 0; // <Luminous> local files' textures (FTT_LOCAL_FILE) made, and those made BC7 (none wanted)
        S32 local_bc7 = 0;
        for (const LLPointer<LLViewerFetchedTexture>& entry : gTextureList)
        {
            LLViewerFetchedTexture* image = entry.get();
            if (!image)
            {
                continue;
            }
            ++images;
            if (image->getFTType() == FTT_LOCAL_FILE && image->getGLTexture() && image->getGLTexture()->hasTexture())
            {
                ++local_made;
                local_bc7 += image->getGLTexture()->isBC7() ? 1 : 0;
            }
            if (image->hasFetcher())
            {
                ++fetching;
            }
            if (image->getMaxVirtualSize() > 0.f)
            {
                ++in_view;
                const S32 desired = image->getDesiredDiscardLevel();
                const S32 current = image->getDiscardLevel();
                if (desired >= 0 && (current < 0 || current > desired))
                {
                    ++not_sharp;
                }
                if (current > 1)
                {
                    ++above_one;
                }
            }
        }
        memory["images"] = images;
        memory["images_in_view"] = in_view;
        memory["images_not_sharp"] = not_sharp;
        memory["images_fetching"] = fetching;
        memory["images_in_view_discard_over_1"] = above_one;
        memory["bc7_local_made"] = local_made;
        memory["bc7_local_as_bc7"] = local_bc7;
    }
    // <Luminous> water's two normal maps: made, kept out of BC7 (setAllowBC7 false), made BC7 (none wanted)
    if (LLDrawPoolWater* water = (LLDrawPoolWater*)gPipeline.getPool(LLDrawPool::POOL_WATER))
    {
        S32 made = 0;
        S32 kept = 0;
        S32 bc7 = 0;
        for (U32 i = 0; i < 2; ++i)
        {
            LLViewerTexture* normal = water->getNormalMap(i);
            if (normal && normal->getGLTexture())
            {
                made += normal->getGLTexture()->hasTexture() ? 1 : 0;
                kept += normal->getGLTexture()->getAllowBC7() ? 0 : 1;
                bc7 += normal->getGLTexture()->isBC7() ? 1 : 0;
            }
        }
        memory["bc7_water_normals_made"] = made;
        memory["bc7_water_normals_kept"] = kept;
        memory["bc7_water_normals_as_bc7"] = bc7;
    }
    if (LLTextureFetch* fetch = LLAppViewer::getTextureFetch())
    {
        memory["fetch_requests"] = fetch->getNumRequests();
        memory["fetch_pending"] = (LLSD::Integer)fetch->getPending();
    }
    if (LLImageDecodeThread* decode = LLAppViewer::getImageDecodeThread())
    {
        memory["decode_pending"] = (LLSD::Integer)decode->getPending();
    }
    const LLImageJ2C::DecodeTotals decoded = LLImageJ2C::getDecodeTotals();
    memory["j2c_decodes"] = (F64)decoded.count;
    memory["j2c_decode_cpu_ms"] = (F64)decoded.cpuUs / 1000.0;
    memory["j2c_decode_mpixels"] = (F64)decoded.pixels / 1.0e6;
    // </Luminous>
    stats["memory"] = memory;

    LLSD inventory;
    // library skeleton cache load duration
    inventory["skeleton_load_time_library_seconds"] = gInventory.getLibrarySkeletonLoadTime();
    // agent skeleton cache load duration
    inventory["skeleton_load_time_agent_seconds"] = gInventory.getAgentSkeletonLoadTime();
    // initial recursive inventory/library background fetch duration
    inventory["initial_fetch_time_seconds"] = LLInventoryModelBackgroundFetch::instance().getInitialFetchDuration();
    inventory["fetch_completed"] = LLInventoryModelBackgroundFetch::instance().isEverythingFetched();
    stats["inventory"] = inventory;

    response["stats"] = stats;
}
