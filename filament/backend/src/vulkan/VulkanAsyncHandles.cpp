/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "VulkanAsyncHandles.h"

#include "VulkanConstants.h"
#include "VulkanContext.h"
#include "VulkanFencePool.h"

#include "vulkan/utils/Spirv.h"

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#if defined(Bool)
// X11/Xlib.h (pulled in via BlueVK.h / vulkan.h on Linux Xlib builds) defines `Bool` as `int`,
// colliding with filair::TypeKind::Bool and filair::ConstKind::Bool in <filair/Format.h>.
#undef Bool
#endif

#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
#include <filair/Reader.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
#include <filair/Rehydrate.h>
#endif

#include <private/utils/Tracing.h>

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/ostream.h>
#include <utils/Panic.h>
#include <utils/sstream.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <variant>
#include <vector>

using namespace bluevk;

namespace filament::backend {

namespace {

inline VkShaderStageFlags getVkStage(backend::ShaderStage stage) {
    switch(stage) {
        case backend::ShaderStage::VERTEX:
            return VK_SHADER_STAGE_VERTEX_BIT;
        case backend::ShaderStage::FRAGMENT:
            return VK_SHADER_STAGE_FRAGMENT_BIT;
        case backend::ShaderStage::COMPUTE:
            PANIC_POSTCONDITION("Unsupported stage");
    }
}

} // namespace

PushConstantDescription::PushConstantDescription(backend::Program const& program) {
    mRangeCount = 0;
    uint32_t offset = 0;

    // The range is laid out so that the vertex constants are defined as the first set of bytes,
    // followed by fragment and compute. This means we need to keep track of the offset for each
    // stage. We do the bookeeping in mDescriptions.
    for (auto stage: { ShaderStage::VERTEX, ShaderStage::FRAGMENT, ShaderStage::COMPUTE }) {
        auto const& constants = program.getPushConstants(stage);
        if (constants.empty()) {
            continue;
        }

        auto& description = mDescriptions[(uint8_t) stage];
        // We store the type of the constant for type-checking when writing.
        description.types.reserve(constants.size());
        std::for_each(constants.cbegin(), constants.cend(),
                [&description](Program::PushConstant t) { description.types.push_back(t.type); });

        uint32_t const constantsSize = (uint32_t) constants.size() * ENTRY_SIZE;
        mRanges[mRangeCount++] = {
            .stageFlags = getVkStage(stage),
            .offset = offset,
            .size = constantsSize,
        };
        description.offset = offset;
        offset += constantsSize;
    }
}

void PushConstantDescription::write(VkCommandBuffer cmdbuf, VkPipelineLayout layout,
        backend::ShaderStage stage, uint8_t index, backend::PushConstantVariant const& value) {

    uint32_t binaryValue = 0;
    auto const& description = mDescriptions[(uint8_t) stage];
    UTILS_UNUSED_IN_RELEASE auto const& types = description.types;
    uint32_t const offset = description.offset;

    if (std::holds_alternative<bool>(value)) {
        assert_invariant(types[index] == ConstantType::BOOL);
        bool const bval = std::get<bool>(value);
        binaryValue = static_cast<uint32_t const>(bval ? VK_TRUE : VK_FALSE);
    } else if (std::holds_alternative<float>(value)) {
        assert_invariant(types[index] == ConstantType::FLOAT);
        float const fval = std::get<float>(value);
        binaryValue = *reinterpret_cast<uint32_t const*>(&fval);
    } else {
        assert_invariant(types[index] == ConstantType::INT);
        int const ival = std::get<int>(value);
        binaryValue = *reinterpret_cast<uint32_t const*>(&ival);
    }

    vkCmdPushConstants(cmdbuf, layout, getVkStage(stage), offset + index * ENTRY_SIZE, ENTRY_SIZE,
            &binaryValue);
}

VulkanProgram::VulkanProgram(VulkanContext const& context, VkDevice device,
        Program const& builder) noexcept
        : HwProgram(builder.getName()),
          mInfo(new(std::nothrow) PipelineInfo(builder)),
          mDevice(device) {

    utils::io::sstream ss;
    ss << builder;
    programString = utils::CString(ss.c_str());

    Program::ShaderSource const& blobs = builder.getShadersSource();
    Program::ShaderIrSources const& irSources = builder.getShadersIr();
    auto& modules = mInfo->shaders;
    auto const& specializationConstants = builder.getSpecializationConstants();
    std::vector<uint32_t> shader;

    static_assert(static_cast<ShaderStage>(0) == ShaderStage::VERTEX &&
            static_cast<ShaderStage>(1) == ShaderStage::FRAGMENT &&
            MAX_SHADER_MODULES == 2);

#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
    bool uirOptsPrepared = false;
    filair::RehydrateOptions uirOpts{};
    filair::SpecConstOverride stackOverrides[64]{};
    std::vector<filair::SpecConstOverride> heapOverrides;
    auto const prepareUirOpts = [&]() {
        if (uirOptsPrepared) {
            return;
        }
        uirOptsPrepared = true;
        uirOpts.specMode = filair::SpecConstMode::FOLD_AND_PRUNE;

        // Must match ReservedSpecializationConstants::CONFIG_POWER_VR_SHADER_WORKAROUNDS in
        // EngineEnums.h (backend cannot depend on filabridge).
        constexpr size_t CONFIG_POWER_VR_SHADER_WORKAROUNDS = 5;
        bool specConstPowerVr = false;
        if (specializationConstants.size() > CONFIG_POWER_VR_SHADER_WORKAROUNDS) {
            if (auto const* b = std::get_if<bool>(
                    &specializationConstants[CONFIG_POWER_VR_SHADER_WORKAROUNDS])) {
                specConstPowerVr = *b;
            }
        }
        uirOpts.workaroundPowerVr =
                (context.getPhysicalDeviceVendorId() == 0x1010u) || specConstPowerVr;

        size_t const overrideCount = std::min<size_t>(specializationConstants.size(),
                size_t(std::numeric_limits<uint16_t>::max()) + 1u);
        filair::SpecConstOverride* overridesPtr = stackOverrides;
        if (overrideCount > 64u) {
            heapOverrides.resize(overrideCount);
            overridesPtr = heapOverrides.data();
        }
        for (size_t id = 0; id < overrideCount; id++) {
            overridesPtr[id].specId = static_cast<uint16_t>(id);
            overridesPtr[id].value = std::visit(
                    [](auto v) -> filair::SpecConstValue { return v; },
                    specializationConstants[id]);
        }
        uirOpts.specOverrides = overrideCount > 0u ? overridesPtr : nullptr;
        uirOpts.specOverrideCount = overrideCount;
    };
#endif

    for (size_t i = 0; i < MAX_SHADER_MODULES; i++) {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
        struct SpirvScratchGuard {
            std::vector<uint32_t>* buf = nullptr;
            ~SpirvScratchGuard() noexcept {
                if (buf != nullptr) {
                    if (buf->capacity() > 65536u) {
                        std::vector<uint32_t>().swap(*buf);
                    } else {
                        buf->clear();
                    }
                }
            }
        } spirvScratchGuard;
#endif
        uint32_t const* data = nullptr;
        size_t dataSize = 0;

        if (irSources[i]) {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && defined(FILAIR_ENABLE_SPIRV)
            prepareUirOpts();
            static thread_local std::vector<uint32_t> sSpirvOut;
            spirvScratchGuard.buf = &sSpirvOut;
            auto const& ir = irSources[i];
            bool ok = false;
            if (UTILS_LIKELY(ir.package->valid() &&
                    ir.entryIndex < ir.package->entryCount())) {
                { // scope for systrace/Perfetto (avoids ___tracer shadowing)
                    FILAMENT_TRACING_NAME(
                            FILAMENT_TRACING_CATEGORY_FILAMENT, "filair::rehydrateSpirv");
                    ok = filair::rehydrateSpirv(*ir.package, ir.entryIndex, uirOpts, sSpirvOut);
                }
            }
            FILAMENT_CHECK_POSTCONDITION(ok && !sSpirvOut.empty())
                    << "Unable to rehydrate UIR SPIR-V for "
                    << builder.getName().c_str_safe() << " stage=" << i;
            data = sSpirvOut.data();
            dataSize = sSpirvOut.size() * sizeof(uint32_t);
#else
            FILAMENT_CHECK_POSTCONDITION(false)
                    << "UIR SPIR-V rehydration is disabled for "
                    << builder.getName().c_str_safe() << " stage=" << i;
#endif
        } else {
            Program::ShaderBlob const& blob = blobs[i];
            data = reinterpret_cast<uint32_t const*>(blob.data());
            dataSize = blob.size();

            if (!specializationConstants.empty()) {
                fvkutils::workaroundSpecConstant(blob, specializationConstants, shader);
                data = shader.data();
                dataSize = shader.size() * sizeof(uint32_t);
            }
        }

        VkShaderModule& module = modules[i];
        VkShaderModuleCreateInfo moduleInfo = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = dataSize,
            .pCode = data,
        };
        VkResult result = vkCreateShaderModule(mDevice, &moduleInfo, VKALLOC, &module);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Unable to create shader module."
                << " error=" << static_cast<int32_t>(result);

        if (context.isDebugUtilsNamesEnabled()) {
            utils::CString name{ builder.getName().c_str(), builder.getName().size() };
            switch (static_cast<ShaderStage>(i)) {
                case ShaderStage::VERTEX:
                    name += "_vs";
                    break;
                case ShaderStage::FRAGMENT:
                    name += "_fs";
                    break;
                default:
                    PANIC_POSTCONDITION("Unexpected stage");
                    break;
            }
            context.getDebugUtils().setName(VK_OBJECT_TYPE_SHADER_MODULE,
                    reinterpret_cast<uint64_t>(module), name.c_str());
        }
    }

#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
    FVK_LOGD << "Created VulkanProgram " << builder << ", shaders = (" << modules[0]
             << ", " << modules[1] << ")";
#endif
}

