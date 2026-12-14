/*
 * Copyright (C) 2017 The Android Open Source Project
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

#include "RenderPass.h"

#include "compact.h"
#include "RenderPrimitive.h"
#include "ShadowMap.h"

#include "components/RenderableManager.h"

#include "details/Engine.h"
#include "details/Material.h"
#include "details/MaterialInstance.h"
#include "details/MorphTargetBuffer.h"
#include "details/View.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/UibStructs.h>
#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <private/backend/CircularBuffer.h>
#include <private/backend/CommandStream.h>

#include <backend/BufferDescriptor.h>
#include <backend/DriverApiForward.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>

#include <private/utils/Tracing.h>

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/JobSystem.h>
#include <utils/Logger.h>
#include <utils/memalign.h>
#include <utils/Panic.h>
#include <utils/Range.h>
#include <utils/Slice.h>

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

using namespace utils;
using namespace filament::math;

namespace filament {

using namespace backend;

RenderPassBuilder& RenderPassBuilder::customCommand(
        uint8_t channel,
        RenderPass::Pass pass,
        RenderPass::CustomCommand custom,
        uint32_t order,
        RenderPass::Executor::CustomCommandFn const& command) {
    if (!mCustomCommands.has_value()) {
        // construct the vector the first time
        mCustomCommands.emplace();
    }
    mCustomCommands->emplace_back(channel, pass, custom, order, command);
    return *this;
}

RenderPass RenderPassBuilder::build(FEngine const& engine, backend::DriverApi& driver) const {
    assert_invariant(mRenderableSoa);
    return RenderPass{ engine, driver, *this };
}

// ------------------------------------------------------------------------------------------------

void RenderPass::BufferObjectHandleDeleter::operator()(BufferObjectHandle handle) const noexcept {
    if (handle) { // this is common case
        driver.get().destroyBufferObject(handle);
    }
}

void RenderPass::DescriptorSetHandleDeleter::operator()(DescriptorSetHandle handle) const noexcept {
    if (handle) { // this is common case
        driver.get().destroyDescriptorSet(handle);
    }
}

// ------------------------------------------------------------------------------------------------

RenderPass::RenderPass(FEngine const& engine, backend::DriverApi& driver,
        RenderPassBuilder const& builder) noexcept
        : mRenderableSoa(*builder.mRenderableSoa),
          mColorPassDescriptorSet(builder.mColorPassDescriptorSet) {

    // compute the number of commands we need
    updateSummedPrimitiveCounts(
            const_cast<FScene::RenderableSoa&>(mRenderableSoa), builder.mVisibleRenderables);

    uint32_t commandCount =
            FScene::getPrimitiveCount(mRenderableSoa, builder.mVisibleRenderables.last);
    const bool colorPass  = bool(builder.mCommandTypeFlags & CommandTypeFlags::COLOR);
    const bool depthPass  = bool(builder.mCommandTypeFlags & CommandTypeFlags::DEPTH);
    commandCount *= uint32_t(colorPass * 2 + depthPass);
    commandCount += 1; // for the sentinel

    uint32_t const customCommandCount =
            builder.mCustomCommands.has_value() ? builder.mCustomCommands->size() : 0;

    // FIXME: builder.mArena must be thread safe eventually
    Command* const commandBegin = builder.mArena.alloc<Command>(commandCount + customCommandCount);
    Command* commandEnd = commandBegin + (commandCount + customCommandCount);
    assert_invariant(commandBegin);

    // FIXME: builder.mArena must be thread safe eventually
    if (UTILS_UNLIKELY(builder.mArena.getAllocator().isHeapAllocation(commandBegin))) {
        static bool sLogOnce = true;
        if (UTILS_UNLIKELY(sLogOnce)) {
            sLogOnce = false;
            PANIC_LOG("RenderPass arena is full, using slower system heap. Please increase "
                      "the appropriate constant (e.g. FILAMENT_PER_RENDER_PASS_ARENA_SIZE_IN_MB).");
        }
    }

    appendCommands(engine, driver, { commandBegin, commandCount },
            builder.mVisibleRenderables,
            builder.mCommandTypeFlags,
            builder.mFlags,
            builder.mVisibilityMask,
            builder.mVariant,
            builder.mDynamicSpecConstKey,
            builder.mCameraPosition,
            builder.mCameraForwardVector);

    if (builder.mCustomCommands.has_value()) {
        mCustomCommands.reserve(customCommandCount);
        Command* p = commandBegin + commandCount;
        for (auto const& [channel, passId, command, order, fn]: builder.mCustomCommands.value()) {
            appendCustomCommand(p++, channel, passId, command, order, fn);
        }
    }

    // sort commands once we're done adding commands
    commandEnd = resize(builder.mArena,
            sortCommands(commandBegin, commandEnd));

    if (engine.isAutomaticInstancingEnabled()) {
        int32_t stereoscopicEyeCount = 1;
        if (builder.mFlags & IS_INSTANCED_STEREOSCOPIC) {
            stereoscopicEyeCount *= engine.getConfig().stereoscopicEyeCount;
        }
        commandEnd = resize(builder.mArena,
                instanceify(commandBegin, commandEnd, stereoscopicEyeCount));
    }

    // these are `const` from this point on...
    mCommandBegin = commandBegin;
    mCommandEnd = commandEnd;
}

// this destructor is actually heavy because it inlines ~vector<>
RenderPass::~RenderPass() noexcept = default;

RenderPass::Command* RenderPass::resize(Arena& arena, Command* const last) noexcept {
    arena.rewind(last);
    return last;
}

void RenderPass::appendCommands(FEngine const& engine, backend::DriverApi& driver,
        Slice<Command> commands,
        Range<uint32_t> const visibleRenderables,
        CommandTypeFlags const commandTypeFlags,
        RenderFlags const renderFlags,
        FScene::VisibleMaskType const visibilityMask,
        Variant const variant,
        DynamicSpecConstKey const specKey,
        float3 const cameraPosition,
        float3 const cameraForwardVector) const noexcept {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    FILAMENT_TRACING_CONTEXT(FILAMENT_TRACING_CATEGORY_FILAMENT);

    // trace the number of visible renderables
    FILAMENT_TRACING_VALUE(FILAMENT_TRACING_CATEGORY_FILAMENT, "visibleRenderables", visibleRenderables.size());
    if (UTILS_UNLIKELY(visibleRenderables.empty())) {
        // no renderables, we still need the sentinel and the command buffer size should be
        // exactly 1.
        assert_invariant(commands.size() == 1);
        Command* curr = commands.data();
        curr->key = uint64_t(Pass::SENTINEL);
        return;
    }

    JobSystem& js = engine.getJobSystem();

    // up-to-date summed primitive counts needed for generateCommands()
    FScene::RenderableSoa const& soa = mRenderableSoa;

    Command* curr = commands.data();
    size_t const commandCount = commands.size();

    auto stereoscopicEyeCount = engine.getConfig().stereoscopicEyeCount;

    auto work = [commandTypeFlags, curr, &soa,
                 variant, specKey, renderFlags, visibilityMask,
                 cameraPosition, cameraForwardVector, stereoscopicEyeCount]
            (uint32_t const startIndex, uint32_t const indexCount) {
        generateCommands(commandTypeFlags, curr,
                soa, { startIndex, startIndex + indexCount },
                variant, specKey, renderFlags, visibilityMask,
                cameraPosition, cameraForwardVector, stereoscopicEyeCount);
    };

    if (visibleRenderables.size() <= JOBS_PARALLEL_FOR_COMMANDS_COUNT) {
        work(visibleRenderables.first, visibleRenderables.size());
    } else {
        auto* jobCommandsParallel = parallel_for(js, nullptr,
                visibleRenderables.first, uint32_t(visibleRenderables.size()),
                std::cref(work), jobs::CountSplitter<JOBS_PARALLEL_FOR_COMMANDS_COUNT>());
        js.runAndWait(jobCommandsParallel);
    }

    // Always add an "eof" command
    // "eof" command. These commands are guaranteed to be sorted last in the
    // command buffer.
    curr[commandCount - 1].key = uint64_t(Pass::SENTINEL);

    // Go over all the commands and call prepareProgram().
    // This must be done from the main thread.
    for (Command const* first = curr, *last = curr + commandCount ; first != last ; ++first) {
        if (UTILS_LIKELY((first->key & CUSTOM_MASK) == uint64_t(CustomCommand::PASS))) {
            first->info.mi->prepareProgram(driver, first->info.materialVariant,
                    first->info.dynamicSpecConstKey, CompilerPriorityQueue::CRITICAL);
        }
    }
}

void RenderPass::appendCustomCommand(Command* commands,
        uint8_t channel, Pass pass, CustomCommand custom, uint32_t const order,
        Executor::CustomCommandFn command) const {

    assert_invariant((uint64_t(order) << CUSTOM_ORDER_SHIFT) <=  CUSTOM_ORDER_MASK);

    channel = std::min(channel, uint8_t(CHANNEL_COUNT - 1));

    uint32_t const index = mCustomCommands.size();
    mCustomCommands.push_back(std::move(command));

    uint64_t cmd = uint64_t(pass);
    cmd |= uint64_t(channel) << CHANNEL_SHIFT;
    cmd |= uint64_t(custom);
    cmd |= uint64_t(order) << CUSTOM_ORDER_SHIFT;
    cmd |= uint64_t(index);

    commands->key = cmd;
}

RenderPass::Command* RenderPass::sortCommands(
        Command* const begin, Command* const end) noexcept {
    FILAMENT_TRACING_NAME(FILAMENT_TRACING_CATEGORY_FILAMENT, "sort commands");

    std::sort(begin, end);

    // find the last command
    Command* const last = std::partition_point(begin, end,
            [](Command const& c) {
                return c.key != uint64_t(Pass::SENTINEL);
            });

    return last;
}

RenderPass::Command* RenderPass::instanceify(
        Command* curr, Command* const last,
        int32_t const eyeCount) const noexcept {
    FILAMENT_TRACING_NAME(FILAMENT_TRACING_CATEGORY_FILAMENT, "instanceify");

    // instanceify works by scanning the **sorted** command stream, looking for repeat draw
    // commands. When one is found, it is replaced by an instanced command.
    // A "repeat" draw is one that ends-up using the same draw parameters and state.
    // Currently, this relies somewhat on luck that "repeat draws" are found consecutively,
    // we could improve this by including some or all of these "repeat" parameters in the
    // sorting key (e.g. raster state, primitive handle, etc...), the key could even use a small
    // hash of those parameters.

    UTILS_UNUSED uint32_t drawCallsSavedCount = 0;
    uint32_t instancedPrimitiveOffset = 0;
    size_t const count = std::distance(curr, last);
    std::vector<uint32_t> instancedIndices;

    auto equivalent = [](Command const& lhs, Command const& rhs) {
        // This predicate must also filter out commands that are not eligible for auto-instancing.
        // Hybrid-instanced commands are excluded even when their instanceCount is 1, because
        // their info.index refers to the InstanceBuffer's slots in the per-renderable UBO, not to
        // an entry of the scene's UBO SoA (which is what the processor below reads from).
        // Commands using an `instanced` material are excluded because such shaders read
        // objectUniforms.data[0] for non-hybrid draws (see surface_instancing.glsl), so all
        // merged instances would use the first renderable's data.
        if (UTILS_UNLIKELY(lhs.info.hasSkinning || lhs.info.hasMorphing ||
                lhs.info.hasHybridInstancing || lhs.info.hasInstancedMaterial ||
                lhs.info.instanceCount > 1)) {
            return false;
        }
        if (UTILS_UNLIKELY(rhs.info.hasSkinning || rhs.info.hasMorphing ||
                rhs.info.hasHybridInstancing || rhs.info.hasInstancedMaterial ||
                rhs.info.instanceCount > 1)) {
            return false;
        }
        // Now check for equality
        return lhs.info.mi == rhs.info.mi &&
               lhs.info.rph == rhs.info.rph &&
               lhs.info.vbih == rhs.info.vbih &&
               lhs.info.offset == rhs.info.offset &&
               lhs.info.count == rhs.info.count &&
               lhs.info.rasterState == rhs.info.rasterState &&
               lhs.info.materialVariant == rhs.info.materialVariant &&
               lhs.info.dynamicSpecConstKey == rhs.info.dynamicSpecConstKey;
    };

    auto processor = [eyeCount, count,
            &instancedPrimitiveOffset, &drawCallsSavedCount, &instancedIndices,
            &descriptorSetPatch = mInstancingDescriptorSetPatch]
            (Command* const dst, Command* const begin, Command* const end) mutable {

        uint32_t const instanceCount = std::distance(begin, end);
        drawCallsSavedCount += instanceCount - 1;

        if (UTILS_UNLIKELY(instancedIndices.empty())) {
            instancedIndices.reserve(std::min<size_t>(count, CONFIG_MAX_INSTANCES));
            descriptorSetPatch.reserve(std::min<size_t>(count / 2, 32));
        }

        for (uint32_t i = 0; i < instanceCount; i++) {
            instancedIndices.push_back(begin[i].info.index);
        }

        // Modify the command at its final destination
        dst->info.instanceCount = instanceCount * eyeCount;
        dst->info.index = instancedPrimitiveOffset;
        dst->info.dsh = {}; // this will be filled up in finalize
        descriptorSetPatch.push_back(dst); // Store the stable iterator

        instancedPrimitiveOffset += instanceCount;
    };

    auto const end = compact<CONFIG_MAX_INSTANCES>(curr, last, equivalent, processor);

    assert_invariant(instancedPrimitiveOffset == instancedIndices.size());
    if (UTILS_UNLIKELY(!instancedIndices.empty())) {
        PerRenderableData const* const uboData = mRenderableSoa.data<FScene::UBO>();
        assert_invariant(uboData);

        size_t const uploadSize = sizeof(PerRenderableData) * instancedIndices.size();
        PerRenderableData* const stagingData = static_cast<PerRenderableData*>(
                utils::aligned_alloc(uploadSize, alignof(PerRenderableData)));
        assert_invariant(stagingData);

        for (size_t i = 0, n = instancedIndices.size(); i < n; i++) {
            stagingData[i] = uboData[instancedIndices[i]];
        }

        assert_invariant(mInstancingStagingBuffer.buffer == nullptr);
        mInstancingStagingBuffer = BufferDescriptor{
            stagingData, uploadSize,
            [](void* const b, size_t, void*) { utils::aligned_free(b); }
        };
    }

    // if (mInstancingStagingBuffer.buffer != nullptr) {
    //     slog.d << "auto-instancing, saving " << drawCallsSavedCount << " draw calls, out of "
    //             << count << io::endl;
    // }
    return end;
}


void RenderPass::finalize(FEngine const& engine, DriverApi& driver) {
    static_assert(sizeof(PerRenderableUib) == CONFIG_MAX_INSTANCES * sizeof(PerRenderableData),
            "PerRenderableUib size must match CONFIG_MAX_INSTANCES * sizeof(PerRenderableData)");

    mFinalized = true;
    if (UTILS_UNLIKELY(mInstancingStagingBuffer.buffer != nullptr)) {
        assert_invariant(!mInstancingDescriptorSetPatch.empty());

        // Every patched instanced command binds mInstancedDescriptorSetHandle with a dynamic
        // offset of `curr->info.index * sizeof(PerRenderableData)` and a bound range of
        // `sizeof(PerRenderableUib)`. Since mInstancingDescriptorSetPatch is ordered by
        // increasing `info.index`, `maxDynamicOffset + sizeof(PerRenderableUib)` is the exact
        // minimum UBO size that keeps every dynamic bind in-bounds across all backends.
        size_t const maxDynamicOffset =
                size_t(mInstancingDescriptorSetPatch.back()->info.index) *
                sizeof(PerRenderableData);
        size_t const uboSize = maxDynamicOffset + sizeof(PerRenderableUib);
        assert_invariant(mInstancingStagingBuffer.size <= uboSize);

        // Create a temporary UBO for holding the per-renderable data of each primitive,
        // The `curr->info.index` is updated so that this (now instanced) command can
        // bind the UBO in the right place (where the per-instance data is).
        // The lifetime of this object is the longest of this RenderPass and all its
        // executors.

        // create a temporary UBO for instancing
        mInstancedUboHandle = BufferObjectSharedHandle{
            driver.createBufferObject(uboSize,
                    BufferObjectBinding::UNIFORM, BufferUsage::STATIC), driver };

        // We also need a descriptor-set to hold the custom UBO.
        // This has the same lifetime as the UBO (see above).

        mInstancedDescriptorSetHandle = DescriptorSetSharedHandle{
            driver.createDescriptorSet(engine.getPerRenderableDescriptorSetLayout().getHandle()),
            driver };

        driver.updateDescriptorSetBuffer(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::OBJECT_UNIFORMS,
                mInstancedUboHandle, 0, sizeof(PerRenderableUib));

        // Instanced draws have no skinning or morphing, but their program may still declare
        // these bindings. Same dummies as FView::mCommonRenderableDescriptorSet.
        FMorphTargetBuffer const* const dummyMtb = engine.getDummyMorphTargetBuffer();
        driver.updateDescriptorSetBuffer(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::BONES_UNIFORMS,
                engine.getDummyUniformBuffer(), 0, sizeof(PerRenderableBoneUib));
        driver.updateDescriptorSetBuffer(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::MORPHING_UNIFORMS,
                engine.getDummyUniformBuffer(), 0, sizeof(PerRenderableMorphingUib));
        driver.updateDescriptorSetTexture(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::MORPH_TARGET_POSITIONS,
                dummyMtb->getPositionsHandle(), {});
        driver.updateDescriptorSetTexture(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::MORPH_TARGET_TANGENTS,
                dummyMtb->getTangentsHandle(), {});
        driver.updateDescriptorSetTexture(mInstancedDescriptorSetHandle,
                +PerRenderableBindingPoints::BONES_INDICES_AND_WEIGHTS,
                engine.getZeroTexture(), {});

        driver.updateBufferObjectUnsynchronized(
                mInstancedUboHandle, std::move(mInstancingStagingBuffer), 0);

        // patch the commands with the descriptor set
        for (Command* const curr : mInstancingDescriptorSetPatch) {
            assert_invariant(curr[0].info.instanceCount > 1);
            assert_invariant(!curr[0].info.dsh);
            curr[0].info.dsh = mInstancedDescriptorSetHandle;
        }
        // The patch list is no longer needed, but this RenderPass outlives the frame's
        // FrameGraph execution. Swap with a temporary to release the heap storage now;
        // clear() or `= {}` (initializer_list assignment) would both retain the capacity.
        std::vector<Command*>{}.swap(mInstancingDescriptorSetPatch);
        assert_invariant(mInstancingStagingBuffer.buffer == nullptr);
    }
}

/* static */
UTILS_ALWAYS_INLINE // This function exists only to make the code more readable. we want it inlined.
inline              // and we don't need it in the compilation unit
void RenderPass::setupColorCommand(Command& cmdDraw, Variant variant, DynamicSpecConstKey const specKey,
        FMaterialInstance const* const UTILS_RESTRICT mi,
        bool const inverseFrontFaces, bool const hasDepthClamp,
        bool const hasFogAsPostProcess) noexcept {

    FMaterial const * const UTILS_RESTRICT ma = mi->getMaterial();
    auto const resolved = ma->getDefinition().resolveProgram(variant, specKey);
    variant = resolved.variant;
    DynamicSpecConstKey dynamicSpecConstKey = resolved.specKey;

    // Below, we evaluate both commands to avoid a branch

    uint64_t keyBlending = cmdDraw.key;
    keyBlending &= ~(PASS_MASK | BLENDING_MASK);
    keyBlending |= uint64_t(Pass::BLENDED);
    keyBlending |= uint64_t(CustomCommand::PASS);

    BlendingMode const blendingMode = ma->getBlendingMode();
    bool const hasScreenSpaceRefraction = ma->getRefractionMode() == RefractionMode::SCREEN_SPACE;
    bool const isBlendingCommand = !hasScreenSpaceRefraction &&
            (blendingMode != BlendingMode::OPAQUE && blendingMode != BlendingMode::MASKED);

    // When fog is applied as a post-process, non-blended commands must be drawn without fog.
    // This must happen before computing the sort key below so that it matches the program
    // actually used (see LocalProgramCache::filterForGetProgram()).
    if (UTILS_UNLIKELY(hasFogAsPostProcess && !isBlendingCommand)) {
        dynamicSpecConstKey.setFog(false);
    }

    RasterState rasterState = mi->getRasterState();

    uint64_t keyDraw = cmdDraw.key;
    keyDraw &= ~(PASS_MASK | BLENDING_MASK | MATERIAL_MASK);
    keyDraw |= uint64_t(hasScreenSpaceRefraction ? Pass::REFRACT : Pass::COLOR);
    keyDraw |= uint64_t(CustomCommand::PASS);
    keyDraw |= mi->getSortingKey(); // already all set-up for direct or'ing
    keyDraw |= makeField(variant.key, MATERIAL_VARIANT_KEY_MASK, MATERIAL_VARIANT_KEY_SHIFT);
    // The fog and shadow receiver specializations are decided per renderable (see
    // generateCommands()), so unlike the per-view specialization constants they must participate
    // in the sort key, otherwise commands using different pipelines would interleave and cause
    // unnecessary pipeline switches.
    keyDraw |= makeField(dynamicSpecConstKey.hasFog(), MATERIAL_FOG_MASK, MATERIAL_FOG_SHIFT);
    keyDraw |= makeField(dynamicSpecConstKey.hasShadowReceiver(),
            MATERIAL_SHADOW_RECEIVER_MASK, MATERIAL_SHADOW_RECEIVER_SHIFT);
    keyDraw |= makeField(rasterState.alphaToCoverage, BLENDING_MASK, BLENDING_SHIFT);

    cmdDraw.key = isBlendingCommand ? keyBlending : keyDraw;
    cmdDraw.info.rasterState = rasterState;

    // for SSR pass, the blending mode of opaques (including MASKED) must be off
    // see Material.cpp.
    const bool blendingMustBeOff = !isBlendingCommand && Variant::isSSRVariant(variant);
    cmdDraw.info.rasterState.blendFunctionSrcAlpha = blendingMustBeOff ?
            BlendFunction::ONE : cmdDraw.info.rasterState.blendFunctionSrcAlpha;
    cmdDraw.info.rasterState.blendFunctionDstAlpha = blendingMustBeOff ?
            BlendFunction::ZERO : cmdDraw.info.rasterState.blendFunctionDstAlpha;

    cmdDraw.info.rasterState.inverseFrontFaces = inverseFrontFaces;
    cmdDraw.info.rasterState.depthClamp = hasDepthClamp;
    cmdDraw.info.materialVariant = variant;
    cmdDraw.info.dynamicSpecConstKey = dynamicSpecConstKey;
    // we keep "RasterState::colorWrite" to the value set by material (could be disabled)
}

