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

#include "WebGPUPipelineCache.h"

#include "WebGPUConstants.h"
#include "WebGPUTextureHelpers.h"

#include <backend/DriverEnums.h>
#include <backend/TargetBufferInfo.h>

#include <utils/BitmaskEnum.h>
#include <utils/Panic.h>

#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace filament::backend {

namespace {

// Because webgpu only allow for integer depth bias, we "round" to the next immediate integer
// in the direction of going *away* from 0. Note that we will not get fractional precision with
// webgpu's depthBias offset, but in practice, this is ok.
int32_t depthBiasRound(float depthBias) {
    if (depthBias == 0.f) {
        return 0;
    }
    return int32_t(depthBias < 0 ? -std::ceil(-depthBias) : std::ceil(depthBias));
}

[[nodiscard]] constexpr uint32_t packStencilOps(StencilState const& stencilState) {
    return (static_cast<uint32_t>(stencilState.front.stencilFunc) & 0x7u) |
           ((static_cast<uint32_t>(stencilState.front.stencilOpStencilFail) & 0x7u) << 3u) |
           ((static_cast<uint32_t>(stencilState.front.stencilOpDepthFail) & 0x7u) << 6u) |
           ((static_cast<uint32_t>(stencilState.front.stencilOpDepthStencilPass) & 0x7u) << 9u) |
           ((static_cast<uint32_t>(stencilState.back.stencilFunc) & 0x7u) << 12u) |
           ((static_cast<uint32_t>(stencilState.back.stencilOpStencilFail) & 0x7u) << 15u) |
           ((static_cast<uint32_t>(stencilState.back.stencilOpDepthFail) & 0x7u) << 18u) |
           ((static_cast<uint32_t>(stencilState.back.stencilOpDepthStencilPass) & 0x7u) << 21u);
}

[[nodiscard]] uint8_t packTextureFormat(wgpu::TextureFormat const format) {
    auto const raw = static_cast<uint32_t>(format);
    assert_invariant(raw <= std::numeric_limits<uint8_t>::max());
    return static_cast<uint8_t>(raw);
}

[[nodiscard]] uint8_t packVertexFormat(wgpu::VertexFormat const format) {
    auto const raw = static_cast<uint32_t>(format);
    // Valid wgpu::VertexFormat values start at 1 (Uint8 = 0x1), so 0 uniquely denotes unused.
    assert_invariant(raw != 0 && raw <= std::numeric_limits<uint8_t>::max());
    return static_cast<uint8_t>(raw);
}

[[nodiscard]] constexpr wgpu::PrimitiveTopology toWebGPU(const PrimitiveType primitiveType) {
    switch (primitiveType) {
        case PrimitiveType::POINTS:         return wgpu::PrimitiveTopology::PointList;
        case PrimitiveType::LINES:          return wgpu::PrimitiveTopology::LineList;
        case PrimitiveType::LINE_STRIP:     return wgpu::PrimitiveTopology::LineStrip;
        case PrimitiveType::TRIANGLES:      return wgpu::PrimitiveTopology::TriangleList;
        case PrimitiveType::TRIANGLE_STRIP: return wgpu::PrimitiveTopology::TriangleStrip;
    }
}

[[nodiscard]] constexpr wgpu::CullMode toWebGPU(const CullingMode cullMode) {
    switch (cullMode) {
        case CullingMode::NONE:  return wgpu::CullMode::None;
        case CullingMode::FRONT: return wgpu::CullMode::Front;
        case CullingMode::BACK:  return wgpu::CullMode::Back;
        case CullingMode::FRONT_AND_BACK:
            // WebGPU does not support culling both front and back faces simultaneously.
            FILAMENT_CHECK_POSTCONDITION(false)
                    << "WebGPU does not support CullingMode::FRONT_AND_BACK";
            return wgpu::CullMode::Undefined;
    }
}

[[nodiscard]] constexpr wgpu::CompareFunction toWebGPU(const SamplerCompareFunc compareFunction) {
    switch (compareFunction) {
        case SamplerCompareFunc::LE: return wgpu::CompareFunction::LessEqual;
        case SamplerCompareFunc::GE: return wgpu::CompareFunction::GreaterEqual;
        case SamplerCompareFunc::L:  return wgpu::CompareFunction::Less;
        case SamplerCompareFunc::G:  return wgpu::CompareFunction::Greater;
        case SamplerCompareFunc::E:  return wgpu::CompareFunction::Equal;
        case SamplerCompareFunc::NE: return wgpu::CompareFunction::NotEqual;
        case SamplerCompareFunc::A:  return wgpu::CompareFunction::Always;
        case SamplerCompareFunc::N:  return wgpu::CompareFunction::Never;
    }
}

[[nodiscard]] constexpr wgpu::StencilOperation toWebGPU(const StencilOperation stencilOp) {
    switch (stencilOp) {
        case StencilOperation::KEEP:      return wgpu::StencilOperation::Keep;
        case StencilOperation::ZERO:      return wgpu::StencilOperation::Zero;
        case StencilOperation::REPLACE:   return wgpu::StencilOperation::Replace;
        case StencilOperation::INCR:      return wgpu::StencilOperation::IncrementClamp;
        case StencilOperation::INCR_WRAP: return wgpu::StencilOperation::IncrementWrap;
        case StencilOperation::DECR:      return wgpu::StencilOperation::DecrementClamp;
        case StencilOperation::DECR_WRAP: return wgpu::StencilOperation::DecrementWrap;
        case StencilOperation::INVERT:    return wgpu::StencilOperation::Invert;
    }
}

[[nodiscard]] constexpr wgpu::BlendOperation toWebGPU(const BlendEquation blendOp) {
    switch (blendOp) {
        case BlendEquation::ADD:              return wgpu::BlendOperation::Add;
        case BlendEquation::SUBTRACT:         return wgpu::BlendOperation::Subtract;
        case BlendEquation::REVERSE_SUBTRACT: return wgpu::BlendOperation::ReverseSubtract;
        case BlendEquation::MIN:              return wgpu::BlendOperation::Min;
        case BlendEquation::MAX:              return wgpu::BlendOperation::Max;
    }
}

[[nodiscard]] constexpr wgpu::BlendFactor toWebGPU(const BlendFunction blendFunction) {
    switch (blendFunction) {
        case BlendFunction::ZERO:                return wgpu::BlendFactor::Zero;
        case BlendFunction::ONE:                 return wgpu::BlendFactor::One;
        case BlendFunction::SRC_COLOR:           return wgpu::BlendFactor::Src;
        case BlendFunction::ONE_MINUS_SRC_COLOR: return wgpu::BlendFactor::OneMinusSrc;
        case BlendFunction::DST_COLOR:           return wgpu::BlendFactor::Dst;
        case BlendFunction::ONE_MINUS_DST_COLOR: return wgpu::BlendFactor::OneMinusDst;
        case BlendFunction::SRC_ALPHA:           return wgpu::BlendFactor::SrcAlpha;
        case BlendFunction::ONE_MINUS_SRC_ALPHA: return wgpu::BlendFactor::OneMinusSrcAlpha;
        case BlendFunction::DST_ALPHA:           return wgpu::BlendFactor::DstAlpha;
        case BlendFunction::ONE_MINUS_DST_ALPHA: return wgpu::BlendFactor::OneMinusDstAlpha;
        case BlendFunction::SRC_ALPHA_SATURATE:  return wgpu::BlendFactor::SrcAlphaSaturated;
    }
    // should never happen
    return wgpu::BlendFactor::One;
}

}  // namespace