VulkanProgram::~VulkanProgram() {
    for (auto shader: mInfo->shaders) {
        vkDestroyShaderModule(mDevice, shader, VKALLOC);
    }
    delete mInfo;
}

void VulkanProgram::flushPushConstants(VkPipelineLayout layout) {
    // At this point, we really ought to have a VkPipelineLayout.
    assert_invariant(layout != VK_NULL_HANDLE);
    for (const auto& c : mQueuedPushConstants) {
        mInfo->pushConstantDescription.write(c.cmdbuf, layout, c.stage, c.index, c.value);
    }
    mQueuedPushConstants.clear();
}

VulkanCmdFence::VulkanCmdFence(VkFence fence, std::function<void(VkFence)> recycleFn)
    : mFence(fence), mRecycleFn(recycleFn) {
}

VulkanCmdFence::~VulkanCmdFence() {
    if (mRecycleFn != nullptr) {
        mRecycleFn(mFence);
    }
}

std::shared_ptr<VulkanCmdFence> VulkanCmdFence::completed() noexcept {
    auto cmdFence = std::make_shared<VulkanCmdFence>(VK_NULL_HANDLE);
    cmdFence->mStatus = VK_SUCCESS;
    return cmdFence;
}

void VulkanCmdFence::refreshStatus(VkDevice device) {
    if (mFence != VK_NULL_HANDLE) {
        VkResult const status = vkGetFenceStatus(device, mFence);
        if (status == VK_SUCCESS) {
            setStatus(status);
        } else if (status < 0) {
            fail(status);
        }
    }
}

