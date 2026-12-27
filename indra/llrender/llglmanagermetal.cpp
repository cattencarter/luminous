/**
 * @file llglmanagermetal.cpp
 * @brief LLGLManager's values from the Metal device.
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

#include "linden_common.h"

#include "llgl.h"

#include "llrhi.h"
#include "llstring.h"
#include "llsys.h"

#include <sys/sysctl.h>

namespace
{
// The feature level the viewer's shaders and render code are written for: GL 4.1 with GLSL 4.10. The checks on
// mGLVersion (> 3.99 reflection probes, > 4.05 HDR) and the #version line LLShaderMgr writes from the GLSL version
// follow it, so the shader text, and with it the Metal translator's cache keys, is the same on every Mac.
// mGLVersion is the same float LLGLManager::initGL computes for GL 4.1.
constexpr S32 FEATURE_LEVEL_MAJOR      = 4;
constexpr S32 FEATURE_LEVEL_MINOR      = 1;
constexpr F32 FEATURE_LEVEL_VERSION    = FEATURE_LEVEL_MAJOR + FEATURE_LEVEL_MINOR * .1f;
constexpr S32 FEATURE_LEVEL_GLSL_MAJOR = 4;
constexpr S32 FEATURE_LEVEL_GLSL_MINOR = 10;
static_assert(FEATURE_LEVEL_VERSION == 4.1f, "the feature level's mGLVersion is GL 4.1's");

// The batch sizes the viewer's geometry code groups draws by (LLVOVolume, LLVOGrass): the GL 4.1 feature level's
// GL_MAX_ELEMENTS_VERTICES and GL_MAX_ELEMENTS_INDICES on Apple GPUs. Metal has no such limit.
constexpr S32 BATCH_VERTEX_RANGE = 1048575;
constexpr S32 BATCH_INDEX_RANGE  = 150000;

// The multisampling limits the stats packet reports beside maxSamples: integer textures single sampled, and one
// 32-bit sample mask word.
constexpr S32 INTEGER_SAMPLES   = 1;
constexpr S32 SAMPLE_MASK_WORDS = 1;

// The text in the fields where Linden's code names the OpenGL version and the GPU driver: the stats packet's
// opengl_version and gpu_version (and the same keys in LLGLManager::asLLSD's gl), the viewer info's OPENGL_VERSION
// (getGLString(GL_VERSION)) and the GL_VERSION lines. opengl_version is the name of the API that draws; the driver's
// text and version are macOS's. The wording is here only.
void set_driver_text(LLGLManager& gl)
{
    const LLOSInfo& os = LLOSInfo::instance();
    std::string     build;
    char            text[64] = {};
    size_t          size     = sizeof(text) - 1;
    if (sysctlbyname("kern.osversion", text, &size, nullptr, 0) == 0)
    {
        build = text;
    }
    gl.mGLVersionString            = "Metal";
    gl.mRawVersion                 = gl.mGLVersionString;
    gl.mDriverVersionVendorString  = "Metal 4, macOS " + os.getOSVersionString() + (build.empty() ? "" : " (" + build + ")");
    gl.mDriverVersionMajor         = os.mMajorVer;
    gl.mDriverVersionMinor         = os.mMinorVer;
    gl.mDriverVersionRelease       = os.mBuild;
}
} // namespace

// The fields LLGLManager::initGL and initExtensions set on GL, from the Metal device's capabilities, the feature level
// above and set_driver_text; then initGL's own effect outside LLGLManager (LLGLState's map), the render context
// (mInited), and one line with every value. mIsDisabled, mHasRequirements, mDownScaleMethod, mVRAMDetected and
// mIsMobileGF are set elsewhere or never on macOS, and keep their values.
void LLGLManager::initFromDevice(const LL::RHI::Capabilities& caps)
{
    // The vendor and the device's name as Metal gives them: getRawGLString, which the feature table's GPU string and
    // LastGPUString are, and the info map's GRAPHICS_CARD_VENDOR and GRAPHICS_CARD; upper-cased as initGL has them.
    mRawVendor   = caps.vendor;
    mRawRenderer = caps.renderer;
    mGLVendor    = caps.vendor;
    LLStringUtil::toUpper(mGLVendor);
    mGLRenderer = caps.renderer;
    LLStringUtil::toUpper(mGLRenderer);
    mIsApple       = caps.isApple;
    mIsAMD         = false;
    mIsNVIDIA      = false;
    mIsIntel       = false;
    mGLVendorShort = mIsApple ? "APPLE" : "MISC";

    mGLVersion        = FEATURE_LEVEL_VERSION;
    mGLSLVersionMajor = FEATURE_LEVEL_GLSL_MAJOR;
    mGLSLVersionMinor = FEATURE_LEVEL_GLSL_MINOR;
    set_driver_text(*this);

    // Limits with the same meaning on the device; mNumTextureImageUnits is the samplers a stage binds (16 on every
    // Metal device).
    mVRAM                   = U32(caps.vramMB);
    mNumTextureImageUnits   = S32(caps.maxSamplersPerStage);
    mMaxSamples             = S32(caps.maxSamples);
    mMaxColorTextureSamples = S32(caps.maxSamples);
    mMaxDepthTextureSamples = S32(caps.maxSamples);
    mMaxIntegerSamples      = INTEGER_SAMPLES;
    mMaxSampleMaskWords     = SAMPLE_MASK_WORDS;
    mMaxVaryingVectors      = S32(caps.maxVaryingVectors);
    mMaxUniformBlockSize    = S32(caps.maxUniformBlockSize);
    mMaxAnisotropy          = caps.maxAnisotropy;
    mAliasedLineRange.set(caps.lineWidthRange[0], caps.lineWidthRange[1]);
    mGLMaxTextureSize = S32(caps.maxTextureSize);
    mGLMaxVertexRange = BATCH_VERTEX_RANGE;
    mGLMaxIndexRange  = BATCH_INDEX_RANGE;

    // What the Metal renderer does for the code that reads each flag: cube map arrays (the reflection probes' shaders)
    // and anisotropic filtering; no GL debug output, no transform feedback, no vendor memory queries, no GL extensions.
    mHasCubeMapArray      = caps.cubeMapArrays;
    mHasAnisotropic       = caps.anisotropicFiltering;
    mHasTransformFeedback = false;
    mHasDebugOutput       = false;
    mHasAMDAssociations   = false;
    mHasNVXGpuMemoryInfo  = false;
    mHasATIMemInfo        = false;
    mGLExtensions.clear();

    initGLStates();
    mInited = true;

    LL_INFOS("RenderInit") << "Device values: mRawVendor \"" << mRawVendor << "\", mRawRenderer \"" << mRawRenderer
                           << "\", mRawVersion \"" << mRawVersion << "\", mGLVendor \"" << mGLVendor << "\", mGLVendorShort \""
                           << mGLVendorShort << "\", mGLRenderer \"" << mGLRenderer << "\", mIsApple " << mIsApple
                           << ", mIsAMD " << mIsAMD << ", mIsNVIDIA " << mIsNVIDIA << ", mIsIntel " << mIsIntel
                           << ", mGLVersion " << llformat("%.9g", mGLVersion) << ", mGLSLVersionMajor " << mGLSLVersionMajor
                           << ", mGLSLVersionMinor " << mGLSLVersionMinor << ", mGLVersionString \"" << mGLVersionString
                           << "\", mDriverVersionVendorString \"" << mDriverVersionVendorString << "\", mDriverVersionMajor "
                           << mDriverVersionMajor << ", mDriverVersionMinor " << mDriverVersionMinor
                           << ", mDriverVersionRelease " << mDriverVersionRelease << ", mVRAM " << mVRAM
                           << ", mNumTextureImageUnits " << mNumTextureImageUnits << ", mMaxSamples " << mMaxSamples
                           << ", mMaxColorTextureSamples " << mMaxColorTextureSamples << ", mMaxDepthTextureSamples "
                           << mMaxDepthTextureSamples << ", mMaxIntegerSamples " << mMaxIntegerSamples
                           << ", mMaxSampleMaskWords " << mMaxSampleMaskWords << ", mMaxVaryingVectors " << mMaxVaryingVectors
                           << ", mMaxUniformBlockSize " << mMaxUniformBlockSize << ", mMaxAnisotropy "
                           << llformat("%.9g", mMaxAnisotropy) << ", mAliasedLineRange "
                           << llformat("%.9g %.9g", mAliasedLineRange.mV[VX], mAliasedLineRange.mV[VY])
                           << ", mGLMaxTextureSize " << mGLMaxTextureSize << ", mGLMaxVertexRange " << mGLMaxVertexRange
                           << ", mGLMaxIndexRange " << mGLMaxIndexRange << ", mHasCubeMapArray " << mHasCubeMapArray
                           << ", mHasAnisotropic " << mHasAnisotropic << ", mHasTransformFeedback " << mHasTransformFeedback
                           << ", mHasDebugOutput " << mHasDebugOutput << ", mHasAMDAssociations " << mHasAMDAssociations
                           << ", mHasNVXGpuMemoryInfo " << mHasNVXGpuMemoryInfo << ", mHasATIMemInfo " << mHasATIMemInfo
                           << ", mGLExtensions " << mGLExtensions.size() << LL_ENDL;
}