/* static */
UTILS_NOINLINE
void RenderPass::generateCommands(CommandTypeFlags commandTypeFlags, Command* const commands,
        FScene::RenderableSoa const& soa, Range<uint32_t> const range,
        Variant const variant, DynamicSpecConstKey const specKey, RenderFlags const renderFlags,
        FScene::VisibleMaskType const visibilityMask,
        float3 const cameraPosition, float3 const cameraForward,
        uint8_t instancedStereoEyeCount) noexcept {

    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    // generateCommands() writes both the draw and depth commands simultaneously such that
    // we go throw the list of renderables just once.
    // (in principle, we could have split this method into two, at the cost of going through
    // the list twice)

    // compute how much maximum storage we need
    // double the color pass for transparent objects that need to render twice
    const bool colorPass  = bool(commandTypeFlags & CommandTypeFlags::COLOR);
    const bool depthPass  = bool(commandTypeFlags & CommandTypeFlags::DEPTH);
    const size_t commandsPerPrimitive = uint32_t(colorPass * 2 + depthPass);
    const size_t offsetBegin = FScene::getPrimitiveCount(soa, range.first) * commandsPerPrimitive;
    const size_t offsetEnd   = FScene::getPrimitiveCount(soa, range.last) * commandsPerPrimitive;
    Command* curr = commands + offsetBegin;
    Command const* const last = commands + offsetEnd;

    /*
     * The switch {} below is to coerce the compiler into generating different versions of
     * "generateCommandsImpl" based on which pass we're processing.
     *
     *  We use a template function (as opposed to just inlining), so that the compiler is
     *  able to generate actual separate versions of generateCommandsImpl<>, which is much
     *  easier to debug and doesn't impact performance (it's just a predicted jump).
     */

    switch (commandTypeFlags & (CommandTypeFlags::COLOR | CommandTypeFlags::DEPTH)) {
        case CommandTypeFlags::COLOR:
            curr = generateCommandsImpl<CommandTypeFlags::COLOR>(commandTypeFlags, curr,
                    soa, range,
                    variant, specKey, renderFlags, visibilityMask, cameraPosition, cameraForward,
                    instancedStereoEyeCount);
            break;
        case CommandTypeFlags::DEPTH:
            curr = generateCommandsImpl<CommandTypeFlags::DEPTH>(commandTypeFlags, curr,
                    soa, range,
                    variant, specKey, renderFlags, visibilityMask, cameraPosition, cameraForward,
                    instancedStereoEyeCount);
            break;
        default:
            // we should never end-up here
            break;
    }

    assert_invariant(curr <= last);

    // commands may have been skipped, cancel all of them.
    while (curr != last) {
        curr->key = uint64_t(Pass::SENTINEL);
        ++curr;
    }
}

