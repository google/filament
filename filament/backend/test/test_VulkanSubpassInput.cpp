/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "ShaderGenerator.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanHandles.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>
#include <backend/TargetBufferInfo.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

namespace {

constexpr uint32_t kSize = 64;

// Covers the whole viewport.
char const* const kFullscreenVs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)";

// Covers the center of the viewport, but not its corners.
char const* const kCenterVs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.5, 1.0);
}
)";

char const* const kGreenFs = R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)";

// Swizzles and scales the subpass input into the second color attachment.
char const* const kTwoAttachmentsSubpassFs = R"(#version 450 core
layout(location = 0) out vec4 inputColor;
layout(location = 1) out vec4 outputColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 scale;
} params;
layout(input_attachment_index = 0, set = 0, binding = 1) uniform subpassInput colorBuffer;
void main() {
    vec4 color = subpassLoad(colorBuffer);
    inputColor = color;
    outputColor = vec4(color.gbr, 1.0) * params.scale;
}
)";

// Same thing, but in place.
char const* const kSingleAttachmentSubpassFs = R"(#version 450 core
layout(location = 0) out vec4 outputColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 scale;
} params;
layout(input_attachment_index = 0, set = 0, binding = 1) uniform subpassInput colorBuffer;
void main() {
    outputColor = vec4(subpassLoad(colorBuffer).gbr, 1.0) * params.scale;
}
)";

using Color = std::array<uint8_t, 4>;

struct Readback {
    std::vector<uint8_t> pixels;
    bool done = false;

    void expect(Color const& corner, Color const& center, char const* label) const {
        ASSERT_TRUE(done) << label;
        for (size_t i = 0; i < 4; i++) {
            EXPECT_NEAR(pixels[i], corner[i], 1) << label << ", corner, channel " << i;
            EXPECT_NEAR(pixels[(kSize / 2 * kSize + kSize / 2) * 4 + i], center[i], 1)
                    << label << ", center, channel " << i;
        }
    }
};

// Records the Vulkan calls that matter for subpass inputs, for the lifetime of this object.
class VulkanSpy {
public:
    struct Subpass {
        std::vector<VkAttachmentReference> colors;
        std::vector<VkAttachmentReference> inputs;
        bool hasResolve = false;
    };
    struct RenderPass {
        std::vector<Subpass> subpasses;
        std::vector<VkSubpassDependency> dependencies;
    };
    struct Pipeline {
        uint32_t subpass;
        uint32_t colorAttachmentCount;
    };

    std::vector<RenderPass> renderPasses; // only the ones that have several subpasses
    std::vector<Pipeline> pipelines;
    std::vector<uint32_t> viewMasks; // of the last render pass
    std::vector<uint32_t> colorWriteEnableCounts; // from the last vkCmdNextSubpass()
    bool colorWriteEnableUsed = false;
    std::vector<VkRect2D> scissors; // from the last vkCmdNextSubpass()
    size_t viewportCount = 0; // from the last vkCmdNextSubpass()
    size_t pipelineBindCount = 0; // from the last vkCmdNextSubpass()
    size_t descriptorSetBindCount = 0; // from the last vkCmdNextSubpass()
    size_t nextSubpassCount = 0;
    size_t descriptorPoolCount = 0;
    size_t inputAttachmentWriteCount = 0;
    std::unordered_set<VkImage> inputAttachmentImages; // the ones that are alive
    std::atomic<size_t> prewarmedPipelineCount{ 0 };

    VulkanSpy() {
        sSpy = this;
        mCreateRenderPass = std::exchange(bluevk::vkCreateRenderPass, createRenderPass);
        mCreateGraphicsPipelines =
                std::exchange(bluevk::vkCreateGraphicsPipelines, createGraphicsPipelines);
        mCmdNextSubpass = std::exchange(bluevk::vkCmdNextSubpass, cmdNextSubpass);
        mCreateDescriptorPool = std::exchange(bluevk::vkCreateDescriptorPool, createDescriptorPool);
        mUpdateDescriptorSets = std::exchange(bluevk::vkUpdateDescriptorSets, updateDescriptorSets);
        mCmdPipelineBarrier = std::exchange(bluevk::vkCmdPipelineBarrier, cmdPipelineBarrier);
        mCmdSetViewport = std::exchange(bluevk::vkCmdSetViewport, cmdSetViewport);
        mCmdSetScissor = std::exchange(bluevk::vkCmdSetScissor, cmdSetScissor);
        mCmdBindPipeline = std::exchange(bluevk::vkCmdBindPipeline, cmdBindPipeline);
        mCmdBindDescriptorSets =
                std::exchange(bluevk::vkCmdBindDescriptorSets, cmdBindDescriptorSets);
        mCmdSetColorWriteEnable =
                std::exchange(bluevk::vkCmdSetColorWriteEnableEXT, cmdSetColorWriteEnable);
        mCreateImage = std::exchange(bluevk::vkCreateImage, createImage);
        mDestroyImage = std::exchange(bluevk::vkDestroyImage, destroyImage);
    }

