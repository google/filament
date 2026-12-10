/*
 * Copyright (C) 2020 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "ShadowMapManager.h"

#include "AtlasAllocator.h"
#include "Culler.h"
#include "RenderPass.h"
#include "ShadowMap.h"

#include "components/RenderableManager.h"

#include "details/Camera.h"
#include "details/DebugRegistry.h"
#include "details/MaterialInstance.h"
#include "details/Texture.h"
#include "details/View.h"

#include "ds/DescriptorSet.h"

#include "fg/FrameGraph.h"
#include "fg/FrameGraphId.h"
#include "fg/FrameGraphRenderPass.h"
#include "fg/FrameGraphTexture.h"

#include <private/filament/EngineEnums.h>

#include <filament/Frustum.h>
#include <filament/LightManager.h>
#include <filament/Options.h>

#include <backend/DriverApiForward.h>
#include <backend/DriverEnums.h>
#include <backend/PipelineState.h>

#include <utils/algorithm.h>
#include <utils/BitmaskEnum.h>
#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Range.h>
#include <utils/Slice.h>

#include <math/half.h>
#include <math/mat4.h>
#include <math/scalar.h>
#include <math/vec2.h>
#include <math/vec4.h>

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <utility>

#include <stddef.h>
#include <stdint.h>

// PCSS needs high mip levels to achieve very soft shadows
#define PCSS_MIP_LEVELS 8

static float computeDynamicMaxSearchRadius(float const maxMipLevel, float const wsTexelSizeAtOneMeter) noexcept {
    // Calculate the maximum texel radius before clamping kicks in
    // Since the shader does: searchLod = log2(radiusInTexels)
    // The maximum radius in texels we can support is 2^MAX_MIP_LEVEL
    float const maxRadiusInTexels = std::exp2(maxMipLevel);
    // Convert that max texel limit back into physical world meters
    float const maxPhysicalRadius = wsTexelSizeAtOneMeter * maxRadiusInTexels;
    return maxPhysicalRadius;
}

namespace filament {

using namespace backend;
using namespace math;
using namespace utils;

ShadowMapManager::ShadowMapManager(FEngine& engine)
    : mIsDepthClampSupported(engine.getDriverApi().isDepthClampSupported()),
      mDisableBlitIntoTextureArray(engine.getDriverApi().isWorkaroundNeeded(Workaround::DISABLE_BLIT_INTO_TEXTURE_ARRAY)) {
    FDebugRegistry& debugRegistry = engine.getDebugRegistry();
    debugRegistry.registerProperty("d.shadowmap.visualize_cascades",
            &engine.debug.shadowmap.visualize_cascades);
    debugRegistry.registerProperty("d.shadowmap.disable_light_frustum_align",
            &engine.debug.shadowmap.disable_light_frustum_align);
    debugRegistry.registerProperty("d.shadowmap.depth_clamp",
            &engine.debug.shadowmap.depth_clamp);

    mFeatureShadowAllocator = engine.features.engine.shadows.use_shadow_atlas;
}

ShadowMapManager::~ShadowMapManager() {
    // destroy the ShadowMap array in-place
    if (UTILS_UNLIKELY(mInitialized)) {
        UTILS_NOUNROLL
        for (auto& entry: mShadowMapCache) {
            std::destroy_at(std::launder(reinterpret_cast<ShadowMap*>(&entry)));
        }
    }
}

void ShadowMapManager::createIfNeeded(FEngine& engine,
        std::unique_ptr<ShadowMapManager>& inOutShadowMapManager) {
    if (UTILS_UNLIKELY(!inOutShadowMapManager)) {
        inOutShadowMapManager.reset(new ShadowMapManager(engine));
    }
}

void ShadowMapManager::terminate(FEngine& engine,
        std::unique_ptr<ShadowMapManager> const& shadowMapManager) {
    if (shadowMapManager) {
        shadowMapManager->terminate(engine);
    }
}

size_t ShadowMapManager::getMaxShadowMapCount() const noexcept {
    return mFeatureShadowAllocator ? CONFIG_MAX_SHADOWMAPS : CONFIG_MAX_SHADOW_LAYERS;
}

void ShadowMapManager::terminate(FEngine& engine) {
    if (UTILS_UNLIKELY(mInitialized)) {
        DriverApi& driver = engine.getDriverApi();
        driver.destroyBufferObject(mShadowUbh);
        UTILS_NOUNROLL
        for (auto& entry: mShadowMapCache) {
            std::launder(reinterpret_cast<ShadowMap*>(&entry))->terminate(engine);
        }
    }
}

bool ShadowMapManager::isDepthClampEnabled(FEngine const& engine,
        FView const& view, ShadowMap const& shadowMap,
        bool const isDepthClampSupported) noexcept {
    return (shadowMap.getShadowLightType() == ShadowLightType::DIRECTIONAL) &&
            !view.hasVSM() &&
            !view.hasPCSS() &&
            isDepthClampSupported &&
            engine.debug.shadowmap.depth_clamp;
}

void ShadowMapManager::updateShadowUbo(FEngine const& engine, FView const& view,
        ShadowMap& shadowMap, ShadowMap::ShaderParameters const& shaderParameters) const noexcept {
    VsmShadowOptions const& vsmShadowOptions = view.getVsmShadowOptions();
    FLightManager::ShadowOptions const& options = shadowMap.getShadowOptions();

    auto const& lcm = engine.getLightManager();
    auto const li = lcm.getInstance(shadowMap.getLightEntity());

    float const effectiveBulbRadius = lcm.getEffectiveBulbRadius(li);
    float const wsTexelSizeAtOneMeter = std::max(
            shaderParameters.texelSizeAtOneMeterWs.x,
            shaderParameters.texelSizeAtOneMeterWs.y);
    float const normalBias = options.normalBias * wsTexelSizeAtOneMeter;
    float const bulbRadius = (mSoftShadowOptions.penumbraScale * options.penumbraScale) * effectiveBulbRadius;

    const float cw = computeDynamicVsmExponent(
            !vsmShadowOptions.highPrecision,
            view.hasPCSS(),
            view.hasPCSS() ? (PCSS_MIP_LEVELS - 1) : (mTextureAtlasRequirements.levels - 1),
            options.vsm.blurWidth);

    shadowMap.setWrapExponent(cw);

    auto packHalf2x16 = [](half2 v) -> uint32_t {
        short2 s;
        memcpy(&s[0], &v[0], sizeof(s));
        return s.y << 16 | s.x;
    };

    // The camera's near / far are distance from the camera to the near / far plane (not coordinates on the z axis)
    const float n = float(shadowMap.getCamera().getNear());
    const float f = float(shadowMap.getCamera().getCullingFar());

    // no limits by default
    float maxSearchRadius = std::numeric_limits<half>::max();
    if (shadowMap.getShadowLightType() == ShadowLightType::DIRECTIONAL) {
        // The maximum search radius the shader will ever need for a directional light is given by
        // bulbRadius * (f - n)
        // But we're limited by the number of mip levels we have relative to the shadowmap resolution.
        // We must always use the first cascade parameters for this calculation.
        float2 const wsTexelSizeAtOneMeter0 = getCascadeShaderParameters(0).texelSizeAtOneMeterWs;
        maxSearchRadius = computeDynamicMaxSearchRadius(PCSS_MIP_LEVELS - 1,
                std::max(wsTexelSizeAtOneMeter0.x, wsTexelSizeAtOneMeter0.y));
    }

    // further limit the search radius to a user-defined value
    const float resolvedMaxSearchRadius = options.maxSearchRadius > 0 ?
            options.maxSearchRadius : mSoftShadowOptions.maxSearchRadius;
    maxSearchRadius = std::min(maxSearchRadius, resolvedMaxSearchRadius);

    const uint32_t layer = shadowMap.getLayer();
    const uint32_t evsm4 = (view.hasPCSS() || options.vsm.elvsm) ? 1 : 0;

    // this is not needed in the shader for directional lights, and for spot-lights, both .x and .y
    // should be equal
    const float wsOneOverTexelSizeAtOneMeter = 1.0f / shaderParameters.texelSizeAtOneMeterWs.x;

    const size_t shadowIndex = shadowMap.getShadowIndex();
    auto& s = mShadowUb.edit();
    s.shadows[shadowIndex].lightFromWorldMatrix = shaderParameters.lightSpace;
    s.shadows[shadowIndex].lightFromWorldZ = shaderParameters.lightFromWorldZ;
    s.shadows[shadowIndex].scissorNormalized = shaderParameters.scissorNormalized;
    s.shadows[shadowIndex].wsOneOverTexelSizeAtOneMeter = wsOneOverTexelSizeAtOneMeter;
    s.shadows[shadowIndex].maxMipLevel_maxSearchRadius = packHalf2x16({PCSS_MIP_LEVELS - 1, maxSearchRadius});
    s.shadows[shadowIndex].bulbRadius_vsmExponent = packHalf2x16({ bulbRadius, cw });
    s.shadows[shadowIndex].evsm4_layer = (evsm4 << 8) | layer;

    switch (shadowMap.getShadowLightType()) {
        case ShadowLightType::DIRECTIONAL:
            s.shadows[shadowIndex].projectionParam = f - n;
            break;
        case ShadowLightType::SPOT:
            UTILS_FALLTHROUGH;
        case ShadowLightType::POINT:
            s.shadows[shadowIndex].projectionParam = n / (f - n);
            break;
    }

    if (view.hasVSM() || view.hasPCSS()) {
        const float resolvedMaxPenumbraRatio = options.maxPenumbraRatio > 0 ?
                options.maxPenumbraRatio : mSoftShadowOptions.maxPenumbraRatio;
        const float penumbraRatioScale =
                options.penumbraRatioScale * mSoftShadowOptions.penumbraRatioScale;
        s.shadows[shadowIndex].normalBias = 0.0f;
        s.shadows[shadowIndex].maxPenumbraRatio_penumbraRatioScale = packHalf2x16(
                { resolvedMaxPenumbraRatio, penumbraRatioScale });
    } else {
        s.shadows[shadowIndex].normalBias = normalBias;
    }
}

ShadowMapManager::ShadowTechnique ShadowMapManager::update(
        DriverApi& driver,
        Builder const& builder,
        FEngine& engine, FView& view,
        CameraInfo const& cameraInfo,
        FScene::RenderableSoa& renderableData, FScene::LightSoa const& lightData) noexcept {

    if (!builder.mDirectionalShadowMapCount && !builder.mSpotShadowMapCount) {
        // no shadows were recorder
        return ShadowTechnique::NONE;
    }

    // initialize the shadowmap array the first time
    if (UTILS_UNLIKELY(!mInitialized)) {
        mInitialized = true;
        // initialize our ShadowMap array in-place
        mShadowUbh = driver.createBufferObject(mShadowUb.getSize(),
                BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC);
        UTILS_NOUNROLL
        for (auto& entry: mShadowMapCache) {
            new(&entry) ShadowMap(engine);
        }
    }

    mDirectionalShadowMapCount = builder.mDirectionalShadowMapCount;
    mSpotShadowMapCount = builder.mSpotShadowMapCount;

    for (auto const& entry : builder.mShadowMaps) {
        auto& shadowMap = getShadowMap(entry.shadowIndex);
        shadowMap.initialize(
                entry.lightSoAIndex,
                entry.shadowType,
                entry.shadowIndex,
                entry.face,
                entry.lightEntity,
                entry.options);
    }

    ShadowTechnique shadowTechnique = {};

    calculateTextureRequirements(engine, view, lightData);

    // Compute scene-dependent values shared across all shadow maps
    ShadowMap::SceneInfo const info{ view.getRenderableData(), view.getVisibleLayers() };

    shadowTechnique |= updateCascadeShadowMaps(
            engine, view, cameraInfo, renderableData, lightData, info);

    shadowTechnique |= updateSpotShadowMaps(
            engine, lightData);

    mSceneInfo = info;

    return shadowTechnique;
}

ShadowMapManager::Builder& ShadowMapManager::Builder::directionalShadowMap(Entity const lightEntity,
        size_t const lightSoAIndex, LightManager::ShadowOptions const* options) noexcept {
    assert_invariant(options->shadowCascades <= CONFIG_MAX_SHADOW_CASCADES);
    // this updates getCascadedShadowMap()
    mDirectionalShadowMapCount = options->shadowCascades;
    for (size_t c = 0; c < options->shadowCascades; c++) {
        mShadowMaps.push_back({
                uint16_t(lightSoAIndex),
                uint8_t(c),
                ShadowLightType::DIRECTIONAL,
                0,
                lightEntity,
                options });
    }
    return *this;
}

ShadowMapManager::Builder& ShadowMapManager::Builder::shadowMap(Entity const lightEntity,
        size_t const lightIndex, bool const spotlight, LightManager::ShadowOptions const* options) noexcept {
    if (spotlight) {
        size_t const c = mSpotShadowMapCount++;
        size_t const i = c + CONFIG_MAX_SHADOW_CASCADES;
        assert_invariant(i < CONFIG_MAX_SHADOWMAPS);
        mShadowMaps.push_back({
                uint16_t(lightIndex),
                uint8_t(i),
                ShadowLightType::SPOT,
                0,
                lightEntity,
                options
        });
    } else {
        // point-light, generate 6 independent shadowmaps
        for (size_t face = 0; face < 6; face++) {
            size_t const c = mSpotShadowMapCount++;
            size_t const i = c + CONFIG_MAX_SHADOW_CASCADES;
            assert_invariant(i < CONFIG_MAX_SHADOWMAPS);
            mShadowMaps.push_back({
                    uint16_t(lightIndex),
                    uint8_t(i),
                    ShadowLightType::POINT,
                    uint8_t(face),
                    lightEntity,
                    options });
        }
    }
    return *this;
}

FrameGraphId<FrameGraphTexture> ShadowMapManager::render(FEngine& engine, FrameGraph& fg,
        RenderPassBuilder const& passBuilder,
        FView& view, CameraInfo const& mainCameraInfo,
        float4 const& userTime) noexcept {

    assert_invariant(view.getScene());

    // make a copy here, because it's a very small structure
    VsmShadowOptions const& vsmShadowOptions = view.getVsmShadowOptions();
    TextureAtlasRequirements const textureRequirements = mTextureAtlasRequirements;
    assert_invariant(textureRequirements.layers <= CONFIG_MAX_SHADOW_LAYERS);

    // -------------------------------------------------------------------------------------------
    // Prepare Shadow Pass
    // -------------------------------------------------------------------------------------------

    struct PrepareShadowPassData {
        struct ShadowPass {  // 112 bytes
            mutable RenderPass::Executor executor;
            ShadowMap* shadowMap;
            Range<uint32_t> range;
            FScene::VisibleMaskType visibilityMask;
        };
        // the actual shadow map atlas (currently a 2D texture array)
        FrameGraphId<FrameGraphTexture> shadows;
        // a RenderPass per shadow map
        FixedCapacityVector<ShadowPass> passList;
    };

    auto const& prepareShadowPass = fg.addPass<PrepareShadowPassData>("Prepare Shadow Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                data.passList.reserve(getMaxShadowMapCount());
                data.shadows = builder.createTexture("Shadowmap", {
                        .width = textureRequirements.size, .height = textureRequirements.size,
                        .depth = textureRequirements.layers,
                        .levels = textureRequirements.levels,
                        .type = SamplerType::SAMPLER_2D_ARRAY,
                        .format = textureRequirements.format
                });

                // these loops create a list of the shadow maps that might need to be rendered
                auto& passList = data.passList;

                // Directional, cascaded shadow maps
                // if the view has shadowing enabled, renderables could receive shadows, so we must
                // generate the shadow maps
                if (view.needsDirectionalShadowMaps()) {
                    auto const directionalShadowCastersRange = view.getVisibleDirectionalShadowCasters();
                    for (auto& shadowMap : getCascadedShadowMap()) {
                        // For the directional light, we already know if it has visible shadows.
                        // if hasVisibleShadows() is false, we're guaranteed the shader won't
                        // sample this shadow map (see PerViewUib::cascades and
                        // ShadowMapManager::updateCascadeShadowMaps)
                        if (shadowMap.hasVisibleShadows()) {
                            passList.push_back({
                                    {}, &shadowMap, directionalShadowCastersRange,
                                    VISIBLE_DIR_SHADOW_RENDERABLE });
                        }
                    }
                }

                // Point lights and Spotlight shadow maps
                // if the view has shadowing enabled, renderables could receive shadows, so we must
                // generate the shadow maps
                if (view.needsPointShadowMaps()) {
                    auto const spotShadowCastersRange = view.getVisibleSpotShadowCasters();
                    for (auto& shadowMap : getSpotShadowMaps()) {
                        assert_invariant(!shadowMap.isDirectionalShadow());

                        switch (shadowMap.getShadowLightType()) {
                            case ShadowLightType::DIRECTIONAL:
                                // we should never be here
                                break;
                            case ShadowLightType::SPOT:
                                prepareSpotShadowMap(shadowMap, engine, view, mainCameraInfo,
                                        view.getLightData(), mSceneInfo);
                                break;
                            case ShadowLightType::POINT:
                                preparePointShadowMap(shadowMap, engine, view, mainCameraInfo,
                                        view.getLightData(), mSceneInfo);
                                break;
                        }

                        // For spot/point lights, shadowMap.hasVisibleShadows() doesn't guarantee
                        // the shader won't access the shadow map, so we must generate it.
                        passList.push_back({
                                {}, &shadowMap, spotShadowCastersRange,
                                VISIBLE_DYN_SHADOW_RENDERABLE });
                    }
                }

                assert_invariant(mFeatureShadowAllocator ||
                    passList.size() <= textureRequirements.layers);

                if (mFeatureShadowAllocator) {
                    // sort shadow passes by layer so that we can update all the shadow maps of
                    // a layer in one render pass.
                    utils::smallArraySort(passList.begin(), passList.end(), [](
                            PrepareShadowPassData::ShadowPass const& lhs,
                            PrepareShadowPassData::ShadowPass const& rhs) noexcept {
                        return lhs.shadowMap->getLayer() < rhs.shadowMap->getLayer();
                    });
                }

                // This pass must be declared as having a side effect because it never gets a
                // "read" from one of its resource (only writes), so the FrameGraph culls it.
                builder.sideEffect();
            },
            // FIXME: 'this' (for mShadowUb) and 'renderableData' are non-const, preventing
            // multithreading in the future.
            [=, this,
                    isDepthClampSupported = mIsDepthClampSupported,
                    passBuilder = passBuilder,
                    &renderableData = view.getRenderableData(),
                    &engine = static_cast<FEngine const &>(engine),
                    &view = static_cast<FView const&>(view)]
                    (FrameGraphResources const&, auto const& data, DriverApi& driver) mutable {

                // Note: we could almost parallel_for the loop below, the problem currently is
                // that culling below updates the visibility state of renderables in renderableData.
                // This state is needed only until passBuilder.build() returns.
                // Conceptually, we could store this out-of-band.

                // Generate a RenderPass for each shadow map
                for (auto const& entry : data.passList) {
                    ShadowMap const& shadowMap = *entry.shadowMap;

                    // Note: this loop can generate a lot of commands that come out of the
                    //       "per frame command arena". The allocation persists until the
                    //       end of the frame.
                    //       One way to possibly mitigate this, would be to always use the
                    //       same command buffer for all shadow map, but then we'd generate
                    //       a lot of unneeded draw calls.
                    //       To do this efficiently, we'd need a way to cull draw calls already
                    //       recorded in the command buffer, per shadow map. Maybe this could
                    //       be done with indirect draw calls.

                    // Note: the output of culling below is stored in view.getRenderableData()

                    switch (shadowMap.getShadowLightType()) {
                        case ShadowLightType::DIRECTIONAL:
                            // we should never be here
                            break;
                        case ShadowLightType::SPOT:
                            if (shadowMap.hasVisibleShadows()) {
                                ShadowMapManager::cullSpotShadowMap(shadowMap, engine, view,
                                        renderableData, entry.range,
                                        view.getLightData());
                            }
                            break;
                        case ShadowLightType::POINT:
                            if (shadowMap.hasVisibleShadows()) {
                                ShadowMapManager::cullPointShadowMap(shadowMap, view,
                                        renderableData, entry.range,
                                        view.getLightData());
                            }
                            break;
                    }

                    // cameraInfo only valid after calling update
                    const CameraInfo cameraInfo{ shadowMap.getCamera(), mainCameraInfo };

                    auto transaction = ShadowMap::open(driver);
                    ShadowMap::prepareCamera(transaction, engine, cameraInfo);
                    ShadowMap::prepareViewport(transaction,
                            { 0, 0, textureRequirements.size, textureRequirements.size },
                            shadowMap.getViewport());
                    ShadowMap::prepareTime(transaction, engine, userTime);
                    ShadowMap::prepareMaterialGlobals(transaction, view.getMaterialGlobals());
                    ShadowMap::prepareShadowMapping(transaction, shadowMap.getWrapExponent(),
                            getMaxMomentEVSM(vsmShadowOptions));
                    shadowMap.commit(transaction, engine, driver);


                    // generate and sort the commands for rendering the shadow map

                    RenderPass::RenderFlags renderPassFlags{};

                    if (isDepthClampEnabled(engine, view, shadowMap, isDepthClampSupported)) {
                        renderPassFlags |= RenderPass::HAS_DEPTH_CLAMP;
                    }

                    RenderPass pass = passBuilder
                            .renderFlags(RenderPass::HAS_DEPTH_CLAMP, renderPassFlags)
                            .camera(cameraInfo.getPosition(), cameraInfo.getForwardVector())
                            .visibilityMask(entry.visibilityMask)
                            .geometry(view.getRenderableData(), entry.range)
                            .commandTypeFlags(RenderPass::CommandTypeFlags::SHADOW)
                            .build(engine, driver);

                    pass.finalize(engine, driver);

                    entry.executor = pass.getExecutor();

                    if (!view.hasVSM() && !view.hasPCSS()) {
                        auto const& options = shadowMap.getShadowOptions();
                        PolygonOffset const polygonOffset = { // handle reversed Z
                                .slope    = -options.polygonOffsetSlope,
                                .constant = -options.polygonOffsetConstant
                        };
                        entry.executor.overridePolygonOffset(&polygonOffset);
                    }
                }

                // Finally update our UBO in one batch
                if (mShadowUb.isDirty()) {
                    mShadowUb.clean();
                    driver.updateBufferObject(mShadowUbh,
                            mShadowUb.toBufferDescriptor(driver), 0);
                }
            });

    // -------------------------------------------------------------------------------------------
    // Shadow Passes
    // -------------------------------------------------------------------------------------------

    fg.getBlackboard()["shadowmap"] = prepareShadowPass->shadows;

    struct ShadowPassData {
        FrameGraphId<FrameGraphTexture> output;
        uint32_t rt{};
    };

    auto const& passList = prepareShadowPass.getData().passList;
    auto first = passList.begin();
    while (first != passList.end()) {
        auto const& entry = *first;

        uint8_t const layer = entry.shadowMap->getLayer();
        auto const msaaSamples = textureRequirements.msaaSamples;

        auto last = first;
        // loop over each shadow pass to find its layer range
        while (last != passList.end() && last->shadowMap->getLayer() == layer) {
            ++last;
        }

        assert_invariant(mFeatureShadowAllocator || std::distance(first, last) == 1);

        // And render all shadow pass of a given layer as a single render pass
        auto const& shadowPass = fg.addPass<ShadowPassData>("Shadow Pass",
                [&](FrameGraph::Builder& builder, auto& data) {

                    FrameGraphRenderPass::Descriptor renderTargetDesc{};

                    data.output = builder.createSubresource(prepareShadowPass->shadows,
                            "Shadowmap Layer", { .layer = layer });

                    if (UTILS_UNLIKELY(view.hasVSM() || view.hasPCSS())) {
                        // Each shadow pass has its own sample count, but textures are created with
                        // a default count of 1 because we're using "magic resolve" (sample count is
                        // set on the render target).
                        // When rendering VSM shadow maps, we still need a depth texture for sorting.
                        // We specify the sample count here because we don't need automatic resolve.
                        auto depth = builder.createTexture("Temporary VSM Depth Texture", {
                                .width = textureRequirements.size, .height = textureRequirements.size,
                                .samples = msaaSamples,
                                .format = TextureFormat::DEPTH16,
                        });

                        depth = builder.write(depth,
                                FrameGraphTexture::Usage::DEPTH_ATTACHMENT);

                        data.output = builder.write(data.output,
                                FrameGraphTexture::Usage::COLOR_ATTACHMENT);

                        renderTargetDesc.attachments.color[0] = data.output;
                        renderTargetDesc.attachments.depth = depth;
                        renderTargetDesc.clearFlags = TargetBufferFlags::COLOR | TargetBufferFlags::DEPTH;
                        // we need to clear the shadow map with the max EVSM moments
                        renderTargetDesc.clearColor = textureRequirements.clearColor;
                        renderTargetDesc.samples = msaaSamples;
                    } else {
                        // the shadowmap layer
                        data.output = builder.write(data.output, FrameGraphTexture::Usage::DEPTH_ATTACHMENT);
                        renderTargetDesc.attachments.depth = data.output;
                        renderTargetDesc.clearFlags = TargetBufferFlags::DEPTH;
                    }

                    // finally, create the shadowmap render target -- one per layer.
                    data.rt = builder.declareRenderPass("Shadow RT", renderTargetDesc);
                },
                [=, &engine](FrameGraphResources const& resources,
                        auto const& data, DriverApi& driver) {

                    // Note: we capture entry by reference here. That's actually okay because
                    // `entry` lives in `PrepareShadowPassData` which is guaranteed to still
                    // be alive when we execute here (all passes stay alive until the FrameGraph
                    // is destroyed).
                    // It wouldn't work to capture by copy because entry.executor wouldn't be
                    // initialized, as this happens in an `execute` block.

                    auto rt = resources.getRenderPassInfo(data.rt);

                    driver.beginRenderPass(rt.target, rt.params);

                    for (auto curr = first; curr != last; curr++) {
                        // if we know there are no visible shadows, we can skip rendering, but
                        // we need the render-pass to clear/initialize the shadow-map
                        // Note: this is always true for directional/cascade shadows.
                        if (ShadowMap const* const shadowMap = curr->shadowMap; shadowMap->hasVisibleShadows()) {
                            shadowMap->bind(driver);
                            curr->executor.overrideScissor(shadowMap->getScissor());
                            curr->executor.execute(engine, driver);
                        }
                    }

                    driver.endRenderPass();

                    // unbind all descriptor sets to avoid false dependencies with the next pass
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_VIEW);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_RENDERABLE);
                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                });

        // now emit the blurring passes if needed (VSM only, not for PCSS)
        if (UTILS_UNLIKELY(view.hasVSM())) {
            auto list = FixedCapacityVector<ShadowMap const*>::with_capacity(std::distance(first, last));
            for (auto curr = first; curr != last; curr++) {
                auto const sm = curr->shadowMap;
                const float blurWidth = sm->getShadowOptions().vsm.blurWidth;
                if (sm->hasVisibleShadows() && blurWidth > 0.0f) {
                    list.push_back(sm);
                }
            }
            if (!list.empty()) {
                // horizontal passes...
                auto const horizontal = gaussianBlurSeparatedPass(engine, fg, shadowPass->output, {}, list, {1, 0});
                // vertical passes...
                gaussianBlurSeparatedPass(engine, fg, horizontal, shadowPass->output, std::move(list), {0, 1});
            }
        }

        // If the shadow texture has more than one level, mipmapping was requested, either directly
        // or indirectly via anisotropic filtering.
        // So generate the mipmaps for each layer
        if (UTILS_UNLIKELY(textureRequirements.levels > 1)) {
            // TODO: we could take a list of scissor maybe
            if (view.hasPCSS()) {
                // for PCSS we do a higher quality gaussian mipmap generation
                gaussianMipmapPass(engine, fg, prepareShadowPass->shadows,
                        layer, textureRequirements.levels, textureRequirements.clearColor);
            } else {
                // for EVSM, a regular mipmap is enough
                vsmMipmapPass(engine, fg, prepareShadowPass->shadows,
                        layer, textureRequirements.levels, textureRequirements.clearColor);
            }
        }

        // next batch of passes
        first = last;
    }

    return prepareShadowPass->shadows;
}

FrameGraphId<FrameGraphTexture> ShadowMapManager::gaussianBlurSeparatedPass(
        FEngine& engine,
        FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input,
        FrameGraphId<FrameGraphTexture> output,
        FixedCapacityVector<ShadowMap const*> shadowMapList,
        int2 const dir) {

    struct BlurPassData {
        FrameGraphId<FrameGraphTexture> in;
        FrameGraphId<FrameGraphTexture> out;
        FixedCapacityVector<ShadowMap const*> list;
    };

    auto const& separatedBlurPasses = fg.addPass<BlurPassData>("Separated Gaussian Blur Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                auto const inDesc = builder.getDescriptor(input);
                data.list = std::move(shadowMapList);
                data.in = builder.sample(input);
                if (!output) {
                    auto outDesc = inDesc;
                    outDesc.type = SamplerType::SAMPLER_2D_ARRAY;
                    outDesc.levels = 1;
                    outDesc.depth = 1;
                    output = builder.createTexture("Temporary Separated Blur Texture", outDesc);
                } else {
                    // TODO: When we write back into the destination, we need to preserve its content
                    //       because we don't know if we will write all of it or just parts (b/c it's
                    //       an atlas). We could avoid this if we knew we didn't care about what's not
                    //       written in this pass. This read() forces preservation of the content.
                    output = builder.read(output, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                }
                data.out = builder.declareRenderPass(output);
            },
        [=, &engine](FrameGraphResources const& resources, auto const& data, DriverApi& driver) {
            using FGTSD = FrameGraphTexture::SubResourceDescriptor;
            FGTSD const& inSubDesc = resources.getSubResourceDescriptor(data.in);
            auto const [target, params] = resources.getRenderPassInfo(0);
            auto hwIn = resources.getTexture(data.in);

            auto& ppm = engine.getPostProcessManager();
            ppm.bindPostProcessDescriptorSet(driver);
            ppm.bindPerRenderableDescriptorSet(driver);

            // get the material
            auto const& separableGaussianBlur = ppm.getPostProcessMaterial("gaussian");
            auto const ma = separableGaussianBlur.getMaterial(engine);

            // Generates half of a Gaussian kernel (center + one side)
            auto generateGaussianWeights = [](std::array<float, 32>& weights,
                    int const radius, float const sigma) {
                float sum = 0.0f;
                for (int i = 0; i <= radius; ++i) {
                    weights[i] = std::exp(-(float(i * i) / (2.0f * sigma * sigma)));
                    sum += (i == 0) ? weights[i] : (2.0f * weights[i]);
                }
                float const invSum = 1.0f / sum;
                for (int i = 0; i <= radius; ++i) {
                    weights[i] *= invSum;
                }
            };

            auto miList = FixedCapacityVector<FMaterialInstance*>::with_capacity(data.list.size());

            // set-up all the MaterialInstance for each shadow map
            for (ShadowMap const* const shadowMap : data.list) {
                std::array<float, 32> kernel;
                float const blurWidth = shadowMap->getShadowOptions().vsm.blurWidth;
                float const sigma = blurWidth / 2.5f;
                int const radius = std::min(int(std::ceil(blurWidth)), 31);
                generateGaussianWeights(kernel, radius, sigma);

                backend::Viewport const scissor = shadowMap->getScissor();
                auto const mi = ppm.getMaterialInstance(driver, ma);

                mi->setScissor(scissor);
                mi->setParameter("input", hwIn, SamplerParams{
                    .filterMag = SamplerMagFilter::NEAREST,
                    .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST
                });
                mi->setParameter("kernel", kernel.data(), radius + 1);
                mi->setParameter("bounds",
                    dir.x * int2{ scissor.left,   scissor.left   + scissor.width  - 1 } +
                    dir.y * int2{ scissor.bottom, scissor.bottom + scissor.height - 1 });
                mi->setParameter("dir", dir);
                mi->setParameter("layer", int32_t(inSubDesc.layer));
                mi->setParameter("radius", radius);
                mi->commit(driver, engine.getUboManager());
                miList.push_back(mi);
            }

            // Do all the horizontal or vertical blur passes for this layer at once
            driver.beginRenderPass(target, params);
            for (auto const mi : miList) {
                mi->use(driver);
                driver.scissor(mi->getScissor());
                driver.draw(ppm.getPipelineState(mi), engine.getFullScreenRenderPrimitive(), 0, 3, 1);
            }
            driver.endRenderPass();

            ppm.unbindAllDescriptorSets(driver);
        });

    return separatedBlurPasses->out;
}

FrameGraphId<FrameGraphTexture> ShadowMapManager::vsmMipmapPass(
        FEngine& engine,
        FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input, uint8_t const layer, size_t const levelCount,
        float4 const clearColor) noexcept {

    if (UTILS_UNLIKELY(levelCount <= 1)) {
        return input;
    }

    struct VsmMipData {
        FrameGraphId<FrameGraphTexture> in;
    };

    auto const& depthMipmapPass = fg.addPass<VsmMipData>("EVSM Mipmap Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                builder.reserveRenderTargets(levelCount - 1);
                data.in = builder.sample(input);
                for (size_t level = 0; level < levelCount - 1; ++level) {
                    auto out = builder.createSubresource(data.in, "EVSM Mipmap level", {
                            .level = uint8_t(level + 1), .layer = layer });
                    out = builder.write(out, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    builder.declareRenderPass(builder.getName(input), {
                        .attachments = { .color = { out }},
                        .clearColor = clearColor,
                        .clearFlags = TargetBufferFlags::COLOR
                    });
                }
            },
            [=, &engine](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {

                auto const& inDesc = resources.getDescriptor(data.in);
                auto const width = inDesc.width;
                assert_invariant(width == inDesc.height);

                auto const hwIn = resources.getTexture(data.in);

                auto const& ppm = engine.getPostProcessManager();
                ppm.bindPostProcessDescriptorSet(driver);
                ppm.bindPerRenderableDescriptorSet(driver);

                auto& material = ppm.getPostProcessMaterial("vsmMipmap");
                FMaterial const* const ma = material.getMaterial(engine);
                auto const mi = ppm.getMaterialInstance(driver, ma);
                auto const pipeline = ppm.getPipelineState(mi);

                // Invariant uniform across all mip levels
                mi->setParameter("layer", uint32_t(layer));

                for (size_t level = 0; level < levelCount - 1; ++level) {
                    auto in = driver.createTextureView(hwIn, level, 1);
                    auto [target, params] = resources.getRenderPassInfo(level);

                    uint32_t const dim = std::max(1u, width >> (level + 1));
                    backend::Viewport const scissor = { 0, 0, dim, dim };

                    mi->setParameter("color", in, SamplerParams{
                            .filterMag = SamplerMagFilter::NEAREST,
                            .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST
                    });
                    mi->commit(driver, engine.getUboManager());

                    driver.beginRenderPass(target, params);
                    {
                        mi->use(driver);
                        driver.scissor(scissor);
                        driver.draw(pipeline, engine.getFullScreenRenderPrimitive(), 0, 3, 1);
                    }
                    driver.endRenderPass();

                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                    driver.destroyTexture(in);
                }

                ppm.unbindAllDescriptorSets(driver);
            });

    return depthMipmapPass->in;
}

FrameGraphId<FrameGraphTexture> ShadowMapManager::gaussianMipmapPass(
        FEngine& engine,
        FrameGraph& fg,
        FrameGraphId<FrameGraphTexture> const input, uint8_t const layer, size_t const levelCount,
        float4 const clearColor) noexcept {

    if (UTILS_UNLIKELY(levelCount <= 1)) {
        return input;
    }

    struct VsmMipData {
        FrameGraphId<FrameGraphTexture> in;
    };

    auto const& depthMipmapPass = fg.addPass<VsmMipData>("EVSM Gaussian Mipmap Pass",
            [&](FrameGraph::Builder& builder, auto& data) {
                builder.reserveRenderTargets(levelCount - 1);
                data.in = builder.sample(input);
                for (size_t level = 0; level < levelCount - 1; ++level) {
                    auto out = builder.createSubresource(data.in, "EVSM Gaussian Mipmap level", {
                            .level = uint8_t(level + 1), .layer = layer });
                    out = builder.write(out, FrameGraphTexture::Usage::COLOR_ATTACHMENT);
                    builder.declareRenderPass(builder.getName(input), {
                        .attachments = { .color = { out }},
                        .clearColor = clearColor,
                        .clearFlags = TargetBufferFlags::COLOR
                    });
                }
            },
            [=, &engine](FrameGraphResources const& resources,
                    auto const& data, DriverApi& driver) {

                auto const& inDesc = resources.getDescriptor(data.in);
                auto const width = inDesc.width;
                assert_invariant(width == inDesc.height);

                auto const hwIn = resources.getTexture(data.in);

                auto const& ppm = engine.getPostProcessManager();
                ppm.bindPostProcessDescriptorSet(driver);
                ppm.bindPerRenderableDescriptorSet(driver);

                auto& material = ppm.getPostProcessMaterial("gaussianMipmap");
                FMaterial const* const ma = material.getMaterial(engine);

                for (size_t level = 0; level < levelCount - 1; ++level) {
                    auto in = driver.createTextureView(hwIn, level, 1);
                    auto [target, params] = resources.getRenderPassInfo(level);

                    uint32_t const srcDim = std::max(1u, width >> level);
                    uint32_t const dstDim = std::max(1u, width >> (level + 1));
                    backend::Viewport const scissor = { 0, 0, dstDim, dstDim };

                    // Fresh MaterialInstance from the pool ensures isolated UBO allocation
                    auto const mi = ppm.getMaterialInstance(driver, ma);
                    auto const pipeline = ppm.getPipelineState(mi);

                    mi->setParameter("color", in, SamplerParams{
                            .filterMag = SamplerMagFilter::NEAREST,
                            .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST
                    });
                    // FIXME: use real scissor if atlas allocator is active
                    mi->setParameter("srcRect", int4{ 0, 0, srcDim, srcDim });
                    mi->setParameter("dstRect", int4{ scissor.left, scissor.bottom, scissor.width, scissor.height });
                    mi->setParameter("layer", uint32_t(layer));
                    mi->commit(driver, engine.getUboManager());

                    driver.beginRenderPass(target, params);
                    {
                        mi->use(driver);
                        driver.scissor(scissor);
                        driver.draw(pipeline, engine.getFullScreenRenderPrimitive(), 0, 3, 1);
                    }
                    driver.endRenderPass();

                    DescriptorSet::unbind(driver, DescriptorSetBindingPoints::PER_MATERIAL);
                    driver.destroyTexture(in);
                }

                ppm.unbindAllDescriptorSets(driver);
            });

    return depthMipmapPass->in;
}

// Look-up table storing the number of vertices forming the camera frustum silhouette
// for each of the 64 possible back-facing plane bitmasks.
static const uint8_t FRUSTUM_SILHOUETTE_VERTICES_COUNT_LUT[64] = {
    0, 4, 4, 0, 4, 6, 6, 8, 4, 6, 6, 8, 6, 6, 6, 6, 4, 6, 6, 8, 0, 8,
    8, 0, 6, 6, 6, 6, 8, 6, 6, 4, 4, 6, 6, 8, 6, 6, 6, 6, 0, 8, 8, 0,
    8, 6, 6, 4, 6, 6, 6, 6, 8, 6, 6, 4, 8, 6, 6, 4, 0, 4, 4, 0};

// Look-up table storing the camera frustum corner vertex indices (0-7) that form
// the silhouette loop for each of the 64 possible back-facing plane bitmasks.
// The indices are sequential and form a closed loop of length specified by the count LUT.
static const uint8_t FRUSTUM_SILHOUETTE_VERTICES_LUT[64][8] = {
    {2, 2, 2, 2, 2, 2, 2, 2}, // 0
    {5, 7, 6, 4, 2, 2, 2, 2}, // 1
    {0, 2, 3, 1, 2, 2, 2, 2}, // 2
    {2, 2, 2, 2, 2, 2, 2, 2}, // 3
    {0, 4, 6, 2, 2, 2, 2, 2}, // 4
    {0, 4, 5, 7, 6, 2, 2, 2}, // 5
    {6, 2, 3, 1, 0, 4, 2, 2}, // 6
    {4, 5, 7, 6, 2, 3, 1, 0}, // 7
    {2, 6, 7, 3, 2, 2, 2, 2}, // 8
    {2, 6, 4, 5, 7, 3, 2, 2}, // 9
    {7, 3, 1, 0, 2, 6, 2, 2}, // 10
    {3, 1, 0, 2, 6, 4, 5, 7}, // 11
    {2, 0, 4, 6, 7, 3, 2, 2}, // 12
    {2, 0, 4, 5, 7, 3, 2, 2}, // 13
    {7, 3, 1, 0, 4, 6, 2, 2}, // 14
    {3, 1, 0, 4, 5, 7, 2, 2}, // 15
    {3, 7, 5, 1, 2, 2, 2, 2}, // 16
    {3, 7, 6, 4, 5, 1, 2, 2}, // 17
    {5, 1, 0, 2, 3, 7, 2, 2}, // 18
    {1, 0, 2, 3, 7, 6, 4, 5}, // 19
    {2, 2, 2, 2, 2, 2, 2, 2}, // 20
    {3, 7, 6, 2, 0, 4, 5, 1}, // 21
    {5, 1, 0, 4, 6, 2, 3, 7}, // 22
    {2, 2, 2, 2, 2, 2, 2, 2}, // 23
    {3, 2, 6, 7, 5, 1, 2, 2}, // 24
    {3, 2, 6, 4, 5, 1, 2, 2}, // 25
    {5, 1, 0, 2, 6, 7, 2, 2}, // 26
    {1, 0, 2, 6, 4, 5, 2, 2}, // 27
    {3, 2, 0, 4, 6, 7, 5, 1}, // 28
    {3, 2, 0, 4, 5, 1, 2, 2}, // 29
    {5, 1, 0, 4, 6, 7, 2, 2}, // 30
    {1, 0, 4, 5, 2, 2, 2, 2}, // 31
    {1, 5, 4, 0, 2, 2, 2, 2}, // 32
    {1, 5, 7, 6, 4, 0, 2, 2}, // 33
    {4, 0, 2, 3, 1, 5, 2, 2}, // 34
    {5, 7, 6, 4, 0, 2, 3, 1}, // 35
    {1, 5, 4, 6, 2, 0, 2, 2}, // 36
    {1, 5, 7, 6, 2, 0, 2, 2}, // 37
    {4, 6, 2, 3, 1, 5, 2, 2}, // 38
    {5, 7, 6, 2, 3, 1, 2, 2}, // 39
    {2, 2, 2, 2, 2, 2, 2, 2}, // 40
    {1, 5, 7, 3, 2, 6, 4, 0}, // 41
    {4, 0, 2, 6, 7, 3, 1, 5}, // 42
    {2, 2, 2, 2, 2, 2, 2, 2}, // 43
    {1, 5, 4, 6, 7, 3, 2, 0}, // 44
    {1, 5, 7, 3, 2, 0, 2, 2}, // 45
    {4, 6, 7, 3, 1, 5, 2, 2}, // 46
    {5, 7, 3, 1, 2, 2, 2, 2}, // 47
    {1, 3, 7, 5, 4, 0, 2, 2}, // 48
    {1, 3, 7, 6, 4, 0, 2, 2}, // 49
    {4, 0, 2, 3, 7, 5, 2, 2}, // 50
    {0, 2, 3, 7, 6, 4, 2, 2}, // 51
    {1, 3, 7, 5, 4, 6, 2, 0}, // 52
    {1, 3, 7, 6, 2, 0, 2, 2}, // 53
    {4, 6, 2, 3, 7, 5, 2, 2}, // 54
    {7, 6, 2, 3, 2, 2, 2, 2}, // 55
    {1, 3, 2, 6, 7, 5, 4, 0}, // 56
    {1, 3, 2, 6, 4, 0, 2, 2}, // 57
    {4, 0, 2, 6, 7, 5, 2, 2}, // 58
    {0, 2, 6, 4, 2, 2, 2, 2}, // 59
    {2, 2, 2, 2, 2, 2, 2, 2}, // 60
    {1, 3, 2, 0, 2, 2, 2, 2}, // 61
    {4, 6, 7, 5, 2, 2, 2, 2}, // 62
    {2, 2, 2, 2, 2, 2, 2, 2}  // 63
};

using FrustumCorners = std::array<float3, 8>;

static FrustumCorners computeFrustumCorners(mat4f const& projectionInverse) noexcept {
    FrustumCorners out;
    float const near = -1.0f;
    float const far  =  1.0f;

    std::array<float3, 8> csViewFrustumCorners = {{
            { -1, -1, far  },
            {  1, -1, far  },
            { -1,  1, far  },
            {  1,  1, far  },
            { -1, -1, near },
            {  1, -1, near },
            { -1,  1, near },
            {  1,  1, near },
    }};

    for (size_t i = 0; i < 8; i++) {
        out[i] = mat4f::project(projectionInverse, csViewFrustumCorners[i]);
    }
    return out;
}

using SilhouettePlanes = ShadowMapManager::SilhouettePlanes;

// Reference:
// https://github.com/godotengine/godot/pull/82584/changes#diff-8babe54c0b184d1c71d515dc1a35aedcb772169ef06ade4fe5d7f162086aaa2a
SilhouettePlanes ShadowMapManager::findSilhouette(mat4f const& pv, float3 const& lightDir,
        float const wsOneTexel) noexcept {
    // 1. Initialize the culling planes list and camera frustum planes/corners.
    SilhouettePlanes cullingPlanes;
    size_t planeCount = 0;
    
    Frustum cameraFrustum(pv);
    FrustumCorners frustumCorners = computeFrustumCorners(inverse(pv));

    // 2. Build a 6-bit mask of which camera frustum planes are facing away from
    // the light.
    uint32_t mask = 0;

    auto isBackFacing = [&](Frustum::Plane plane) {
        float4 p = cameraFrustum.getNormalizedPlane(plane);
        return dot(p.xyz, lightDir) > 0.0f;
    };

    constexpr Frustum::Plane maskToPlane[6] = { Frustum::Plane::NEAR, Frustum::Plane::FAR,
        Frustum::Plane::LEFT, Frustum::Plane::TOP, Frustum::Plane::RIGHT, Frustum::Plane::BOTTOM };

    mask |= isBackFacing(Frustum::Plane::NEAR)   << 0;
    mask |= isBackFacing(Frustum::Plane::FAR)    << 1;
    mask |= isBackFacing(Frustum::Plane::LEFT)   << 2;
    mask |= isBackFacing(Frustum::Plane::TOP)    << 3;
    mask |= isBackFacing(Frustum::Plane::RIGHT)  << 4;
    mask |= isBackFacing(Frustum::Plane::BOTTOM) << 5;

    // Appends the back-facing frustum planes to close the back of the culling volume, then pads the
    // list to a full plane set. Culler requires exactly TIGHTER_CULLING_PLANE_COUNT planes.
    auto const closeCullingVolume = [&]() {
        for (size_t i = 0; i < 6; i++) {
        if ((mask & (1u << i)) && planeCount < cullingPlanes.size()) {
          float4 p = cameraFrustum.getNormalizedPlane(maskToPlane[i]);
          p.w -= wsOneTexel;
          cullingPlanes[planeCount++] = p;
        }
      }
      while (planeCount < cullingPlanes.size()) {
        cullingPlanes[planeCount++] =
            float4(0.0f, 0.0f, 0.0f, std::numeric_limits<float>::lowest());
      }
    };

    uint8_t vertexCount = FRUSTUM_SILHOUETTE_VERTICES_COUNT_LUT[mask];
    const uint8_t *entries = FRUSTUM_SILHOUETTE_VERTICES_LUT[mask];

    // This case will never happen for directional light, but we leave it here
    // for future extension.
    if (UTILS_VERY_UNLIKELY(vertexCount == 0)) {
        closeCullingVolume();
        return cullingPlanes;
    }

    // 3. Construct edge planes by extruding silhouette edges along the light direction.
    // An edge (nearly) parallel to the light direction doesn't define a plane: the cross product
    // vanishes and normalizing it yields either NaNs, which the culler treats as "outside" and
    // would cull every caster, or a plane with an arbitrary orientation that can cut through
    // the frustum. Skipping such an edge only enlarges the volume, so culling stays conservative.
    constexpr float MIN_EDGE_LIGHT_SIN2 = 1e-6f; // sin(angle) ~ 1e-3
    auto const addEdgePlane = [&](uint8_t const index1, uint8_t const index2) {
        float3 const v1 = frustumCorners[index1];
        float3 const v2 = frustumCorners[index2];
        float3 const edge = v2 - v1;
        float3 const c = cross(edge, lightDir);
        float const c2 = dot(c, c);
        // |edge x lightDir|^2 = |edge|^2 |lightDir|^2 sin^2(angle). Written so NaNs are rejected.
        float const minC2 = MIN_EDGE_LIGHT_SIN2 * dot(edge, edge) * dot(lightDir, lightDir);
        if (UTILS_UNLIKELY(!(c2 > minC2))) {
            return;
        }
        float3 const n = c / std::sqrt(c2);
        float const d = -dot(n, v1);
        // We always push the planes one texel away to avoid edge shadow clipping artifacts.
        cullingPlanes[planeCount++] = float4(n, d - wsOneTexel);
    };

    assert_invariant(vertexCount <= cullingPlanes.size());
    for (size_t i = 0; i < vertexCount - 1; i++) {
        addEdgePlane(entries[i], entries[i + 1]);
    }
    // Finally, we close the loop.
    addEdgePlane(entries[vertexCount - 1], entries[0]);

    // 4. Close the back of the volume and pad the list out.
    closeCullingVolume();

#ifndef NDEBUG
    // The volume contains the camera frustum, so its centroid must be inside every plane. This
    // catches a wrong winding in the silhouette look-up table or a handedness mismatch.
    float3 centroid{};
    for (float3 const& corner : frustumCorners) {
        centroid += corner;
    }
    centroid /= float(frustumCorners.size());
    for (float4 const& plane : cullingPlanes) {
        assert_invariant(dot(plane.xyz, centroid) + plane.w <= 0.0f);
    }
#endif

    return cullingPlanes;
}

void ShadowMapManager::cullDirectionalShadowCasters(FView const& view,
        FScene::RenderableSoa& renderableData, CameraInfo const& cameraInfo,
        float3 const& direction, float const wsOneTexel) noexcept {
    if (!view.isTighterShadowCasterCullingEnabled()) {
        return;
    }

    size_t const count = renderableData.size();
    if (UTILS_UNLIKELY(count == 0)) {
        return;
    }

    // Build the viewer frustum silhouette culling volume.
    mat4f const pv = cameraInfo.cullingProjection * cameraInfo.view;
    SilhouettePlanes cullingPlanes = findSilhouette(pv, direction, wsOneTexel);

    Culler::result_type *visibleMasks =
        renderableData.data<FScene::VISIBLE_MASK>();

    // Culler rounds the count up and writes that many results, so the scratch
    // buffer has to match.
    size_t const roundedCount = Culler::round(count);
    mTighterCullingBuffer.reserve(roundedCount);
    mTighterCullingBuffer.resize(roundedCount);

    float const *cx = renderableData.data<FScene::WORLD_AABB_CENTER_X>();
    float const *cy = renderableData.data<FScene::WORLD_AABB_CENTER_Y>();
    float const *cz = renderableData.data<FScene::WORLD_AABB_CENTER_Z>();
    float const *ex = renderableData.data<FScene::WORLD_AABB_EXTENT_X>();
    float const *ey = renderableData.data<FScene::WORLD_AABB_EXTENT_Y>();
    float const *ez = renderableData.data<FScene::WORLD_AABB_EXTENT_Z>();
    Culler::intersects(mTighterCullingBuffer.data(), cullingPlanes.data(), cx, cy, cz, ex, ey, ez,
            count, 0);

    Culler::result_type const* UTILS_RESTRICT newResults = mTighterCullingBuffer.data();
    size_t const bit = VISIBLE_DIR_SHADOW_RENDERABLE_BIT;

#if defined(__clang__)
#pragma clang loop vectorize(enable)
#endif
    for (size_t i = 0; i < count; i++) {
        Culler::result_type const isInsideSilhouette = newResults[i] & 1u;
        Culler::result_type const wasVisible = (visibleMasks[i] >> bit) & 1u;
        Culler::result_type const isVisible = isInsideSilhouette & wasVisible;
        visibleMasks[i] &= ~Culler::result_type(1u << bit);
        visibleMasks[i] |= Culler::result_type(isVisible << bit);
    }
}

ShadowMapManager::ShadowTechnique ShadowMapManager::updateCascadeShadowMaps(FEngine& engine,
        FView& view, CameraInfo cameraInfo, FScene::RenderableSoa& renderableData,
        FScene::LightSoa const& lightData, ShadowMap::SceneInfo sceneInfo) noexcept {

    auto const& lcm = engine.getLightManager();

    Entity const entity = lightData.elementAt<FScene::LIGHT_ENTITY>(0);
    FLightManager::Instance const directionalLight = lcm.getInstance(entity);
    FLightManager::ShadowOptions const& options = lcm.getShadowOptions(directionalLight);
    FLightManager::ShadowParams const& params = lcm.getShadowParams(directionalLight);

    // Adjust the camera's projection for the light's shadowFar
    if (UTILS_UNLIKELY(params.options.shadowFar > 0.0f)) {
        cameraInfo.zf = params.options.shadowFar;
        updateNearFarPlanes(&cameraInfo.cullingProjection, cameraInfo.zn, cameraInfo.zf);
    }

    ShadowMap::ShadowMapInfo const shadowMapInfo{
            .atlasDimension      = mTextureAtlasRequirements.size,
            .textureDimension    = uint16_t(options.mapSize),
            .shadowDimension     = uint16_t(options.mapSize - 2u),
            .textureSpaceFlipped = engine.getBackend() == Backend::METAL ||
                                   engine.getBackend() == Backend::VULKAN ||
                                   engine.getBackend() == Backend::WEBGPU,
            .vsm                 = view.hasVSM() || view.hasPCSS()
    };

    bool hasVisibleShadows = false;
    Slice<ShadowMap> const cascadedShadowMaps = getCascadedShadowMap();
    if (!cascadedShadowMaps.empty()) {
        // Even if we have more than one cascade, we cull directional shadow casters against the
        // entire camera frustum, as if we only had a single cascade.
        ShadowMap& shadowMap = cascadedShadowMaps[0];

        const auto direction = lightData.elementAt<FScene::SHADOW_DIRECTION>(0);

        // We compute the directional light's model matrix using the origin's as the light position.
        // The choice of the light's origin initially doesn't matter for a directional light.
        // This will be adjusted later because of how we compute the depth metric for VSM.
        const mat4f MvAtOrigin = ShadowMap::getDirectionalLightViewMatrix(direction,
                normalize(cameraInfo.worldTransform[0].xyz));

        // Compute scene-dependent values shared across all cascades
        ShadowMap::updateSceneInfoDirectional(MvAtOrigin, view.getRenderableData(), sceneInfo);

        // we always do culling without depth clamp, because objects behind the camera
        // must be rendered regardless
        auto shaderParameters = shadowMap.updateDirectional(engine,
                lightData, 0, cameraInfo, shadowMapInfo, sceneInfo, false);

        hasVisibleShadows = shadowMap.hasVisibleShadows();

        if (hasVisibleShadows) {
            Frustum const& frustum = shadowMap.getCamera().getCullingFrustum();
            FView::cullRenderables(engine.getJobSystem(), renderableData, frustum,
                    VISIBLE_DIR_SHADOW_RENDERABLE_BIT);

            float const wsOneTexel = std::max(shaderParameters.texelSizeAtOneMeterWs.x,
                    shaderParameters.texelSizeAtOneMeterWs.y);

            cullDirectionalShadowCasters(view, renderableData, cameraInfo, direction, wsOneTexel);
        }
    }

    ShadowTechnique shadowTechnique{};
    uint32_t directionalShadowsMask = 0;
    uint32_t cascadeHasVisibleShadows = 0;
    float4 wsSplitPositionUniform = { -std::numeric_limits<float>::infinity() };

    if (hasVisibleShadows) {
        uint32_t const cascadeCount = cascadedShadowMaps.size();

        // We divide the camera frustum into N cascades. This gives us N + 1 split positions.
        // The first split position is the near plane; the last split position is the far plane.
        std::array<float, CascadeSplits::SPLIT_COUNT> splitPercentages{};
        splitPercentages[cascadeCount] = 1.0f;
        for (size_t i = 1; i < cascadeCount; i++) {
            splitPercentages[i] = options.cascadeSplitPositions[i - 1];
        }

        const CascadeSplits splits({
                .near = -cameraInfo.zn,
                .far = -cameraInfo.zf,
                .cascadeCount = cascadeCount,
                .splitPositions = splitPercentages
        });

        // The split positions uniform is a float4. To save space, we chop off the first split position
        // (which is the near plane, and doesn't need to be communicated to the shaders).
        static_assert(CONFIG_MAX_SHADOW_CASCADES <= 5,
                "At most, a float4 can fit 4 split positions for 5 shadow cascades");
        std::copy(splits.begin() + 1, splits.end(), &wsSplitPositionUniform[0]);

        for (size_t i = 0, c = cascadedShadowMaps.size(); i < c; i++) {
            // Compute the frustum for the directional light.
            ShadowMap& shadowMap = cascadedShadowMaps[i];
            assert_invariant(shadowMap.getLightIndex() == 0);

            // update cameraInfo culling projection for the cascade
            float const* nearFarPlanes = splits.begin();
            cameraInfo.zn = -nearFarPlanes[i];
            cameraInfo.zf = -nearFarPlanes[i + 1];
            updateNearFarPlanes(&cameraInfo.cullingProjection, cameraInfo.zn, cameraInfo.zf);

            bool const useDepthClamp = isDepthClampEnabled(
                    engine, view, shadowMap, mIsDepthClampSupported);
            auto shaderParameters = shadowMap.updateDirectional(engine,
                    lightData, 0, cameraInfo, shadowMapInfo, sceneInfo,
                    useDepthClamp);

            // this must be done before calling updateShadowUbo() below
            mCascadesShaderParameters[i] = shaderParameters;

            if (shadowMap.hasVisibleShadows()) {
                assert_invariant(shadowMap.getShadowIndex() == i);
                updateShadowUbo(engine, view, shadowMap, shaderParameters);
                shadowTechnique |= ShadowTechnique::SHADOW_MAP;
                cascadeHasVisibleShadows |= 0x1u << i;
            }
        }
    }

    // screen-space contact shadows for the directional light
    float const screenSpaceShadowDistance = options.maxShadowDistance;
    if (options.screenSpaceContactShadows) {
        shadowTechnique |= ShadowTechnique::SCREEN_SPACE;
    }
    directionalShadowsMask |= std::min(uint8_t(255u), options.stepCount) << 8u;

    if (any(shadowTechnique & ShadowTechnique::SHADOW_MAP)) {
        directionalShadowsMask |= 0x1u;
    }
    if (any(shadowTechnique & ShadowTechnique::SCREEN_SPACE)) {
        directionalShadowsMask |= 0x2u;
    }

    uint32_t cascades = 0;
    cascades |= uint32_t(cascadedShadowMaps.size());
    cascades |= cascadeHasVisibleShadows << 8u;

    mShadowMappingUniforms = {
        .cascadeSplits = wsSplitPositionUniform,
        .ssContactShadowDistance = screenSpaceShadowDistance,
        .directionalShadows = directionalShadowsMask,
        .cascades = cascades,
        .atlasResolution = { mTextureAtlasRequirements.size, 1.0f / float(mTextureAtlasRequirements.size) }
    };

    return shadowTechnique;
}

void ShadowMapManager::updateSpotVisibilityMasks(
        uint8_t const visibleLayers,
        uint8_t const* UTILS_RESTRICT layers,
        FRenderableManager::Visibility const* UTILS_RESTRICT visibility,
        Culler::result_type* UTILS_RESTRICT visibleMask, size_t count) {
    // __restrict__ seems to only be taken into account as function parameters. This is very
    // important here, otherwise, this loop doesn't get vectorized.
    // This is vectorized 16x.
    count = (count + 0xFu) & ~0xFu; // capacity guaranteed to be multiple of 16
    for (size_t i = 0; i < count; ++i) {
        const Culler::result_type mask = visibleMask[i];
        const FRenderableManager::Visibility v = visibility[i];
        const bool inVisibleLayer = layers[i] & visibleLayers;

        const bool visSpotShadowRenderable = v.castShadows && inVisibleLayer &&
                (!v.culling || (mask & VISIBLE_DYN_SHADOW_RENDERABLE));

        visibleMask[i] &= ~Culler::result_type(VISIBLE_DYN_SHADOW_RENDERABLE);
        visibleMask[i] |= Culler::result_type(visSpotShadowRenderable << VISIBLE_DYN_SHADOW_RENDERABLE_BIT);
    }
}

void ShadowMapManager::prepareSpotShadowMap(ShadowMap& shadowMap, FEngine& engine, FView& view,
        CameraInfo const& mainCameraInfo,
        FScene::LightSoa const& lightData, ShadowMap::SceneInfo const& sceneInfo) const noexcept {

    size_t const lightIndex = shadowMap.getLightIndex();
    FLightManager::ShadowOptions const& options = shadowMap.getShadowOptions();

    // update the shadow map frustum/camera
    ShadowMap::ShadowMapInfo const shadowMapInfo{
            .atlasDimension      = mTextureAtlasRequirements.size,
            .textureDimension    = uint16_t(options.mapSize),
            .shadowDimension     = uint16_t(options.mapSize - 2u),
            .textureSpaceFlipped = engine.getBackend() == Backend::METAL ||
                                   engine.getBackend() == Backend::VULKAN ||
                                   engine.getBackend() == Backend::WEBGPU,
            .vsm                 = view.hasVSM() || view.hasPCSS()
    };

    auto const shaderParameters = shadowMap.updateSpot(engine,
            lightData, lightIndex, mainCameraInfo, shadowMapInfo, view.getRenderableData(), sceneInfo);

    // and if we need to generate it, update all the UBO data
    if (shadowMap.hasVisibleShadows()) {
        updateShadowUbo(engine, view, shadowMap, shaderParameters);
    }
}

void ShadowMapManager::cullSpotShadowMap(ShadowMap const& shadowMap,
        FEngine const& engine, FView const& view,
        FScene::RenderableSoa& renderableData, Range<uint32_t> range,
        FScene::LightSoa const& lightData) noexcept {
    auto const& lcm = engine.getLightManager();

    size_t const lightIndex = shadowMap.getLightIndex();
    Entity const entity = lightData.elementAt<FScene::LIGHT_ENTITY>(lightIndex);
    FLightManager::Instance const li = lcm.getInstance(entity);

    // compute the frustum for this light
    // for spotlights, we cull shadow casters first because we already know the frustum,
    // this will help us find better near/far plane later
    const auto position = lightData.elementAt<FScene::POSITION_RADIUS>(lightIndex).xyz;
    const auto direction = lightData.elementAt<FScene::DIRECTION>(lightIndex);
    const auto radius = lightData.elementAt<FScene::POSITION_RADIUS>(lightIndex).w;
    const auto outerConeAngle = lcm.getSpotLightOuterCone(li);

    // compute shadow map frustum for culling
    const mat4f Mv = ShadowMap::getDirectionalLightViewMatrix(direction, { 0, 1, 0 }, position);
    const mat4f Mp = mat4f::perspective(outerConeAngle * f::RAD_TO_DEG * 2.0f, 1.0f, 0.01f, radius);
    const mat4f MpMv = highPrecisionMultiply(Mp, Mv);
    const Frustum frustum(MpMv);

    // Cull shadow casters
    float const* cx = renderableData.data<FScene::WORLD_AABB_CENTER_X>();
    float const* cy = renderableData.data<FScene::WORLD_AABB_CENTER_Y>();
    float const* cz = renderableData.data<FScene::WORLD_AABB_CENTER_Z>();
    float const* ex = renderableData.data<FScene::WORLD_AABB_EXTENT_X>();
    float const* ey = renderableData.data<FScene::WORLD_AABB_EXTENT_Y>();
    float const* ez = renderableData.data<FScene::WORLD_AABB_EXTENT_Z>();
    FScene::VisibleMaskType* visibleArray = renderableData.data<FScene::VISIBLE_MASK>();
    Culler::intersects(
            visibleArray + range.first,
            frustum,
            cx + range.first, cy + range.first, cz + range.first,
            ex + range.first, ey + range.first, ez + range.first,
            range.size(),
            VISIBLE_DYN_SHADOW_RENDERABLE_BIT);

    // update their visibility mask
    uint8_t const* layers = renderableData.data<FScene::LAYERS>();
    auto const* visibility = renderableData.data<FScene::VISIBILITY_STATE>();
    updateSpotVisibilityMasks(
            view.getVisibleLayers(),
            layers + range.first,
            visibility + range.first,
            visibleArray + range.first,
            range.size());
}

void ShadowMapManager::preparePointShadowMap(ShadowMap& shadowMap,
        FEngine& engine, FView& view, CameraInfo const& mainCameraInfo,
        FScene::LightSoa const& lightData, ShadowMap::SceneInfo const& sceneInfo) const noexcept {

    uint8_t const face = shadowMap.getFace();
    size_t const lightIndex = shadowMap.getLightIndex();
    FLightManager::ShadowOptions const& options = shadowMap.getShadowOptions();

    // update the shadow map frustum/camera
    ShadowMap::ShadowMapInfo const shadowMapInfo{
            .atlasDimension      = mTextureAtlasRequirements.size,
            .textureDimension    = uint16_t(options.mapSize),
            .shadowDimension     = uint16_t(options.mapSize), // point-lights don't have a border
            .textureSpaceFlipped = engine.getBackend() == Backend::METAL ||
                                   engine.getBackend() == Backend::VULKAN ||
                                   engine.getBackend() == Backend::WEBGPU,
            .vsm                 = view.hasVSM() || view.hasPCSS()
    };

    auto const shaderParameters = shadowMap.updatePoint(engine, lightData, lightIndex,
            mainCameraInfo, shadowMapInfo, view.getRenderableData(), face);

    // and if we need to generate it, update all the UBO data
    if (shadowMap.hasVisibleShadows()) {
        updateShadowUbo(engine, view, shadowMap, shaderParameters);
    }
}

void ShadowMapManager::cullPointShadowMap(ShadowMap const& shadowMap, FView const& view,
        FScene::RenderableSoa& renderableData, Range<uint32_t> const range,
        FScene::LightSoa const& lightData) noexcept {

    uint8_t const face = shadowMap.getFace();
    size_t const lightIndex = shadowMap.getLightIndex();

    // compute the frustum for this light
    // for spotlights, we cull shadow casters first because we already know the frustum,
    // this will help us find better near/far plane later
    auto const position = lightData.elementAt<FScene::POSITION_RADIUS>(lightIndex).xyz;
    auto const radius = lightData.elementAt<FScene::POSITION_RADIUS>(lightIndex).w;

    // compute shadow map frustum for culling
    mat4f const Mv = ShadowMap::getPointLightViewMatrix(TextureCubemapFace(face), position);
    mat4f const Mp = mat4f::perspective(90.0f, 1.0f, 0.01f, radius);
    Frustum const frustum{ highPrecisionMultiply(Mp, Mv) };

    // Cull shadow casters
    float const* cx = renderableData.data<FScene::WORLD_AABB_CENTER_X>();
    float const* cy = renderableData.data<FScene::WORLD_AABB_CENTER_Y>();
    float const* cz = renderableData.data<FScene::WORLD_AABB_CENTER_Z>();
    float const* ex = renderableData.data<FScene::WORLD_AABB_EXTENT_X>();
    float const* ey = renderableData.data<FScene::WORLD_AABB_EXTENT_Y>();
    float const* ez = renderableData.data<FScene::WORLD_AABB_EXTENT_Z>();
    FScene::VisibleMaskType* visibleArray = renderableData.data<FScene::VISIBLE_MASK>();
    Culler::intersects(
            visibleArray + range.first,
            frustum,
            cx + range.first, cy + range.first, cz + range.first,
            ex + range.first, ey + range.first, ez + range.first,
            range.size(),
            VISIBLE_DYN_SHADOW_RENDERABLE_BIT);

    // update their visibility mask
    uint8_t const* layers = renderableData.data<FScene::LAYERS>();
    auto const* visibility = renderableData.data<FScene::VISIBILITY_STATE>();
    updateSpotVisibilityMasks(
            view.getVisibleLayers(),
            layers + range.first,
            visibility + range.first,
            visibleArray + range.first,
            range.size());
}

ShadowMapManager::ShadowTechnique ShadowMapManager::updateSpotShadowMaps(FEngine& engine,
        FScene::LightSoa const& lightData) const noexcept {

    // The const_cast here is a little ugly, but conceptually lightData should be const,
    // it's just that we're using it to store some temporary data. With SoA we can't have
    // a `mutable` element, so that's a workaround.
    FScene::ShadowInfo* const shadowInfo = const_cast<FScene::ShadowInfo*>(
            lightData.data<FScene::SHADOW_INFO>());

    ShadowTechnique shadowTechnique{};
    Slice<const ShadowMap> const spotShadowMaps = getSpotShadowMaps();
    if (!spotShadowMaps.empty()) {
        shadowTechnique |= ShadowTechnique::SHADOW_MAP;
        for (ShadowMap const& shadowMap : spotShadowMaps) {
            size_t const lightIndex = shadowMap.getLightIndex();
            // Gather the per-light (not per shadow map) information. For point lights we will
            // "see" 6 shadowmaps (one per face), we must use the first face one, the shader
            // knows how to find the entry for other faces (they're guaranteed to be sequential).
            if (shadowMap.getFace() == 0) {
                shadowInfo[lightIndex].castsShadows = true;     // FIXME: is that set correctly?
                shadowInfo[lightIndex].index = shadowMap.getShadowIndex();
            }
        }
    }

    // screen-space contact shadows for point/spotlights
    auto const& lcm = engine.getLightManager();
    auto const* pLightEntities = lightData.data<FScene::LIGHT_ENTITY>();
    for (size_t i = 0, c = lightData.size(); i < c; i++) {
        // screen-space contact shadows
        Entity const entity = pLightEntities[i];
        LightManager::ShadowOptions const& shadowOptions = lcm.getShadowOptions(lcm.getInstance(entity));
        if (shadowOptions.screenSpaceContactShadows) {
            shadowTechnique |= ShadowTechnique::SCREEN_SPACE;
            shadowInfo[i].contactShadows = true;
            // TODO: distance/steps are always taken from the directional light currently
        }
    }

    return shadowTechnique;
}

void ShadowMapManager::calculateTextureRequirements(FEngine& engine, FView& view,
        FScene::LightSoa const&) noexcept {

    uint32_t maxDimension = 0;
    bool elvsm = view.hasPCSS();

    for (ShadowMap const& shadowMap : getCascadedShadowMap()) {
        // Shadow map size should be the same for all cascades.
        auto const& options = shadowMap.getShadowOptions();
        maxDimension = std::max(maxDimension, options.mapSize);
        elvsm = elvsm || options.vsm.elvsm;
    }

    for (ShadowMap const& shadowMap : getSpotShadowMaps()) {
        auto const& options = shadowMap.getShadowOptions();
        maxDimension = std::max(maxDimension, options.mapSize);
        elvsm = elvsm || options.vsm.elvsm;
    }

    uint8_t layersNeeded = 0;

    std::function const allocateFromAtlas =
            [&layersNeeded, allocator = AtlasAllocator{ maxDimension }](
        ShadowMap* pShadowMap) mutable {
        // Allocate shadowmap from our Atlas Allocator
        auto const& options = pShadowMap->getShadowOptions();
        auto const allocation = allocator.allocate(options.mapSize);
        assert_invariant(allocation.isValid());
        assert_invariant(!allocation.viewport.empty());
        pShadowMap->setAllocation(allocation.layer, allocation.viewport);
        layersNeeded = std::max(uint8_t(allocation.layer + 1), layersNeeded);
    };

    std::function const allocateFromTextureArray =
            [&layersNeeded, layer = 0](ShadowMap* pShadowMap) mutable {
        // Layout the shadow maps. For now, we take the largest requested dimension and allocate a
        // texture of that size. Each cascade / shadow map gets its own layer in the array texture.
        // The directional shadow cascades start on layer 0, followed by spotlights.
        pShadowMap->setAllocation(layer, {});
        layersNeeded = ++layer;
    };

    auto& allocateShadowmapTexture = mFeatureShadowAllocator ?
        allocateFromAtlas : allocateFromTextureArray;

    for (ShadowMap& shadowMap : getCascadedShadowMap()) {
        allocateShadowmapTexture(&shadowMap);
    }
    for (ShadowMap& shadowMap : getSpotShadowMaps()) {
        allocateShadowmapTexture(&shadowMap);
    }

    // Generate mipmaps for VSM when anisotropy is enabled or when requested
    auto const& vsmShadowOptions = view.getVsmShadowOptions();
    const bool useMipmapping = view.hasPCSS() || (view.hasVSM() &&
            ((vsmShadowOptions.anisotropy > 0) || vsmShadowOptions.mipmapping));

    uint8_t msaaSamples = vsmShadowOptions.msaaSamples;
    if (mDisableBlitIntoTextureArray) {
        msaaSamples = 1;
    }

    float4 clearColor{};
    TextureFormat format = TextureFormat::DEPTH16;
    if (view.hasVSM() || view.hasPCSS()) {
        if (vsmShadowOptions.highPrecision) {
            format = elvsm ? TextureFormat::RGBA32F : TextureFormat::RG32F;
        } else {
            format = elvsm ? TextureFormat::RGBA16F : TextureFormat::RG16F;
        }
        const float maxMoment2 = getMaxMomentEVSM(vsmShadowOptions);
        const float maxMoment1 = std::sqrt(maxMoment2);
        clearColor = { maxMoment1, maxMoment2, 0, 0 };
    }

    mSoftShadowOptions = view.getSoftShadowOptions();

    uint8_t mipLevels = 1u;
    if (useMipmapping) {
        // we don't allow levels less than 128x128 because EVSM collapses when we get too low
        constexpr uint8_t lowestLevel = 7; // 128x128

        // The maximum number of mips is limited by the smallest texture we can have in our Atlas.
        // Because the atlas has a depth of 4, the smallest texture size if baseSize >> 3.
        // We use this calculation, even when we're not using the shadow atlas.

        // FIXME: when using an Atlas, we have 4 sizes of textures in the base level, so we can't have
        //        a single "lowestLevel". The sonly solution would be to do trilinear filtering manually
        //        and clamp the lod in the shader.

        uint8_t const rawMipLevelCount = FTexture::maxLevelCount(maxDimension >> (AtlasAllocator::depth() - 1));

        // always limit the number of LODs to 4, it's counterproductive to go beyond with EVSM.
        mipLevels = std::clamp(uint8_t(rawMipLevelCount - lowestLevel), uint8_t(1), uint8_t(4));

        // FIXME: with PCSS we need 6 levels. We need to enforce that.
        if (view.hasPCSS()) {
            mipLevels = std::min(uint8_t(PCSS_MIP_LEVELS), uint8_t(FTexture::maxLevelCount(maxDimension)));
        }
    }

    // publish the debugging data
    engine.debug.shadowmap.display_shadow_texture_layer_count = layersNeeded;
    engine.debug.shadowmap.display_shadow_texture_level_count = mipLevels;

    mTextureAtlasRequirements = {
            uint16_t(maxDimension),
            layersNeeded,
            mipLevels,
            msaaSamples,
            format,
            clearColor
    };
}

ShadowMapManager::CascadeSplits::CascadeSplits(Params const& params) noexcept
        : mSplitCount(params.cascadeCount + 1) {
    for (size_t s = 0; s < mSplitCount; s++) {
        mSplitsWs[s] = params.near + (params.far - params.near) * params.splitPositions[s];
    }
}

void ShadowMapManager::updateNearFarPlanes(mat4f* projection,
        float nearDistance, float farDistance) noexcept {
    float const n = nearDistance;
    float const f = farDistance;

    /*
     *  Updating a projection matrix near and far planes:
     *
     *  We assume that the near and far plane equations are of the form:
     *           N = { 0, 0,  1,  n }
     *           F = { 0, 0, -1, -f }
     *
     *  We also assume that the lower-left 2x2 of the projection is all 0:
     *       P =   A   0   C   0
     *             0   B   D   0
     *             0   0   E   F
     *             0   0   G   H
     *
     *  It result that we need to calculate E and F while leaving all other parameter unchanged.
     *
     *  We know that:
     *       with N, F the near/far normalized plane equation parameters
     *            sn, sf arbitrary scale factors (they don't affect the planes)
     *            m is the transpose of projection (see Frustum.cpp)
     *
     *       sn * N == -m[3] - m[2]
     *       sf * F == -m[3] + m[2]
     *
     *       sn * N + sf * F == -2 * m[3]
     *       sn * N - sf * F == -2 * m[2]
     *
     *       sn * N.z + sf * F.z == -2 * m[3].z
     *       sn * N.w + sf * F.w == -2 * m[3].w
     *       sn * N.z - sf * F.z == -2 * m[2].z
     *       sn * N.w - sf * F.w == -2 * m[2].w
     *
     *       sn * N.z + sf * F.z == -2 * p[2].w
     *       sn * N.w + sf * F.w == -2 * p[3].w
     *       sn * N.z - sf * F.z == -2 * p[2].z
     *       sn * N.w - sf * F.w == -2 * p[3].z
     *
     *  We now need to solve for { p[2].z, p[3].z, sn, sf } :
     *
     *       sn == -2 * (p[2].w * F.w - p[3].w * F.z) / (N.z * F.w - N.w * F.z)
     *       sf == -2 * (p[2].w * N.w - p[3].w * N.z) / (F.z * N.w - F.w * N.z)
     *   p[2].z == (sf * F.z - sn * N.z) / 2
     *   p[3].z == (sf * F.w - sn * N.w) / 2
     */
    auto& p = *projection;
    float4 const N = { 0, 0,  1,  n };  // near plane equation
    float4 const F = { 0, 0, -1, -f };  // far plane equation
    // near plane equation scale factor
    float const sn = -2.0f * (p[2].w * F.w - p[3].w * F.z) / (N.z * F.w - N.w * F.z);
    // far plane equation scale factor
    float const sf = -2.0f * (p[2].w * N.w - p[3].w * N.z) / (F.z * N.w - F.w * N.z);
    // New values for the projection
    p[2].z = (sf * F.z - sn * N.z) * 0.5f;
    p[3].z = (sf * F.w - sn * N.w) * 0.5f;
}