/* static */
template<RenderPass::CommandTypeFlags commandTypeFlags>
UTILS_NOINLINE
RenderPass::Command* RenderPass::generateCommandsImpl(CommandTypeFlags extraFlags,
        Command* UTILS_RESTRICT curr,
        FScene::RenderableSoa const& UTILS_RESTRICT soa, Range<uint32_t> range,
        Variant const variant, DynamicSpecConstKey const specKey, RenderFlags renderFlags, FScene::VisibleMaskType visibilityMask,
        float3 cameraPosition, float3 cameraForward, uint8_t instancedStereoEyeCount) noexcept {

    constexpr bool isColorPass  = bool(commandTypeFlags & CommandTypeFlags::COLOR);
    constexpr bool isDepthPass  = bool(commandTypeFlags & CommandTypeFlags::DEPTH);
    static_assert(isColorPass != isDepthPass, "only color or depth pass supported");

    bool const depthContainsShadowCasters =
            bool(extraFlags & CommandTypeFlags::DEPTH_CONTAINS_SHADOW_CASTERS);

    bool const depthFilterAlphaMaskedObjects =
            bool(extraFlags & CommandTypeFlags::DEPTH_FILTER_ALPHA_MASKED_OBJECTS);

    bool const filterTranslucentObjects =
            bool(extraFlags & CommandTypeFlags::FILTER_TRANSLUCENT_OBJECTS);

    bool const isMotionVectorsPass =
            bool(extraFlags & CommandTypeFlags::MOTION_VECTORS);

    bool const motionVectorsReuseDepth =
            bool(extraFlags & CommandTypeFlags::MOTION_VECTORS_REUSE_DEPTH);

    bool const motionVectorsChannelDepthClear =
            bool(extraFlags & CommandTypeFlags::MOTION_VECTORS_CHANNEL_DEPTH_CLEAR);

    bool const hasShadowing =
            renderFlags & HAS_SHADOWING;

    // The motion vectors pass must match the color pass's coverage, so it always uses the regular
    // culling mode.
    bool const useShadowCulling =
            hasShadowing && !isMotionVectorsPass;

    bool const viewInverseFrontFaces =
            renderFlags & HAS_INVERSE_FRONT_FACES;

    bool const hasInstancedStereo =
            renderFlags & IS_INSTANCED_STEREOSCOPIC;

    bool const hasDepthClamp =
            renderFlags & HAS_DEPTH_CLAMP;

    bool const hasFogAsPostProcess =
            renderFlags & HAS_FOG_AS_POSTPROCESS;

    bool const isPickingVariant = Variant::isPickingVariant(variant);
    bool const depthColorWrite = isPickingVariant || Variant::isDepthMomentsVariant(variant);

    float const cameraPositionDotCameraForward = dot(cameraPosition, cameraForward);

    auto const* const UTILS_RESTRICT soaWorldAABBCenter = soa.data<FScene::WORLD_AABB_CENTER>();
    auto const* const UTILS_RESTRICT soaVisibility      = soa.data<FScene::VISIBILITY_STATE>();
    auto const* const UTILS_RESTRICT soaSkinningData    = soa.data<FScene::SKINNING_STATE>();
    auto const* const UTILS_RESTRICT soaPrimitives      = soa.data<FScene::PRIMITIVES>();
    auto const* const UTILS_RESTRICT soaSkinning        = soa.data<FScene::SKINNING_BUFFER>();
    auto const* const UTILS_RESTRICT soaMorphing        = soa.data<FScene::MORPHING_BUFFER>();
    auto const* const UTILS_RESTRICT soaVisibilityMask  = soa.data<FScene::VISIBLE_MASK>();
    auto const* const UTILS_RESTRICT soaInstanceInfo    = soa.data<FScene::INSTANCES>();
    auto const* const UTILS_RESTRICT soaDescriptorSet   = soa.data<FScene::DESCRIPTOR_SET_HANDLE>();

    Command cmd;

    if constexpr (isDepthPass) {
        assert_invariant(Variant::isValidDepthVariant(variant));
        cmd.info.materialVariant = variant;
        cmd.info.rasterState = {};
        cmd.info.rasterState.colorWrite = depthColorWrite;
        cmd.info.rasterState.depthWrite = !motionVectorsReuseDepth;
        cmd.info.rasterState.depthFunc = RasterState::DepthFunc::GE;
        cmd.info.rasterState.alphaToCoverage = false;
        cmd.info.rasterState.depthClamp = hasDepthClamp;
    }

    for (uint32_t i = range.first; i < range.last; ++i) {
        // Check if this renderable passes the visibilityMask.
        if (UTILS_UNLIKELY(!(soaVisibilityMask[i] & visibilityMask))) {
            continue;
        }
        if (motionVectorsReuseDepth && UTILS_LIKELY(!soaVisibility[i].motionMoved)) {
            continue;
        }

        // Signed distance from camera plane to object's center. Positive distances are in front of
        // the camera. Some objects with a center behind the camera can still be visible
        // so their distance will be negative (this happens a lot for the shadow map).

        // Using the center is not very good with large AABBs. Instead, we can try to use
        // the closest point on the bounding sphere instead:
        //      d = soaWorldAABBCenter[i] - cameraPosition;
        //      d -= normalize(d) * length(soaWorldAABB[i].halfExtent);
        // However this doesn't work well at all for large planes.

        // Code below is equivalent to:
        // float3 d = soaWorldAABBCenter[i] - cameraPosition;
        // float distance = dot(d, cameraForward);
        // but saves a couple of instruction, because part of the math is done outside the loop.

        // We negate the distance to the camera in order to create a bit pattern that will
        // be sorted properly, this works because:
        // - positive distances (now negative), will still be sorted by their absolute value
        //   due to float representation.
        // - negative distances (now positive) will be sorted BEFORE everything else, and we
        //   don't care too much about their order (i.e. should objects far behind the camera
        //   be sorted first? -- unclear, and probably irrelevant).
        //   Here, objects close to the camera (but behind) will be drawn first.
        // An alternative that keeps the mathematical ordering is given here:
        //   distanceBits ^= ((int32_t(distanceBits) >> 31) | 0x80000000u);
        float const distance = -(dot(soaWorldAABBCenter[i], cameraForward) - cameraPositionDotCameraForward);
        uint32_t const distanceBits = reinterpret_cast<uint32_t const&>(distance);

        // calculate the per-primitive face winding order inversion
        bool const inverseFrontFaces = viewInverseFrontFaces ^ soaVisibility[i].reversedWindingOrder;
        bool const hasMorphing = soaSkinningData[i].morphType != RenderableManager::Builder::MorphType::NONE;
        bool const hasSkinning = soaSkinningData[i].skinning;
        bool const hasSkinningOrMorphing = hasSkinning || hasMorphing;

        Variant renderableVariant{ variant };
        DynamicSpecConstKey renderableSpecKey{ specKey };

        renderableVariant.setSkinning(hasSkinningOrMorphing);

        FRenderableManager::SkinningBindingInfo const& skinning = soaSkinning[i];
        FRenderableManager::MorphingBindingInfo const& morphing = soaMorphing[i];

        if constexpr (isColorPass) {
            // We can't have SSR and shadowing together by construction.
            assert_invariant(!Variant::isSSRVariant(variant) || !hasShadowing);
            renderableSpecKey.setShadowReceiver(soaVisibility[i].receiveShadows && hasShadowing);
            renderableSpecKey.setFog(specKey.hasFog() && soaVisibility[i].fog);
            cmd.key = uint64_t(Pass::COLOR);
        } else if constexpr (isDepthPass) {
            cmd.key = uint64_t(Pass::DEPTH);
            cmd.key |= uint64_t(CustomCommand::PASS);
            cmd.key |= makeField(distanceBits >> 22u, Z_BUCKET_MASK, Z_BUCKET_SHIFT);
            cmd.info.materialVariant.setSkinning(hasSkinningOrMorphing);
            cmd.info.rasterState.inverseFrontFaces = inverseFrontFaces;
        }

        cmd.key |= makeField(soaVisibility[i].priority, PRIORITY_MASK, PRIORITY_SHIFT);
        cmd.key |= makeField(soaVisibility[i].channel, CHANNEL_MASK, CHANNEL_SHIFT);
        cmd.info.index = soaInstanceInfo[i].buffer ? soaInstanceInfo[i].buffer->getIndex() : i;
        cmd.info.hasHybridInstancing = bool(soaInstanceInfo[i].buffer);
        cmd.info.instanceCount = soaInstanceInfo[i].count;
        cmd.info.hasMorphing = bool(morphing.handle);
        cmd.info.hasSkinning = bool(skinning.handle);

        // soaInstanceInfo[i].count is the number of instances the user has requested, either for
        // manual or hybrid instancing. Instanced stereo multiplies the number of instances by the
        // eye count.
        if (hasInstancedStereo) {
            cmd.info.instanceCount *= instancedStereoEyeCount;
        }

        // soaDescriptorSet[i] is either populated with a common descriptor-set or truly with
        // a per-renderable one, depending on for e.g. skinning/morphing/instancing.
        cmd.info.dsh = soaDescriptorSet[i];

        // always set the skinningOffset, even when skinning is off, this doesn't cost anything.
        cmd.info.skinningOffset = soaSkinning[i].offset * sizeof(PerRenderableBoneUib::BoneData);

        const bool shadowCaster = soaVisibility[i].castShadows & hasShadowing;
        const bool writeDepthForShadowCasters = depthContainsShadowCasters & shadowCaster;
        const bool renderableMoved = isMotionVectorsPass & soaVisibility[i].motionMoved;

        Slice<const FRenderPrimitive> const primitives = soaPrimitives[i];
        /*
         * This is our hot loop. It's written to avoid branches.
         * When modifying this code, always ensure it stays efficient.
         */
        for (auto const& primitive: primitives) {
            FMaterialInstance const* const mi = primitive.getMaterialInstance();
            if (UTILS_UNLIKELY(!mi)) {
                // This can happen because RenderPrimitives can be initialized with
                // a null MaterialInstance. In this case, skip the primitive.
                if constexpr (isColorPass) {
                    curr->key = uint64_t(Pass::SENTINEL);
                    ++curr;
                }
                curr->key = uint64_t(Pass::SENTINEL);
                ++curr;
                continue;
            }

            // TODO: we should disable the SKN variant if this primitive doesn't have either
            //       skinning or morphing.

            FMaterial const* const ma = mi->getMaterial();
            cmd.info.mi = mi;
            cmd.info.rph = primitive.getHwHandle();
            cmd.info.vbih = primitive.getVertexBufferInfoHandle();
            cmd.info.offset = primitive.getOffset();
            cmd.info.count = primitive.getCount();
            cmd.info.type = primitive.getPrimitiveType();
            cmd.info.isIndexed = primitive.isIndexed();
            cmd.info.hasInstancedMaterial = ma->isInstanced();
            cmd.info.morphingOffset = primitive.getMorphingBufferOffset();
// FIXME: morphtarget buffer
//            cmd.info.morphTargetBuffer = morphing.morphTargetBuffer ?
//                    morphing.morphTargetBuffer->getHwHandle() : SamplerGroupHandle{};

            if constexpr (isColorPass) {
                setupColorCommand(cmd, renderableVariant, renderableSpecKey, mi,
                        inverseFrontFaces, hasDepthClamp, hasFogAsPostProcess);
                const bool blendPass = Pass(cmd.key & PASS_MASK) == Pass::BLENDED;
                if (blendPass) {
                    // TODO: at least for transparent objects, AABB should be per primitive
                    //       but that would break the "local" blend-order, which relies on
                    //       all primitives having the same Z
                    // blend pass:
                    //   This will sort back-to-front for blended, and honor explicit ordering
                    //   for a given Z value, or globally.
                    cmd.key &= ~BLEND_ORDER_MASK;
                    cmd.key &= ~BLEND_DISTANCE_MASK;
                    // write the distance
                    cmd.key |= makeField(~distanceBits,
                            BLEND_DISTANCE_MASK, BLEND_DISTANCE_SHIFT);
                    // clear the distance if global ordering is enabled
                    cmd.key &= ~select(primitive.isGlobalBlendOrderEnabled(),
                            BLEND_DISTANCE_MASK);
                    // write blend order
                    cmd.key |= makeField(primitive.getBlendOrder(),
                            BLEND_ORDER_MASK, BLEND_ORDER_SHIFT);


                    const TransparencyMode mode = mi->getTransparencyMode();

                    // handle transparent objects, two techniques:
                    //
                    //   - TWO_PASSES_ONE_SIDE: draw the front faces in the depth buffer then
                    //     front faces with depth test in the color buffer.
                    //     In this mode we actually do not change the user's culling mode
                    //
                    //   - TWO_PASSES_TWO_SIDES: draw back faces first,
                    //     then front faces, both in the color buffer.
                    //     In this mode, we override the user's culling mode.

                    // TWO_PASSES_TWO_SIDES: this command will be issued 2nd, draw front faces
                    cmd.info.rasterState.culling =
                            (mode == TransparencyMode::TWO_PASSES_TWO_SIDES) ?
                            CullingMode::BACK : cmd.info.rasterState.culling;

                    uint64_t key = cmd.key;

                    // draw this command AFTER THE NEXT ONE
                    key |= makeField(1, BLEND_TWO_PASS_MASK, BLEND_TWO_PASS_SHIFT);

                    // correct for TransparencyMode::DEFAULT -- i.e. cancel the command
                    key |= select(mode == TransparencyMode::DEFAULT);

                    // cancel command if asked to filter translucent objects
                    key |= select(filterTranslucentObjects);

                    // cancel command if both front and back faces are culled
                    key |= select(mi->getCullingMode() == CullingMode::FRONT_AND_BACK);

                    *curr = cmd;
                    curr->key = key;
                    ++curr;

                    // TWO_PASSES_TWO_SIDES: this command will be issued first, draw back sides (i.e. cull front)
                    cmd.info.rasterState.culling =
                            (mode == TransparencyMode::TWO_PASSES_TWO_SIDES) ?
                            CullingMode::FRONT : cmd.info.rasterState.culling;

                    // TWO_PASSES_ONE_SIDE: this command will be issued first, draw (back side) in depth buffer only
                    cmd.info.rasterState.depthWrite |=  select(mode == TransparencyMode::TWO_PASSES_ONE_SIDE);
                    cmd.info.rasterState.colorWrite &= ~select(mode == TransparencyMode::TWO_PASSES_ONE_SIDE);
                    cmd.info.rasterState.depthFunc =
                            (mode == TransparencyMode::TWO_PASSES_ONE_SIDE) ?
                            SamplerCompareFunc::GE : cmd.info.rasterState.depthFunc;
                } else {
                    // color pass:
                    // This will bucket objects by Z, front-to-back and then sort by material
                    // in each buckets. We use the top 10 bits of the distance, which
                    // bucketizes the depth by its log2 and in 4 linear chunks in each bucket.
                    cmd.key &= ~Z_BUCKET_MASK;
                    cmd.key |= makeField(distanceBits >> 22u, Z_BUCKET_MASK, Z_BUCKET_SHIFT);
                }

                *curr = cmd;
                // cancel command if both front and back faces are culled
                curr->key |= select(mi->getCullingMode() == CullingMode::FRONT_AND_BACK);

            } else if constexpr (isDepthPass) {
                const CullingMode cullingMode = useShadowCulling ?
                        mi->getShadowCullingMode() : mi->getCullingMode();
                const RasterState rs = ma->getRasterState();
                const TransparencyMode mode = mi->getTransparencyMode();
                const BlendingMode blendingMode = ma->getBlendingMode();
                const bool translucent = (blendingMode != BlendingMode::OPAQUE
                        && blendingMode != BlendingMode::MASKED);

                // FIXME: should writeDepthForShadowCasters take precedence over mi->getDepthWrite()?
                bool const depthWrite =
                        (1 // only keep bit 0
                                & (mi->isDepthWriteEnabled() |
                                          (mode == TransparencyMode::TWO_PASSES_ONE_SIDE) |
                                          isPickingVariant) &
                                !(depthFilterAlphaMaskedObjects & rs.alphaToCoverage)) |
                        writeDepthForShadowCasters;
                cmd.info.rasterState.depthWrite = depthWrite & !motionVectorsReuseDepth;

                // In the motion vectors pass, primitives of renderables that moved write their
                // motion vectors with the MOT variant; when the pass has its own depth buffer, all
                // others only write depth, as occluders (including materials without a MOT
                // variant). When a channel clears the depth buffer mid-pass, static renderables
                // with a MOT variant also write their (zero) motion vectors to overwrite any
                // previous channel's motion vectors.
                bool const mot = isMotionVectorsPass &&
                        ((renderableMoved | motionVectorsChannelDepthClear) &
                         ma->hasMotionVectorsVariant());
                // MOT is (MNT | PCK), and PCK is the picking bit: setting the MOT bits to false
                // outside of the motion vectors pass would also clear the picking bit (and the
                // VSM one), silently turning a picking command into a plain depth command that
                // writes no color, so the picking buffer would never be filled.
                if (isMotionVectorsPass) {
                    cmd.info.materialVariant.setMotionVectors(mot);
                }

                // The specialization depends on the material, like in setupColorCommand().
                // Materials never change a depth variant.
                auto const resolved = ma->getDefinition().resolveProgram(
                        cmd.info.materialVariant, renderableSpecKey);
                assert_invariant(resolved.variant == cmd.info.materialVariant);
                cmd.info.dynamicSpecConstKey = resolved.specKey;

                cmd.info.rasterState.colorWrite = depthColorWrite | mot;
                cmd.info.rasterState.culling = cullingMode;

                cmd.key &= ~MATERIAL_MASK;
                cmd.key |= mi->getSortingKey(); // already all set-up for direct or'ing
                cmd.key |= makeField(cmd.info.materialVariant.key,
                        MATERIAL_VARIANT_KEY_MASK, MATERIAL_VARIANT_KEY_SHIFT);

                *curr = cmd;
                // cancel command if both front and back faces are culled, if asked to filter
                // translucent objects, or (in the motion vectors pass) if it doesn't write depth in
                // the color pass or (when reusing depth) has no motion vectors variant
                curr->key |= select((cullingMode == CullingMode::FRONT_AND_BACK) |
                        (filterTranslucentObjects & translucent) |
                        (isMotionVectorsPass & !depthWrite) |
                        (motionVectorsReuseDepth & !mot));
                // in the motion vectors pass, when static occluders are drawn, draw moving
                // primitives after all static ones, across channels unless a channel clears the
                // depth buffer (see the key layout). This is applied to curr->key because cmd.key
                // accumulates bits across the primitives of a renderable.
                curr->key |= select(!motionVectorsReuseDepth & renderableMoved &
                        ma->hasMotionVectorsVariant(),
                        (motionVectorsChannelDepthClear ? CommandKey(0) : CHANNEL_MASK) |
                        BLENDING_MASK);
            }

            ++curr;
        }
    }
    return curr;
}