    ~VulkanSpy() {
        bluevk::vkCreateRenderPass = mCreateRenderPass;
        bluevk::vkCreateGraphicsPipelines = mCreateGraphicsPipelines;
        bluevk::vkCmdNextSubpass = mCmdNextSubpass;
        bluevk::vkCreateDescriptorPool = mCreateDescriptorPool;
        bluevk::vkUpdateDescriptorSets = mUpdateDescriptorSets;
        bluevk::vkCmdPipelineBarrier = mCmdPipelineBarrier;
        bluevk::vkCmdSetViewport = mCmdSetViewport;
        bluevk::vkCmdSetScissor = mCmdSetScissor;
        bluevk::vkCmdBindPipeline = mCmdBindPipeline;
        bluevk::vkCmdBindDescriptorSets = mCmdBindDescriptorSets;
        bluevk::vkCmdSetColorWriteEnableEXT = mCmdSetColorWriteEnable;
        bluevk::vkCreateImage = mCreateImage;
        bluevk::vkDestroyImage = mDestroyImage;
        sSpy = nullptr;
    }

    VulkanSpy(VulkanSpy const&) = delete;
    VulkanSpy& operator=(VulkanSpy const&) = delete;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL createRenderPass(VkDevice device,
            VkRenderPassCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkRenderPass* renderPass) {
        if (info->subpassCount > 1) {
            RenderPass rp;
            for (uint32_t i = 0; i < info->subpassCount; i++) {
                VkSubpassDescription const& desc = info->pSubpasses[i];
                Subpass& subpass = rp.subpasses.emplace_back();
                subpass.colors.assign(desc.pColorAttachments,
                        desc.pColorAttachments + desc.colorAttachmentCount);
                subpass.inputs.assign(desc.pInputAttachments,
                        desc.pInputAttachments + desc.inputAttachmentCount);
                subpass.hasResolve = desc.pResolveAttachments != nullptr;
            }
            rp.dependencies.assign(info->pDependencies,
                    info->pDependencies + info->dependencyCount);
            sSpy->renderPasses.push_back(std::move(rp));
            auto const* const multiview =
                    static_cast<VkRenderPassMultiviewCreateInfo const*>(info->pNext);
            sSpy->viewMasks.clear();
            if (multiview) {
                sSpy->viewMasks.assign(multiview->pViewMasks,
                        multiview->pViewMasks + multiview->subpassCount);
            }
        }
        return sSpy->mCreateRenderPass(device, info, allocator, renderPass);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createGraphicsPipelines(VkDevice device,
            VkPipelineCache cache, uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
            VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
        for (uint32_t i = 0; i < count; i++) {
            // Pipelines are prewarmed by another thread, with dynamic rendering.
            if (infos[i].renderPass == VK_NULL_HANDLE) {
                sSpy->prewarmedPipelineCount++;
                continue;
            }
            sSpy->pipelines.push_back(
                    { infos[i].subpass, infos[i].pColorBlendState->attachmentCount });
        }
        return sSpy->mCreateGraphicsPipelines(device, cache, count, infos, allocator, pipelines);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdNextSubpass(VkCommandBuffer commands,
            VkSubpassContents contents) {
        sSpy->nextSubpassCount++;
        sSpy->colorWriteEnableCounts.clear();
        sSpy->scissors.clear();
        sSpy->viewportCount = 0;
        sSpy->pipelineBindCount = 0;
        sSpy->descriptorSetBindCount = 0;
        sSpy->mCmdNextSubpass(commands, contents);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdPipelineBarrier(VkCommandBuffer commands,
            VkPipelineStageFlags srcStages, VkPipelineStageFlags dstStages,
            VkDependencyFlags flags, uint32_t memoryCount, VkMemoryBarrier const* memoryBarriers,
            uint32_t bufferCount, VkBufferMemoryBarrier const* bufferBarriers,
            uint32_t imageCount, VkImageMemoryBarrier const* imageBarriers) {
        for (uint32_t i = 0; i < imageCount; i++) {
            EXPECT_NE(imageBarriers[i].newLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        }
        sSpy->mCmdPipelineBarrier(commands, srcStages, dstStages, flags, memoryCount,
                memoryBarriers, bufferCount, bufferBarriers, imageCount, imageBarriers);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdSetViewport(VkCommandBuffer commands, uint32_t first,
            uint32_t count, VkViewport const* viewports) {
        sSpy->viewportCount++;
        sSpy->mCmdSetViewport(commands, first, count, viewports);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdSetScissor(VkCommandBuffer commands, uint32_t first,
            uint32_t count, VkRect2D const* scissors) {
        sSpy->scissors.push_back(*scissors);
        sSpy->mCmdSetScissor(commands, first, count, scissors);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdBindPipeline(VkCommandBuffer commands,
            VkPipelineBindPoint bindPoint, VkPipeline pipeline) {
        sSpy->pipelineBindCount++;
        sSpy->mCmdBindPipeline(commands, bindPoint, pipeline);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdBindDescriptorSets(VkCommandBuffer commands,
            VkPipelineBindPoint bindPoint, VkPipelineLayout layout, uint32_t firstSet,
            uint32_t setCount, VkDescriptorSet const* sets, uint32_t offsetCount,
            uint32_t const* offsets) {
        sSpy->descriptorSetBindCount++;
        sSpy->mCmdBindDescriptorSets(commands, bindPoint, layout, firstSet, setCount, sets,
                offsetCount, offsets);
    }

    static VKAPI_ATTR void VKAPI_CALL cmdSetColorWriteEnable(VkCommandBuffer commands,
            uint32_t count, VkBool32 const* enables) {
        sSpy->colorWriteEnableUsed = true;
        sSpy->colorWriteEnableCounts.push_back(count);
        sSpy->mCmdSetColorWriteEnable(commands, count, enables);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createDescriptorPool(VkDevice device,
            VkDescriptorPoolCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkDescriptorPool* pool) {
        sSpy->descriptorPoolCount++;
        return sSpy->mCreateDescriptorPool(device, info, allocator, pool);
    }

    static VKAPI_ATTR void VKAPI_CALL updateDescriptorSets(VkDevice device, uint32_t writeCount,
            VkWriteDescriptorSet const* writes, uint32_t copyCount,
            VkCopyDescriptorSet const* copies) {
        for (uint32_t i = 0; i < writeCount; i++) {
            if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
                EXPECT_EQ(writes[i].pImageInfo->imageLayout, VK_IMAGE_LAYOUT_GENERAL);
                sSpy->inputAttachmentWriteCount++;
            }
        }
        sSpy->mUpdateDescriptorSets(device, writeCount, writes, copyCount, copies);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice device,
            VkImageCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkImage* image) {
        VkResult const result = sSpy->mCreateImage(device, info, allocator, image);
        if (result == VK_SUCCESS && (info->usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)) {
            sSpy->inputAttachmentImages.insert(*image);
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyImage(VkDevice device, VkImage image,
            VkAllocationCallbacks const* allocator) {
        sSpy->inputAttachmentImages.erase(image);
        sSpy->mDestroyImage(device, image, allocator);
    }

    static inline VulkanSpy* sSpy = nullptr;

    PFN_vkCreateRenderPass mCreateRenderPass;
    PFN_vkCreateGraphicsPipelines mCreateGraphicsPipelines;
    PFN_vkCmdNextSubpass mCmdNextSubpass;
    PFN_vkCreateDescriptorPool mCreateDescriptorPool;
    PFN_vkUpdateDescriptorSets mUpdateDescriptorSets;
    PFN_vkCmdPipelineBarrier mCmdPipelineBarrier;
    PFN_vkCmdSetViewport mCmdSetViewport;
    PFN_vkCmdSetScissor mCmdSetScissor;
    PFN_vkCmdBindPipeline mCmdBindPipeline;
    PFN_vkCmdBindDescriptorSets mCmdBindDescriptorSets;
    PFN_vkCmdSetColorWriteEnableEXT mCmdSetColorWriteEnable;
    PFN_vkCreateImage mCreateImage;
    PFN_vkDestroyImage mDestroyImage;
};

} // anonymous namespace

// Renders with two subpasses, where the second one reads the color attachment written by the first
// one as a subpass input.
class VulkanSubpassInputTest : public BackendTest {
public:
    VulkanSubpassInputTest() = default;

protected:
    explicit VulkanSubpassInputTest(Platform::DriverConfig const& driverConfig)
        : BackendTest(driverConfig) {}

    struct Target {
        TextureHandle input;
        TextureHandle output; // null if the second subpass works in place
        RenderTargetHandle rt;
    };

    // When does the descriptor set get bound?
    enum class BindOrder { BEFORE_NEXT_SUBPASS, AFTER_NEXT_SUBPASS };

    void init(char const* subpassFs = kTwoAttachmentsSubpassFs) {
        DriverApi& api = getDriverApi();
        mSwapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
        mTriangle = std::make_unique<TrianglePrimitive>(api);

        DescriptorSetLayout layout;
        layout.descriptors.reserve(2);
        layout.descriptors.push_back(
                { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 });
        layout.descriptors.push_back(
                { DescriptorType::INPUT_ATTACHMENT, ShaderStageFlags::FRAGMENT, 1 });
        mLayout = addCleanup(api.createDescriptorSetLayout(std::move(layout)));

        mFirstPipeline = makePipeline(kCenterVs, kGreenFs);
        mSecondPipeline = makePipeline(kFullscreenVs, subpassFs);
        mSecondPipeline.pipelineLayout.setLayout[0] = mLayout;
    }

    void TearDown() override {
        mTriangle.reset();
        BackendTest::TearDown();
    }

    // Creates a set whose subpass input isn't set, since it depends on the render pass.
    DescriptorSetHandle createDescriptorSet(float4 const scale) {
        DriverApi& api = getDriverApi();
        auto ubo = addCleanup(api.createBufferObject(
                sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        auto* const data = static_cast<float4*>(std::malloc(sizeof(float4)));
        *data = scale;
        api.updateBufferObject(ubo, BufferDescriptor(data, sizeof(float4),
                [](void* buffer, size_t, void*) { std::free(buffer); }), 0);
        auto set = addCleanup(api.createDescriptorSet(mLayout));
        api.updateDescriptorSetBuffer(set, 0, ubo, 0, sizeof(float4));
        return set;
    }

    // The input isn't sampleable, like the color buffer of a View that uses a subpass. The caller
    // must call destroyTarget().
    Target createUnmanagedTarget() {
        DriverApi& api = getDriverApi();
        Target target;
        target.input = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA16F, 1,
                kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SUBPASS_INPUT);
        target.output = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC);
        target.rt = api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1,
                kSize, kSize, 1, 1, { { target.input }, { target.output } }, {}, {});
        return target;
    }

    Target createTarget() {
        Target const target = createUnmanagedTarget();
        addCleanup(target.input);
        addCleanup(target.output);
        addCleanup(target.rt);
        return target;
    }

    Target createSingleAttachmentTarget() {
        DriverApi& api = getDriverApi();
        Target target;
        target.input = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT |
                TextureUsage::SUBPASS_INPUT | TextureUsage::BLIT_SRC));
        target.rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
                { { target.input } }, {}, {}));
        return target;
    }

    void destroyTarget(Target const& target) {
        DriverApi& api = getDriverApi();
        api.destroyRenderTarget(target.rt);
        api.destroyTexture(target.input);
        api.destroyTexture(target.output);
    }

    // Clears the input to `clearColor` and draws green at its center, then runs the second subpass.
    void render(Target const& target, DescriptorSetHandle set, double4 const clearColor,
            BindOrder const order = BindOrder::BEFORE_NEXT_SUBPASS,
            Viewport const& scissor = { 0, 0, kSize, kSize }) {
        DriverApi& api = getDriverApi();
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR0;
        params.flags.discardStart = TargetBufferFlags::COLOR;
        params.flags.discardEnd =
                target.output ? TargetBufferFlags::COLOR0 : TargetBufferFlags::NONE;
        params.clearColor = clearColor;
        params.viewport = { 0, 0, kSize, kSize };
        params.subpassMask = 1;

        api.beginRenderPass(target.rt, params);
        api.scissor(scissor);
        draw(mFirstPipeline);
        if (order == BindOrder::BEFORE_NEXT_SUBPASS) {
            api.bindDescriptorSet(set, 0, {});
        }
        api.nextSubpass();
        if (order == BindOrder::AFTER_NEXT_SUBPASS) {
            api.bindDescriptorSet(set, 0, {});
        }
        draw(mSecondPipeline);
        api.endRenderPass();
    }

    // readPixels() reads the first color attachment of a render target.
    void readOutput(Target const& target, Readback& out, uint8_t const layer = 0) {
        DriverApi& api = getDriverApi();
        out.pixels.assign(kSize * kSize * 4, 0);
        out.done = false;
        auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
                { { target.output ? target.output : target.input, 0, layer } }, {}, {}));
        api.readPixels(rt, 0, 0, kSize, kSize, PixelBufferDescriptor(
                out.pixels.data(), out.pixels.size(), PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &out.done));
    }

    // Lets the caches evict what they don't use anymore.
    void renderEmptyFrames(size_t const count) {
        DriverApi& api = getDriverApi();
        for (size_t i = 0; i < count; i++) {
            {
                RenderFrame const frame(api);
                api.commit(mSwapChain);
            }
            flushAndWait();
        }
    }

    void draw(PipelineState const& ps) {
        DriverApi& api = getDriverApi();
        api.bindPipeline(ps);
        api.bindRenderPrimitive(mTriangle->getRenderPrimitive());
        api.draw2(0, 3, 1);
    }

    Handle<HwSwapChain> mSwapChain;
    PipelineState mFirstPipeline;
    PipelineState mSecondPipeline;

private:
    PipelineState makePipeline(char const* vs, char const* fs) {
        DriverApi& api = getDriverApi();
        ShaderGenerator shaderGen(vs, fs, sBackend, sIsMobilePlatform);
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.program = addCleanup(api.createProgram(shaderGen.getProgram(api)));
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = mTriangle->getVertexBufferInfo();
        return ps;
    }

    std::unique_ptr<TrianglePrimitive> mTriangle;
    DescriptorSetLayoutHandle mLayout;
};

TEST_F(VulkanSubpassInputTest, FramebufferFetchIsSupported) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");
    EXPECT_TRUE(getDriverApi().isFrameBufferFetchSupported());
    // The shaders would need subpassInputMS.
    EXPECT_FALSE(getDriverApi().isFrameBufferFetchMultiSampleSupported());
}

// The second subpass reads what the first one wrote, in a render pass that follows the rules of
// Vulkan for an attachment that is both an input and a color attachment.
TEST_F(VulkanSubpassInputTest, ReadsOutputOfFirstSubpass) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet({ 1.0f, 0.5f, 1.0f, 1.0f });
    Target const target = createTarget();
    Readback result;
    {
        RenderFrame const frame(api);
        render(target, set, { 1.0, 0.0, 1.0, 1.0 });
        readOutput(target, result);
        api.commit(mSwapChain);
    }
    flushAndWait();