WebGPUPipelineCache::WebGPUPipelineCache(wgpu::Device const& device)
    : mDevice{ device } {}

wgpu::RenderPipeline const& WebGPUPipelineCache::getOrCreateRenderPipeline(
        RenderPipelineRequest const& request) {
    RenderPipelineKey key{};
    populateKey(request, key);
    if (auto iterator{ mRenderPipelines.find(key) }; iterator != mRenderPipelines.end()) {
        RenderPipelineCacheEntry& entry{ iterator.value() };
        entry.lastUsedFrameCount = mFrameCount;
        return entry.pipeline;
    }
    const wgpu::RenderPipeline pipeline{ createRenderPipeline(request) };
    auto [iterator, inserted] = mRenderPipelines.emplace(key,
            RenderPipelineCacheEntry{
                .pipeline = pipeline,
                .lastUsedFrameCount = mFrameCount,
            });
    assert_invariant(inserted);
    return iterator.value().pipeline;
}

void WebGPUPipelineCache::onFrameEnd() {
    ++mFrameCount;
    removeExpiredPipelines();
}

void WebGPUPipelineCache::populateKey(RenderPipelineRequest const& request,
        RenderPipelineKey& outKey) {
    outKey.vertexShaderModuleHandle =
            request.vertexShaderModule ? request.vertexShaderModule.Get() : nullptr;
    outKey.fragmentShaderModuleHandle =
            request.fragmentShaderModule ? request.fragmentShaderModule.Get() : nullptr;
    outKey.pipelineLayoutHandle = request.pipelineLayout ? request.pipelineLayout.Get() : nullptr;

    bool const requestedDepth{ any(request.targetRenderFlags & TargetBufferFlags::DEPTH) };
    bool const requestedStencil{ any(request.targetRenderFlags & TargetBufferFlags::STENCIL) };
    bool const depthOrStencilRequested{ requestedDepth || requestedStencil };
    bool const hasFragmentColorTargets{
        request.fragmentShaderModule != nullptr && request.colorFormatCount > 0
    };

    outKey.primitiveType = request.primitiveType;
    outKey.targetDepthStencilFlags =
            (requestedDepth ? uint8_t{ 1 } : uint8_t{ 0 }) |
            (requestedStencil ? uint8_t{ 2 } : uint8_t{ 0 });
    outKey.multisampleCount = request.multisampleCount;

    // Canonicalize RasterState fields that createRenderPipeline() ignores in the current pass
    // so differing unused state does not create duplicate pipelines.
    RasterState rs = request.rasterState;
    if (!requestedDepth) {
        rs.depthWrite = false;
        rs.depthFunc = SamplerCompareFunc::LE;
    }
    if (request.multisampleCount <= 1) {
        rs.alphaToCoverage = false;
    }
    if (!hasFragmentColorTargets) {
        rs.colorWrite = false;
        rs.disableBlending();
    }
    outKey.rasterState = rs.u;

    if (depthOrStencilRequested) {
        outKey.depthStencilFormat = packTextureFormat(request.depthStencilFormat);
    }
    if (requestedDepth) {
        outKey.depthBias = depthBiasRound(request.polygonOffset.constant);
        // Normalize -0.0f to +0.0f for bytewise hashing and memcmp equality.
        outKey.depthBiasSlopeScale =
                (request.polygonOffset.slope == 0.0f) ? 0.0f : request.polygonOffset.slope;
    }
    if (requestedStencil) {
        outKey.stencilOps = packStencilOps(request.stencilState);
        outKey.stencilReadMask = request.stencilState.front.readMask;
        outKey.stencilWriteMask =
                request.stencilState.stencilWrite ? request.stencilState.front.writeMask : 0u;
    }

    if (request.fragmentShaderModule != nullptr) {
        assert_invariant(request.colorFormatCount <= MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT);
        outKey.colorFormatCount = request.colorFormatCount;
        for (size_t colorIndex{ 0 }; colorIndex < request.colorFormatCount; colorIndex++) {
            outKey.colorFormats[colorIndex] = packTextureFormat(request.colorFormats[colorIndex]);
        }
    }

    // Vertex buffer layouts and attributes.
    // Note: physical buffer offsets are bound dynamically via SetVertexBuffer() and are not part
    // of the pipeline state, so they must not be included in the key.
    assert_invariant(request.vertexBufferLayoutCount <= MAX_VERTEX_BUFFER_COUNT);
    outKey.vertexBufferCount = static_cast<uint8_t>(request.vertexBufferLayoutCount);
    for (size_t slotIndex{ 0 }; slotIndex < request.vertexBufferLayoutCount; slotIndex++) {
        wgpu::VertexBufferLayout const& vertexBufferLayout{
            request.vertexBufferLayouts[slotIndex]
        };
        assert_invariant(vertexBufferLayout.stepMode == wgpu::VertexStepMode::Vertex);
        assert_invariant((vertexBufferLayout.arrayStride & 3u) == 0 &&
                         (vertexBufferLayout.arrayStride >> 2u) <=
                                 std::numeric_limits<uint8_t>::max());
        outKey.vertexBufferStridesDiv4[slotIndex] =
                static_cast<uint8_t>(vertexBufferLayout.arrayStride >> 2u);

        for (size_t attributeIndex{ 0 }; attributeIndex < vertexBufferLayout.attributeCount;
                attributeIndex++) {
            wgpu::VertexAttribute const& vertexAttribute{
                vertexBufferLayout.attributes[attributeIndex]
            };
            assert_invariant(vertexAttribute.shaderLocation < MAX_VERTEX_ATTRIBUTE_COUNT);
            assert_invariant(vertexAttribute.offset <= std::numeric_limits<uint8_t>::max());
            VertexAttribute& dst = outKey.vertexAttributes[vertexAttribute.shaderLocation];
            assert_invariant(dst.format == 0);
            dst.bufferIndex = static_cast<uint8_t>(slotIndex);
            dst.offset = static_cast<uint8_t>(vertexAttribute.offset);
            dst.format = packVertexFormat(vertexAttribute.format);
        }
    }
}