FixedCapacityVector<Camera const*>
ShadowMapManager::getDirectionalShadowCameras() const noexcept {
    if (!mInitialized) return {};
    auto const csm = getCascadedShadowMap();
    auto result = FixedCapacityVector<Camera const*>::with_capacity(csm.size());
    for (ShadowMap const& sm : csm) {
        result.push_back(sm.hasVisibleShadows() ? sm.getDebugCamera() : nullptr);
    }
    return result;
}

float ShadowMapManager::computeDynamicVsmExponent(
        bool const isFp16Target,
        bool const isPcss,
        int const maxMipLevel,
        float const standardBlurRadius) noexcept {

    // The absolute mathematical ceiling for a 1-texel footprint before FP32 breakdown
    constexpr float MAX_FP32_EXPONENT = 42.0f;

    // The physical ceiling to prevent GL_HALF_FLOAT from overflowing (exp(2*c) <= 65504)
    constexpr float MAX_FP16_EXPONENT = 5.54f;

    // The absolute minimum exponent before EVSM loses its non-linear properties
    constexpr float MIN_EXPONENT = 5.5f;

    // We must determine the absolute maximum filter radius this shadow map will ever experience.
    float maxEffectiveRadius;
    if (isPcss) {
        return MIN_EXPONENT;
    } else {
        // Even with no pre-blur, a single texel represents a footprint of 1.0.
        float const baseRadius = std::max(1.0f, standardBlurRadius);
        if (maxMipLevel > 0) {
            float const mipChainMultiplier = std::pow(2.0f, static_cast<float>(maxMipLevel));
            // Mipmapping IS a box blur. It exponentially scales the footprint.
            maxEffectiveRadius = baseRadius * mipChainMultiplier;
        } else {
            maxEffectiveRadius = baseRadius;
        }
    }

    // The exponent must scale inversely with the maximum filter footprint.
    float const filterCeiling = MAX_FP32_EXPONENT / maxEffectiveRadius;
    float const hardwareCeiling = isFp16Target ? MAX_FP16_EXPONENT : MAX_FP32_EXPONENT;

    // Return the most restrictive of the two ceilings to guarantee stability.
    float const targetExponent = std::min(filterCeiling, hardwareCeiling);

    // Apply the floor to prevent Curve Collapse
    float const finalExponent = std::max(targetExponent, MIN_EXPONENT);

    return finalExponent;
}

} // namespace filament