FenceStatus VulkanCmdFence::wait(VkDevice device, uint64_t const timeout,
    std::chrono::steady_clock::time_point const until) {
    {
        // Hold the fence until we've determined we've checked the status, and
        // want to wait on the fence.
        std::shared_lock rl(mLock);

        // If the vulkan fence has not been submitted yet, we need to wait for that before we
        // can use vkWaitForFences()
        if (mStatus == VK_INCOMPLETE) {
            bool const success = mCond.wait_until(rl, until, [this] {
                // Internally we use the VK_INCOMPLETE status to mean "not yet submitted".
                // When this fence gets submitted, its status changes to VK_NOT_READY.
                return mStatus != VK_INCOMPLETE || mCanceled;
            });
            if (!success) {
                // !success indicates a timeout or cancel
                return mCanceled ? FenceStatus::ERROR : FenceStatus::TIMEOUT_EXPIRED;
            }
        }

        // The fence could have already signaled, avoid calling into vkWaitForFences()
        if (mStatus == VK_SUCCESS) {
            return FenceStatus::CONDITION_SATISFIED;
        }

        // Or it could have been canceled, return immediately
        if (mCanceled) {
            return FenceStatus::ERROR;
        }
    }

    // If we're here, we know that vkQueueSubmit has been called (because it sets the status
    // to VK_NOT_READY).
    // However, since we're going to wait on the fence, and because the fence is guaranteed
    // to stay in scope as long as this VulkanCmdFence is still alive, we do not need a lock
    // here.
    VkResult const status = vkWaitForFences(device, 1, &mFence, VK_TRUE, timeout);
    if (status == VK_TIMEOUT) {
        return FenceStatus::TIMEOUT_EXPIRED;
    }

    if (status == VK_SUCCESS) {
        setStatus(status);
        return FenceStatus::CONDITION_SATISFIED;
    }

    if (status < 0) {
        fail(status);
    }
    return FenceStatus::ERROR; // not supported
}

void VulkanCmdFence::swapRecycleFn(std::function<void(VkFence)> recycleFn) {
    mRecycleFn = recycleFn;
}

} // namespace filament::backend