wgpu::RenderPipeline WebGPUPipelineCache::createRenderPipeline(
        RenderPipelineRequest const& request) {
    assert_invariant(request.vertexShaderModule);
    wgpu::DepthStencilState depthStencilState{};
    const bool requestedDepth{ any(request.targetRenderFlags & TargetBufferFlags::DEPTH) };
    const bool requestedStencil{ any(request.targetRenderFlags & TargetBufferFlags::STENCIL) };
    const bool depthOrStencilRequested{ requestedDepth || requestedStencil };

    if (depthOrStencilRequested) {
        FILAMENT_CHECK_PRECONDITION(request.depthStencilFormat != wgpu::TextureFormat::Undefined)
                << "Depth or Stencil requested for pipeline, but depthStencilFormat is "
                   "wgpu::TextureFormat::Undefined.";
        depthStencilState.format = request.depthStencilFormat;
        if (requestedDepth) {
            assert_invariant(hasDepth(depthStencilState.format));
            depthStencilState.depthWriteEnabled = request.rasterState.depthWrite;
            depthStencilState.depthCompare = toWebGPU(request.rasterState.depthFunc);
            depthStencilState.depthBias = depthBiasRound(request.polygonOffset.constant);
            depthStencilState.depthBiasSlopeScale = request.polygonOffset.slope;
            depthStencilState.depthBiasClamp = 0.0f;
        } else {
            depthStencilState.depthWriteEnabled = false;
            depthStencilState.depthCompare = wgpu::CompareFunction::Undefined;
            depthStencilState.depthBias = 0;
            depthStencilState.depthBiasSlopeScale = 0.0f;
            depthStencilState.depthBiasClamp = 0.0f;
        }
        if (requestedStencil) {
            assert_invariant(hasStencil(depthStencilState.format));
            depthStencilState.stencilFront = {
                .compare = toWebGPU(request.stencilState.front.stencilFunc),
                .failOp = toWebGPU(request.stencilState.front.stencilOpStencilFail),
                .depthFailOp = toWebGPU(request.stencilState.front.stencilOpDepthFail),
                .passOp = toWebGPU(request.stencilState.front.stencilOpDepthStencilPass),
            };
            depthStencilState.stencilBack = {
                .compare = toWebGPU(request.stencilState.back.stencilFunc),
                .failOp = toWebGPU(request.stencilState.back.stencilOpStencilFail),
                .depthFailOp = toWebGPU(request.stencilState.back.stencilOpDepthFail),
                .passOp = toWebGPU(request.stencilState.back.stencilOpDepthStencilPass),
            };
            // TODO: should we also consider the back readMask and writeMask?
            depthStencilState.stencilReadMask = request.stencilState.front.readMask;
            depthStencilState.stencilWriteMask =
                    request.stencilState.stencilWrite ? request.stencilState.front.writeMask : 0u;
        } else {
            depthStencilState.stencilFront.compare = wgpu::CompareFunction::Undefined;
            depthStencilState.stencilFront.failOp = wgpu::StencilOperation::Keep;
            depthStencilState.stencilFront.depthFailOp = wgpu::StencilOperation::Keep;
            depthStencilState.stencilFront.passOp = wgpu::StencilOperation::Keep;
            depthStencilState.stencilBack = depthStencilState.stencilFront;
            depthStencilState.stencilReadMask = 0;
            depthStencilState.stencilWriteMask = 0;
        }
    }
    wgpu::RenderPipelineDescriptor pipelineDescriptor{
        .label = wgpu::StringView(request.label.c_str_safe()),
        .layout = request.pipelineLayout,
        .vertex = {
            .module = request.vertexShaderModule,
            .entryPoint = "main",
            // we do not use WebGPU's override constants due to 2 limitations
            // (at least at the time of write this):
            // 1. they cannot be used for the size of an array, which is needed
            // 2. if we pass the WebGPU API (CPU-side) constants not referenced in the
            //    shader WebGPU fails. This is a problem with how Filament is designed,
            //    where certain constants may be optimized out of the shader based
            //    on build configuration, etc.
            //
            // To bypass the first limitation, filamat emits constants that determine buffer
            // layouts as ordinary shader constants. To bypass the second, WebGPUProgram applies
            // the remaining Program specialization constants to WGSL override defaults before
            // creating the shader module. Therefore, no constants are passed to the pipeline.
            .constantCount = 0,
            .constants = nullptr,
            .bufferCount = request.vertexBufferLayoutCount,
            .buffers = request.vertexBufferLayouts,
        },
        .primitive = {
            .topology = toWebGPU(request.primitiveType),
            // TODO This won't always be the case for the primitives bound.  But this particular field
            //  in the pipeline struct is only meant for restarting the strip, which we don't need so far.
            .stripIndexFormat =
                    isStripPrimitiveType(request.primitiveType)? wgpu::IndexFormat::Uint16 :
                                                                wgpu::IndexFormat::Undefined,
            .frontFace = request.rasterState.inverseFrontFaces ? wgpu::FrontFace::CW : wgpu::FrontFace::CCW,
            .cullMode = toWebGPU(request.rasterState.culling),
            // TODO no depth clamp in WebGPU supported directly. unclippedDepth is close, so we are
            //      starting there
            .unclippedDepth = !request.rasterState.depthClamp &&
                              mDevice.HasFeature(wgpu::FeatureName::DepthClipControl),
        },
        .depthStencil = depthOrStencilRequested ? &depthStencilState: nullptr,
        .multisample = {
            .count = request.multisampleCount,
            .mask = 0xFFFFFFFF,
            .alphaToCoverageEnabled = (request.multisampleCount > 1) && request.rasterState.alphaToCoverage
        },
        .fragment = nullptr // will add below if fragment module is included
    };
    FILAMENT_CHECK_POSTCONDITION(!isStripPrimitiveType(request.primitiveType) ||
            pipelineDescriptor.primitive.stripIndexFormat != wgpu::IndexFormat::Undefined)
            << "If the topology is a strip format, e.g. TriangleStrip, the stripIndexFormat cannot "
               "be Undefined.";

    wgpu::FragmentState fragmentState = {};
    const wgpu::BlendState blendState {
        .color = {
            .operation = toWebGPU(request.rasterState.blendEquationRGB),
            .srcFactor = toWebGPU(request.rasterState.blendFunctionSrcRGB),
            .dstFactor = toWebGPU(request.rasterState.blendFunctionDstRGB)
        },
        .alpha = {
            .operation = toWebGPU(request.rasterState.blendEquationAlpha),
            .srcFactor = toWebGPU(request.rasterState.blendFunctionSrcAlpha),
            .dstFactor = toWebGPU(request.rasterState.blendFunctionDstAlpha)
        }
    };
    // Keep the fragment stage for depth-only passes when one was supplied. Such shaders can
    // write frag_depth or discard fragments even though they have no color targets.

    // Note that this needs to be defined in the same scope as the CreateRenderpipeline call
    std::array<wgpu::ColorTargetState, MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT> colorTargets {};

    if (request.fragmentShaderModule != nullptr) {
        fragmentState.module = request.fragmentShaderModule;
        fragmentState.entryPoint = "main";
        // see the comment about constants for the vertex state, as the same reasoning applies
        // here
        fragmentState.constantCount = 0;
        fragmentState.constants = nullptr;
        fragmentState.targetCount = request.colorFormatCount;
        assert_invariant(fragmentState.targetCount <= MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT);
        for (size_t targetIndex = 0; targetIndex < fragmentState.targetCount; targetIndex++) {
            wgpu::ColorTargetState& colorTarget = colorTargets[targetIndex];
            colorTarget.format = request.colorFormats[targetIndex];
            colorTarget.blend = request.rasterState.hasBlending() ? &blendState : nullptr;
            colorTarget.writeMask = request.rasterState.colorWrite ? wgpu::ColorWriteMask::All
                                                                   : wgpu::ColorWriteMask::None;
        }
        fragmentState.targets = colorTargets.data();
        pipelineDescriptor.fragment = &fragmentState;
    }
    const wgpu::RenderPipeline pipeline{ mDevice.CreateRenderPipeline(&pipelineDescriptor) };
    FILAMENT_CHECK_POSTCONDITION(pipeline)
            << "Failed to create render pipeline for " << pipelineDescriptor.label;
    return pipeline;
}

bool WebGPUPipelineCache::RenderPipelineKeyEqual::operator()(RenderPipelineKey const& key1,
        RenderPipelineKey const& key2) const {
    return 0 == memcmp(reinterpret_cast<void const*>(&key1), reinterpret_cast<void const*>(&key2),
                        sizeof(key1));
}

void WebGPUPipelineCache::removeExpiredPipelines() {
    FWGPU_SYSTRACE_SCOPE();
    using Iterator = decltype(mRenderPipelines)::const_iterator;
    for (Iterator iterator{ mRenderPipelines.begin() }; iterator != mRenderPipelines.end();) {
        RenderPipelineCacheEntry const& entry{ iterator.value() };
        if (mFrameCount > (entry.lastUsedFrameCount +
                                  FILAMENT_WEBGPU_RENDER_PIPELINE_EXPIRATION_IN_FRAME_COUNT)) {
            // pipeline expired...
            iterator = mRenderPipelines.erase(iterator);
        } else {
            // pipeline not yet expired...
            ++iterator;
        }
    }
}

}  //namespace filament::backend