void RenderPass::updateSummedPrimitiveCounts(
        FScene::RenderableSoa& renderableData, Range<uint32_t> vr) noexcept {
    auto const* const UTILS_RESTRICT primitives = renderableData.data<FScene::PRIMITIVES>();
    uint32_t* const UTILS_RESTRICT summedPrimitiveCount = renderableData.data<FScene::SUMMED_PRIMITIVE_COUNT>();
    uint32_t count = 0;
    for (uint32_t const i : vr) {
        summedPrimitiveCount[i] = count;
        count += primitives[i].size();
    }
    // we're guaranteed to have enough space at the end of vr
    summedPrimitiveCount[vr.last] = count;
}

// ------------------------------------------------------------------------------------------------

void RenderPass::Executor::overridePolygonOffset(PolygonOffset const* polygonOffset) noexcept {
    if ((mPolygonOffsetOverride = (polygonOffset != nullptr))) { // NOLINT(*-assignment-in-if-condition)
        mPolygonOffset = *polygonOffset;
    }
}

void RenderPass::Executor::overrideScissor(backend::Viewport const& scissor) noexcept {
    mScissorOverride = true;
    mScissor = scissor;
}

void RenderPass::Executor::execute(FEngine const& engine, DriverApi& driver) const noexcept {
    execute(engine, driver, mCommands.begin(), mCommands.end());
}