    // (r, g, b) -> (g, b * 0.5, r)
    result.expect({ 0, 128, 255, 255 }, { 255, 0, 0, 255 }, "output");

    EXPECT_EQ(spy.nextSubpassCount, 1);
    ASSERT_EQ(spy.renderPasses.size(), 1);
    auto const& subpasses = spy.renderPasses[0].subpasses;
    ASSERT_EQ(subpasses.size(), 2);

    ASSERT_EQ(subpasses[0].colors.size(), 1);
    EXPECT_EQ(subpasses[0].colors[0].attachment, 0);
    EXPECT_EQ(subpasses[0].colors[0].layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    EXPECT_TRUE(subpasses[0].inputs.empty());
    EXPECT_FALSE(subpasses[0].hasResolve);

    ASSERT_EQ(subpasses[1].inputs.size(), 1);
    EXPECT_EQ(subpasses[1].inputs[0].attachment, 0);
    EXPECT_EQ(subpasses[1].inputs[0].layout, VK_IMAGE_LAYOUT_GENERAL);
    ASSERT_EQ(subpasses[1].colors.size(), 2);
    EXPECT_EQ(subpasses[1].colors[0].attachment, 0);
    EXPECT_EQ(subpasses[1].colors[0].layout, VK_IMAGE_LAYOUT_GENERAL);
    EXPECT_EQ(subpasses[1].colors[1].attachment, 1);
    EXPECT_EQ(subpasses[1].colors[1].layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    EXPECT_FALSE(subpasses[1].hasResolve);

    auto const& dependencies = spy.renderPasses[0].dependencies;
    auto const findDependency = [&](uint32_t const src, uint32_t const dst) {
        auto const pos = std::find_if(dependencies.begin(), dependencies.end(),
                [=](auto const& d) { return d.srcSubpass == src && d.dstSubpass == dst; });
        EXPECT_NE(pos, dependencies.end()) << src << " -> " << dst;
        return pos == dependencies.end() ? VkSubpassDependency{} : *pos;
    };
    for (uint32_t const src : { 0u, 1u }) {
        VkSubpassDependency const d = findDependency(src, 1);
        EXPECT_TRUE(d.srcStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        EXPECT_TRUE(d.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        EXPECT_TRUE(d.dstStageMask & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        EXPECT_TRUE(d.dstAccessMask & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
        EXPECT_EQ(d.dependencyFlags, VK_DEPENDENCY_BY_REGION_BIT);
    }
    // The transition of the input attachment back to its final layout.
    VkSubpassDependency const d = findDependency(1, VK_SUBPASS_EXTERNAL);
    EXPECT_TRUE(d.srcStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    EXPECT_TRUE(d.dstStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
}

// The blend state of a pipeline must have as many attachments as the subpass it is used in.
TEST_F(VulkanSubpassInputTest, PipelinesMatchSubpassColorAttachments) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet(float4{ 1.0f });
    Target const target = createTarget();
    {
        RenderFrame const frame(api);
        render(target, set, { 1.0, 0.0, 0.0, 1.0 });
        api.commit(mSwapChain);
    }
    flushAndWait();

    ASSERT_EQ(spy.pipelines.size(), 2);
    EXPECT_EQ(spy.pipelines[0].subpass, 0);
    EXPECT_EQ(spy.pipelines[0].colorAttachmentCount, 1);
    EXPECT_EQ(spy.pipelines[1].subpass, 1);
    EXPECT_EQ(spy.pipelines[1].colorAttachmentCount, 2);
}

// The second subpass reads from and writes to the only color attachment.
TEST_F(VulkanSubpassInputTest, SingleAttachment) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init(kSingleAttachmentSubpassFs);
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet({ 1.0f, 0.5f, 1.0f, 1.0f });
    Target const target = createSingleAttachmentTarget();
    Readback result;
    {
        RenderFrame const frame(api);
        render(target, set, { 1.0, 0.0, 1.0, 1.0 });
        readOutput(target, result);
        api.commit(mSwapChain);
    }
    flushAndWait();

    result.expect({ 0, 128, 255, 255 }, { 255, 0, 0, 255 }, "in place");

    ASSERT_EQ(spy.pipelines.size(), 2);
    EXPECT_EQ(spy.pipelines[0].subpass, 0);
    EXPECT_EQ(spy.pipelines[0].colorAttachmentCount, 1);
    EXPECT_EQ(spy.pipelines[1].subpass, 1);
    EXPECT_EQ(spy.pipelines[1].colorAttachmentCount, 1);
}

// The same descriptor set is used by several render passes of a command buffer, e.g. when several
// Views are rendered in the same frame. Each of them must read its own attachment, and the uniform
// buffer of the set must be preserved.
TEST_F(VulkanSubpassInputTest, SharedDescriptorSetReadsAttachmentOfEachRenderPass) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet({ 1.0f, 0.5f, 1.0f, 1.0f });
    Target const a = createTarget();
    Target const b = createTarget();
    Target const c = createTarget();

    for (size_t frameIndex = 0; frameIndex < 3; frameIndex++) {
        Readback ra, rb, rc;
        {
            RenderFrame const frame(api);
            render(a, set, { 1.0, 0.0, 0.0, 1.0 });
            render(b, set, { 0.0, 1.0, 0.0, 1.0 }, BindOrder::AFTER_NEXT_SUBPASS);
            render(c, set, { 0.0, 0.0, 1.0, 1.0 });
            readOutput(a, ra);
            readOutput(b, rb);
            readOutput(c, rc);
            api.commit(mSwapChain);
        }
        flushAndWait();

        // (r, g, b) -> (g, b * 0.5, r)
        ra.expect({ 0, 0, 255, 255 }, { 255, 0, 0, 255 }, "a");
        rb.expect({ 255, 0, 0, 255 }, { 255, 0, 0, 255 }, "b");
        rc.expect({ 0, 128, 0, 255 }, { 255, 0, 0, 255 }, "c");
    }
}

// Replacing the VkDescriptorSet of a set over and over must reuse the descriptor pool, including
// when more sets are in flight than what was recycled so far.
TEST_F(VulkanSubpassInputTest, SharedDescriptorSetReusesDescriptorPool) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet(float4{ 1.0f });
    Target const a = createTarget();
    Target const b = createTarget();

    auto const renderFrame = [&](size_t const passCount) {
        {
            RenderFrame const frame(api);
            for (size_t i = 0; i < passCount; i++) {
                render(i % 2 ? b : a, set, { 1.0, 0.0, 0.0, 1.0 });
            }
            api.commit(mSwapChain);
        }
        flushAndWait();
    };

    renderFrame(3);
    EXPECT_EQ(spy.descriptorPoolCount, 1);
    for (size_t i = 0; i < 10; i++) {
        renderFrame(6);
    }
    EXPECT_EQ(spy.descriptorPoolCount, 1);
}

// When the attachment doesn't change, the descriptor set doesn't need to be updated.
TEST_F(VulkanSubpassInputTest, DescriptorSetIsOnlyUpdatedWhenAttachmentChanges) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet(float4{ 1.0f });
    Target const a = createTarget();
    Target const b = createTarget();

    for (size_t i = 0; i < 4; i++) {
        RenderFrame const frame(api);
        render(a, set, { 1.0, 0.0, 0.0, 1.0 });
        api.commit(mSwapChain);
    }
    flushAndWait();
    EXPECT_EQ(spy.inputAttachmentWriteCount, 1);

    for (size_t i = 0; i < 4; i++) {
        RenderFrame const frame(api);
        render(b, set, { 1.0, 0.0, 0.0, 1.0 });
        api.commit(mSwapChain);
    }
    flushAndWait();
    EXPECT_EQ(spy.inputAttachmentWriteCount, 2);
}

// A descriptor set usually outlives the attachments it is used with (e.g. when they are resized).
// It must neither keep them alive, nor mistake a new attachment for one that was destroyed, even if
// the driver reuses the Vulkan handles.
TEST_F(VulkanSubpassInputTest, DescriptorSetOutlivesAttachments) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet(float4{ 1.0f });

    for (size_t i = 0; i < 4; i++) {
        bool const odd = i % 2;
        Target const target = createUnmanagedTarget();
        Readback result;
        {
            RenderFrame const frame(api);
            render(target, set, { odd ? 1.0 : 0.0, 0.0, odd ? 0.0 : 1.0, 1.0 });
            readOutput(target, result);
            api.commit(mSwapChain);
        }
        flushAndWait();
        if (odd) {
            result.expect({ 0, 0, 255, 255 }, { 255, 0, 0, 255 }, "odd");
        } else {
            result.expect({ 0, 255, 0, 255 }, { 255, 0, 0, 255 }, "even");
        }
        EXPECT_EQ(spy.inputAttachmentWriteCount, i + 1);
        EXPECT_EQ(spy.inputAttachmentImages.size(), 1);

        destroyTarget(target);
        renderEmptyFrames(10);
        EXPECT_TRUE(spy.inputAttachmentImages.empty());
    }
}

// A render pass with several subpasses only resolves its attachments once, in the last subpass.
TEST_F(VulkanSubpassInputTest, AttachmentsAreResolvedInLastSubpass) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanFboCache::RenderPassKey key = {};
    key.base.colorFormat[0] = VK_FORMAT_R8G8B8A8_UNORM;
    key.base.colorFormat[1] = VK_FORMAT_R8G8B8A8_UNORM;
    key.base.samples = 4;
    key.base.needsResolveMask = 0b11;
    key.base.subpassMask = 1;
    key.base.viewCount = 1;

    VulkanSpy spy;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, false);
    VulkanFboCache cache(static_cast<VulkanPlatform*>(getPlatform())->getDevice(), 3);
    cache.getRenderPass(key, &resourceManager);
    cache.terminate();
    resourceManager.terminate();