UTILS_NOINLINE // no need to be inlined
backend::Viewport RenderPass::Executor::applyScissorViewport(
        backend::Viewport const& scissorViewport, backend::Viewport const& scissor) noexcept {
    // scissor is set, we need to apply the offset/clip
    // clang vectorizes this!
    constexpr int64_t maxvali = std::numeric_limits<int32_t>::max();

    // we do all the offsetting/clipping math in 64 bits below to avoid overflows
    struct {
        int64_t l;
        int64_t b;
        int64_t r;
        int64_t t;
    } svp, s;

    // convert scissorViewport to {left,bottom,right,top} format
    svp.l = scissorViewport.left;
    svp.b = scissorViewport.bottom;
    svp.r = svp.l + scissorViewport.width;
    svp.t = svp.b + scissorViewport.height;

    // convert scissor to {left,bottom,right,top} format and offset by scissorViewport's left,bottom
    s.l = svp.l + scissor.left;
    s.b = svp.b + scissor.bottom;
    s.r = s.l + scissor.width;
    s.t = s.b + scissor.height;

    // clip to the scissorViewport
    s.l = std::max(s.l, svp.l);
    s.b = std::max(s.b, svp.b);
    s.r = std::min(s.r, svp.r);
    s.t = std::min(s.t, svp.t);

    // clip to positive int32_t
    s.l = std::max(s.l, int64_t(0));
    s.b = std::max(s.b, int64_t(0));
    s.r = std::min(s.r, maxvali);
    s.t = std::min(s.t, maxvali);

    // If scissor and scissorViewport do not intersect, the result is an empty scissor.
    s.r = std::max(s.l, s.r);
    s.t = std::max(s.b, s.t);

    assert_invariant(s.r >= s.l && s.t >= s.b);

    // convert back to Viewport format
    return { int32_t(s.l), int32_t(s.b), uint32_t(s.r - s.l), uint32_t(s.t - s.b) };
}

UTILS_NOINLINE // no need to be inlined
void RenderPass::Executor::execute(FEngine const& engine, DriverApi& driver,
        Command const* first, Command const* last) const noexcept {

    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    FILAMENT_TRACING_CONTEXT(FILAMENT_TRACING_CATEGORY_FILAMENT);

    size_t const capacity = engine.getMinCommandBufferSize();
    CircularBuffer const& circularBuffer = driver.getCircularBuffer();

    // b/479079631: Log the number of commands in this render pass.
    size_t const commandCount = last - first;
    if (Platform* platform = engine.getPlatform(); platform->hasDebugUpdateStatFunc()) {
        platform->debugUpdateStat("filament.renderer.render_pass.command_count", commandCount);
    }

    if (first != last) {
        FILAMENT_TRACING_VALUE(FILAMENT_TRACING_CATEGORY_FILAMENT, "commandCount", last - first);

        // The scissor rectangle is associated to a render pass, so the tracking can be local.
        backend::Viewport currentScissor{ 0, 0, INT32_MAX, INT32_MAX };
        bool const hasScissorOverride = mScissorOverride;
        bool const hasScissorViewport = mHasScissorViewport;
        if (UTILS_UNLIKELY(hasScissorViewport || hasScissorOverride)) {
            // we should never have both an override and scissor-viewport
            assert_invariant(!hasScissorViewport || !hasScissorOverride);
            currentScissor = mScissor;
            driver.scissor(mScissor);
        }

        // If we have a mColorPassDescriptorSet, we need to use its idea of "VSM" to select
        // the descriptor set layout. Materials always offer both.
        // If we don't have a mColorPassDescriptorSet, it doesn't matter because the layout
        // are chosen via the variant only.
        bool const useVsmDescriptorSetLayout =
                mColorPassDescriptorSet ? mColorPassDescriptorSet->isVSM() : false;

        bool const polygonOffsetOverride = mPolygonOffsetOverride;
        PipelineState pipeline{
                // initialize with polygon offset override
                .polygonOffset = mPolygonOffset,
        };

        pipeline.pipelineLayout.setLayout[+DescriptorSetBindingPoints::PER_RENDERABLE] =
                engine.getPerRenderableDescriptorSetLayout().getHandle();

        PipelineState currentPipeline{};
        Handle<HwRenderPrimitive> currentPrimitiveHandle{};

        FMaterialInstance const* UTILS_RESTRICT mi = nullptr;
        FMaterial const* UTILS_RESTRICT ma = nullptr;
        auto const* UTILS_RESTRICT pCustomCommands = mCustomCommands.data();

        // Maximum space occupied in the CircularBuffer by a single `Command`. This must be
        // reevaluated when the inner loop below adds DriverApi commands or when we change the
        // CommandStream protocol. Currently, the maximum is 272 bytes.
        // The batch size is calculated by adding the size of all commands that can possibly be
        // emitted per draw call:
        constexpr size_t maxCommandSizeInBytes =
                sizeof(COMMAND_TYPE(scissor)) +
                sizeof(COMMAND_TYPE(bindDescriptorSet)) +
                sizeof(COMMAND_TYPE(bindDescriptorSet)) + backend::CustomCommand::align(sizeof(NoopCommand) + 4) +
                sizeof(COMMAND_TYPE(bindPipeline)) +
                sizeof(COMMAND_TYPE(bindRenderPrimitive)) +
                sizeof(COMMAND_TYPE(bindDescriptorSet)) + backend::CustomCommand::align(sizeof(NoopCommand) + 8) +
                sizeof(COMMAND_TYPE(setPushConstant)) +
                sizeof(COMMAND_TYPE(draw2));

        // Add 20% margin for safety
        constexpr size_t safeCommandSizeInBytes = maxCommandSizeInBytes + (maxCommandSizeInBytes / 5);

        // Number of Commands that can be issued and guaranteed to fit in the current
        // CircularBuffer allocation. With a 2 MiB buffer (the default) a batch is
        // 6432 commands (i.e. draw calls).
        size_t const batchCommandCount = capacity / safeCommandSizeInBytes;
        while(first != last) {
            Command const* const batchLast = std::min(first + batchCommandCount, last);

            // actual number of commands we need to write (can be smaller than batchCommandCount)
            size_t const commandCount = batchLast - first;
            size_t const commandSizeInBytes = commandCount * safeCommandSizeInBytes;

            // check we have enough capacity to write these commandCount commands, if not,
            // request a new CircularBuffer allocation of `capacity` bytes.
            if (UTILS_UNLIKELY(circularBuffer.getUsed() + commandSizeInBytes > capacity)) {
                // FIXME: eventually we can't flush here because this will be a secondary
                //        command buffer. We will need another solution for overflows.
                const_cast<FEngine&>(engine).flush();
            }

            first--;
            while (++first != batchLast) {
                assert_invariant(first->key != uint64_t(Pass::SENTINEL));

                /*
                 * Be careful when changing code below, this is the hot inner-loop
                 */

                if (UTILS_UNLIKELY((first->key & CUSTOM_MASK) != uint64_t(CustomCommand::PASS))) {
                    mi = nullptr; // custom command could change the currently bound MaterialInstance
                    uint32_t const index = (first->key & CUSTOM_INDEX_MASK) >> CUSTOM_INDEX_SHIFT;
                    assert_invariant(index < mCustomCommands.size());
                    pCustomCommands[index]();
                    currentPipeline = {};
                    currentPrimitiveHandle = {};
                    currentScissor = {};
                    if (UTILS_UNLIKELY(hasScissorOverride)) {
                        currentScissor = mScissor;
                        driver.scissor(mScissor);
                    }
                    continue;
                }

                // primitiveHandle may be invalid if no geometry was set on the renderable.
                if (UTILS_UNLIKELY(!first->info.rph)) {
                    continue;
                }

                // per-renderable uniform
                PrimitiveInfo const info = first->info;
                pipeline.rasterState = info.rasterState;
                pipeline.vertexBufferInfo = info.vbih;
                pipeline.primitiveType = info.type;
                assert_invariant(pipeline.vertexBufferInfo);

                if (UTILS_UNLIKELY(mi != info.mi)) {
                    // this is always taken the first time
                    assert_invariant(info.mi);

                    mi = info.mi;
                    ma = mi->getMaterial();

                    // if we have the scissor override, the material instance and scissor-viewport
                    // are ignored (typically used for shadow maps).
                    if (!hasScissorOverride) {
                        // apply the MaterialInstance scissor
                        backend::Viewport scissor = mi->getScissor();
                        if (hasScissorViewport) {
                            // apply the scissor viewport if any
                            scissor = applyScissorViewport(mScissor, scissor);
                        }
                        if (scissor != currentScissor) {
                            currentScissor = scissor;
                            driver.scissor(scissor);
                        }
                    }

                    if (UTILS_LIKELY(!polygonOffsetOverride)) {
                        pipeline.polygonOffset = mi->getPolygonOffset();
                    }
                    pipeline.stencilState = mi->getStencilState();

                    // Each material has its own version of the per-view descriptor-set layout,
                    // because it depends on the material features (e.g. lit/unlit)
                    // TODO: QUESTION: are
                    //      Variant::isValidDepthVariant(info.materialVariant) and
                    //      Variant::isSSRVariant(info.materialVariant)
                    //      constant? If so we could precompute ma->getPerViewDescriptorSetLayout()
                    pipeline.pipelineLayout.setLayout[+DescriptorSetBindingPoints::PER_VIEW] =
                            ma->getPerViewDescriptorSetLayout(info.materialVariant,
                                    useVsmDescriptorSetLayout).getHandle();

                    // Each material has a per-material descriptor-set layout which encodes the
                    // material's parameters (ubo and samplers)
                    pipeline.pipelineLayout.setLayout[+DescriptorSetBindingPoints::PER_MATERIAL] =
                            ma->getDescriptorSetLayout(info.materialVariant).getHandle();

                    // If we have a ColorPassDescriptorSet we use it to bind the per-view
                    // descriptor-set (ideally only if it changed).
                    // If we don't, it means the descriptor-set is already bound and the layout we
                    // got from the material above should match. This is the case for situations
                    // where we have a known per-view descriptor-set layout,
                    // e.g.: postfx, shadow-maps, ssr and structure passes.
                    if (mColorPassDescriptorSet) {
                        if (UTILS_UNLIKELY(ma->getMaterialDomain() == MaterialDomain::POST_PROCESS)) {
                            // It is possible to get a post-process material here (even though it's
                            // not technically a public API yet, it is used by the IBLPrefilterLibrary.
                            // Ideally we would have a more formal compute API). In this case, we need
                            // to set the post-process descriptor-set.
                            engine.getPostProcessManager().bindPostProcessDescriptorSet(driver);
                        } else {
                            // We have a ColorPassDescriptorSet, we need to go through it for binding
                            // the per-view descriptor-set because its layout can change based on the
                            // material.
                            mColorPassDescriptorSet->bind(driver, ma->getPerViewLayoutIndex());
                        }
                    } else {
                        // if we're here it means the per-view descriptor set is constant and
                        // already set. This will be the case for postfx, ssr, structure and
                        // shadow passes. All these passes use a static descriptor set layout
                        // (albeit potentially different for each pass). In particular the
                        // per-view UBO must be compatible for all material domains.
                        // This is the case by construction for postfx, ssr. However, shadows
                        // and structure have their own UBO, but it's content is (must be)
                        // compatible with POST_PROCESS and COMPUTE materials.
                    }

                    // Each MaterialInstance has its own descriptor set. This binds it.
                    mi->use(driver, info.materialVariant);
                }

                pipeline.program = mi->getProgram(info.materialVariant, info.dynamicSpecConstKey);

                if (UTILS_UNLIKELY(memcmp(&pipeline, &currentPipeline, sizeof(PipelineState)) != 0)) {
                    currentPipeline = pipeline;
                    driver.bindPipeline(pipeline);
                }

                if (UTILS_UNLIKELY(info.rph != currentPrimitiveHandle)) {
                    currentPrimitiveHandle = info.rph;
                    driver.bindRenderPrimitive(info.rph);
                }

                // Bind per-renderable uniform block. There is no need to attempt to skip this command
                // because the backends already do this.
                uint32_t const offset = info.index * sizeof(PerRenderableData);

                assert_invariant(info.dsh);
                driver.bindDescriptorSet(info.dsh,
                        +DescriptorSetBindingPoints::PER_RENDERABLE,
                        {{ offset, info.skinningOffset }, driver});

                // Both skinning and morphing share Variant::SKINNING_OR_MORPHING, whose vertex shader
                // declares pushConstants.morphingBufferOffset; WebGPU requires immediate data to
                // be populated whenever the bound shader variant references it.
                if (UTILS_UNLIKELY(info.materialVariant.hasSkinningOrMorphing())) {
                    driver.setPushConstant(ShaderStage::VERTEX,
                            +PushConstantIds::MORPHING_BUFFER_OFFSET, int32_t(info.morphingOffset));
                }

                if (UTILS_LIKELY(info.isIndexed)) {
                    // For indexed draws, offset/count carry indexOffset/indexCount.
                    driver.draw2(info.offset, info.count, info.instanceCount);
                } else {
                    // For non-indexed draws, offset/count carry vertexOffset/vertexCount.
                    driver.drawArrays(info.offset, info.count, info.instanceCount);
                }
            }
        }

        // If the remaining space is less than half the capacity, we flush right away to
        // allow some headroom for commands that might come later.
        if (UTILS_UNLIKELY(circularBuffer.getUsed() > capacity / 2)) {
            // FIXME: eventually we can't flush here because this will be a secondary
            //        command buffer.
            const_cast<FEngine&>(engine).flush();
        }
    }
}