    ASSERT_EQ(spy.renderPasses.size(), 1);
    ASSERT_EQ(spy.renderPasses[0].subpasses.size(), 2);
    EXPECT_FALSE(spy.renderPasses[0].subpasses[0].hasResolve);
    EXPECT_TRUE(spy.renderPasses[0].subpasses[1].hasResolve);
}

class VulkanSubpassInputDynamicStateTest : public VulkanSubpassInputTest {
protected:
    VulkanSubpassInputDynamicStateTest() : VulkanSubpassInputTest(makeDriverConfig()) {}

private:
    static Platform::DriverConfig makeDriverConfig() {
        static utils::FeatureFlagManager featureFlags;
        featureFlags.features.backend.vulkan.enable_pipeline_dynamic_state = true;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

// The second subpass has more color attachments than the first one, and both have the same write
// mask.
TEST_F(VulkanSubpassInputDynamicStateTest, ColorWriteEnableMatchesSubpassColorAttachments) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    auto set = createDescriptorSet(float4{ 1.0f });
    Target const target = createTarget();
    Readback result;
    {
        RenderFrame const frame(api);
        render(target, set, { 1.0, 0.0, 0.0, 1.0 });
        readOutput(target, result);
        api.commit(mSwapChain);
    }
    flushAndWait();
    if (!spy.colorWriteEnableUsed) {
        GTEST_SKIP() << "VK_EXT_color_write_enable isn't supported";
    }

    result.expect({ 0, 0, 255, 255 }, { 255, 0, 0, 255 }, "output");
    EXPECT_EQ(spy.colorWriteEnableCounts, std::vector<uint32_t>{ 2 });
}

class VulkanSubpassInputPrewarmTest : public VulkanSubpassInputTest {
protected:
    VulkanSubpassInputPrewarmTest() : VulkanSubpassInputTest(makeDriverConfig()) {}

private:
    static Platform::DriverConfig makeDriverConfig() {
        static utils::FeatureFlagManager featureFlags;
        featureFlags.features.backend.vulkan.enable_pipeline_cache_prewarming = true;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

// Pipelines are prewarmed with dynamic rendering, which doesn't support subpass inputs.
TEST_F(VulkanSubpassInputPrewarmTest, SubpassInputProgramIsNotPrewarmed) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");
    DriverApi& api = getDriverApi();
    if (!api.isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Pipeline prewarming isn't supported";
    }

    VulkanSpy spy;
    auto const createProgram = [&](char const* fs, DescriptorType const type) {
        DescriptorSetLayout layout;
        layout.descriptors.reserve(2);
        layout.descriptors.push_back(
                { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 });
        layout.descriptors.push_back({ type, ShaderStageFlags::FRAGMENT, 1 });
        ShaderGenerator shaderGen(kFullscreenVs, fs, sBackend, sIsMobilePlatform);
        Program program = shaderGen.getProgram(api);
        program.descriptorLayout(0, std::move(layout));
        addCleanup(api.createProgram(std::move(program)));

        // Wait until the prewarming is done, if any.
        bool ready = false;
        api.compilePrograms(CompilerPriorityQueue::HIGH, nullptr,
                [](void* user) { *static_cast<bool*>(user) = true; }, &ready);
        for (size_t i = 0; i < 10000 && !ready; i++) {
            api.tick();
            flushAndWait();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_TRUE(ready);
    };

    createProgram(kGreenFs, DescriptorType::UNIFORM_BUFFER);
    EXPECT_EQ(spy.prewarmedPipelineCount, 1);
    createProgram(kTwoAttachmentsSubpassFs, DescriptorType::INPUT_ATTACHMENT);
    EXPECT_EQ(spy.prewarmedPipelineCount, 1);
}

class VulkanSubpassInputMultiviewTest : public VulkanSubpassInputTest {
protected:
    VulkanSubpassInputMultiviewTest() : VulkanSubpassInputTest(makeDriverConfig()) {}

private:
    static Platform::DriverConfig makeDriverConfig() {
        Platform::DriverConfig config = getDriverConfig();
        if (sBackend == Backend::VULKAN) {
            config.stereoscopicType = StereoscopicType::MULTIVIEW;
        }
        return config;
    }
};

// With multiview, the state of the command buffer is undefined at the beginning of each subpass, so
// all of it must be set again.
TEST_F(VulkanSubpassInputMultiviewTest, StateIsSetInEachSubpass) {
    SKIP_IF_NOT(Backend::VULKAN, "Subpass inputs are tested on Vulkan only");

    VulkanSpy spy;
    init();
    DriverApi& api = getDriverApi();
    if (!api.isStereoSupported()) {
        GTEST_SKIP() << "Multiview isn't supported";
    }

    constexpr uint8_t VIEW_COUNT = 2;
    Target target;
    target.input = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA16F, 1, kSize, kSize, VIEW_COUNT,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SUBPASS_INPUT));
    target.output = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, VIEW_COUNT,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    target.rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1, kSize, kSize, 1, VIEW_COUNT,
            { { target.input }, { target.output } }, {}, {}));

    auto set = createDescriptorSet({ 1.0f, 0.5f, 1.0f, 1.0f });
    Readback results[VIEW_COUNT];
    {
        RenderFrame const frame(api);
        // The second time, the descriptor set is the one that was bound by the first render pass.
        render(target, set, { 0.0, 0.0, 0.0, 1.0 });
        // The scissor is kept too, it contains both of the pixels that are checked below.
        render(target, set, { 1.0, 0.0, 1.0, 1.0 }, BindOrder::BEFORE_NEXT_SUBPASS,
                { 0, 0, kSize * 3 / 4, kSize });
        for (uint8_t i = 0; i < VIEW_COUNT; i++) {
            readOutput(target, results[i], i);
        }
        api.commit(mSwapChain);
    }
    flushAndWait();

    EXPECT_EQ(spy.viewMasks, (std::vector<uint32_t>{ 0b11, 0b11 }));
    ASSERT_EQ(spy.renderPasses.size(), 1);
    for (auto const& d : spy.renderPasses[0].dependencies) {
        if (d.dstSubpass != VK_SUBPASS_EXTERNAL) {
            EXPECT_TRUE(d.dependencyFlags & VK_DEPENDENCY_VIEW_LOCAL_BIT);
        }
    }
    EXPECT_EQ(spy.viewportCount, 1);
    EXPECT_EQ(spy.pipelineBindCount, 1);
    EXPECT_EQ(spy.descriptorSetBindCount, 1);
    ASSERT_EQ(spy.scissors.size(), 1);
    EXPECT_EQ(spy.scissors[0].extent.width, kSize * 3 / 4);
    EXPECT_EQ(spy.scissors[0].extent.height, kSize);

    for (Readback const& result : results) {
        result.expect({ 0, 128, 255, 255 }, { 255, 0, 0, 255 }, "view");
    }
}

} // namespace test