// ------------------------------------------------------------------------------------------------

RenderPass::Executor::Executor(RenderPass const& pass, Command const* b, Command const* e) noexcept
        : mCommands(b, e),
          mCustomCommands(pass.mCustomCommands.data(), pass.mCustomCommands.size()),
          mInstancedUboHandle(pass.mInstancedUboHandle),
          mInstancedDescriptorSetHandle(pass.mInstancedDescriptorSetHandle),
          mColorPassDescriptorSet(pass.mColorPassDescriptorSet),
          mScissor(pass.mScissorViewport),
          mPolygonOffsetOverride(false),
          mScissorOverride(false) {
    mHasScissorViewport = mScissor != backend::Viewport{ 0, 0, INT32_MAX, INT32_MAX };
    assert_invariant(b >= pass.begin());
    assert_invariant(e <= pass.end());
    assert_invariant(pass.isFinalized());
}

RenderPass::Executor::Executor() noexcept
        : mPolygonOffsetOverride(false),
          mScissorOverride(false),
          mHasScissorViewport(false) {
}

RenderPass::Executor::Executor(Executor&& rhs) noexcept = default;

RenderPass::Executor& RenderPass::Executor::operator=(Executor&& rhs) noexcept = default;

// this destructor is actually heavy because it inlines ~vector<>
RenderPass::Executor::~Executor() noexcept = default;

} // namespace filament
