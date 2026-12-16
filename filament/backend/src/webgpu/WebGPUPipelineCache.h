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

#ifndef TNT_FILAMENT_BACKEND_WEBGPUPIPELINECACHE_H
#define TNT_FILAMENT_BACKEND_WEBGPUPIPELINECACHE_H

#include <backend/DriverEnums.h>
#include <backend/TargetBufferInfo.h>

#include <utils/CString.h>
#include <utils/Hash.h>

#include <tsl/robin_map.h>
#include <webgpu/webgpu_cpp.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace test {
struct WebGPUPipelineCacheTestPeer;
} // namespace test

namespace filament::backend {

/**
 * A cache for WebGPU render pipelines.
 * This class is responsible for creating and caching wgpu::RenderPipeline objects to avoid
 * expensive pipeline creation at runtime.
 */
class WebGPUPipelineCache final {
public:
    struct RenderPipelineRequest final {
        utils::CString const& label;
        wgpu::ShaderModule const& vertexShaderModule;
        wgpu::ShaderModule const& fragmentShaderModule;
        size_t vertexBufferLayoutCount;
        wgpu::VertexBufferLayout const* vertexBufferLayouts;
        wgpu::PipelineLayout const& pipelineLayout;
        const PrimitiveType primitiveType;
        RasterState const& rasterState;
        StencilState const& stencilState;
        PolygonOffset const& polygonOffset;
        const TargetBufferFlags targetRenderFlags;
        const uint8_t multisampleCount;
        const wgpu::TextureFormat depthStencilFormat;
        const uint8_t colorFormatCount;
        wgpu::TextureFormat const* colorFormats;
    };

    explicit WebGPUPipelineCache(wgpu::Device const&);
    WebGPUPipelineCache(WebGPUPipelineCache const&) = delete;
    WebGPUPipelineCache(WebGPUPipelineCache const&&) = delete;
    WebGPUPipelineCache& operator=(WebGPUPipelineCache const&) = delete;
    WebGPUPipelineCache& operator=(WebGPUPipelineCache const&&) = delete;

    [[nodiscard]] wgpu::RenderPipeline const& getOrCreateRenderPipeline(
            RenderPipelineRequest const&);

    /**
     * Should be called at the end of each frame to perform cache maintenance.
     */
    void onFrameEnd();

private:
    friend struct ::test::WebGPUPipelineCacheTestPeer;

    /**
     * Part of the pipeline key specifically about one of the vertex attributes, indexed by
     * shaderLocation. format == 0 denotes an unused location (valid wgpu::VertexFormat values
     * start at 1).
     */
    struct VertexAttribute final {  // size : offset
        uint8_t bufferIndex{ 0 };   // 1    : 0
        // Interleaved byte offset from the start of a vertex in its WebGPU buffer slot
        // (<= 254 because Filament's Attribute::stride is uint8_t and repacked offsets <= 240).
        uint8_t offset{ 0 };        // 1    : 1
        // Compact wgpu::VertexFormat (values are 0..42).
        uint8_t format{ 0 };        // 1    : 2
    };
    static_assert(sizeof(VertexAttribute) == 3, "VertexAttribute must not have implicit padding.");
    static_assert(std::is_trivially_copyable<VertexAttribute>::value,
            "VertexAttribute must be a trivially copyable POD for fast hashing.");

    /**
     * Key designed for efficient hashing and uniquely identifying all the parameters for
     * creating a render pipeline.
     * The efficient hashing requires a small memory footprint
     * (using the smallest representations of enums, just handle instances instead of wrapper class
     *  instances, packed state bitfields, etc.), trivial copying and comparison (byte by byte),
     *  and a word-aligned structure with a size in bytes as a multiple of 4 (for murmur hash).
     */
    struct RenderPipelineKey final {                                         // size : offset (64b)
        // shaders & pipeline layout...                                      //
        WGPUShaderModule vertexShaderModuleHandle{ nullptr };                // 8    : 0
        WGPUShaderModule fragmentShaderModuleHandle{ nullptr };              // 8    : 8
        WGPUPipelineLayout pipelineLayoutHandle{ nullptr };                  // 8    : 16
        // depth bias (zero when depth is not requested)...                  //
        int32_t depthBias{ 0 };                                              // 4    : 24
        float depthBiasSlopeScale{ 0.0f };                                   // 4    : 28
        // packed raster & stencil ops...                                    //
        uint32_t rasterState{ 0 };                                           // 4    : 32
        uint32_t stencilOps{ 0 };                                            // 4    : 36
        // vertex attributes indexed by shaderLocation (3 * 16 = 48 B)...    //
        VertexAttribute vertexAttributes[MAX_VERTEX_ATTRIBUTE_COUNT]{};      // 48   : 40
        // vertex buffer arrayStride / 4 (WebGPU strides are multiples of 4) //
        uint8_t vertexBufferStridesDiv4[MAX_VERTEX_BUFFER_COUNT]{};          // 16   : 88
        // stencil masks & pipeline state flags...                           //
        uint8_t stencilReadMask{ 0 };                                        // 1    : 104
        uint8_t stencilWriteMask{ 0 };                                       // 1    : 105
        PrimitiveType primitiveType{ PrimitiveType::POINTS };                // 1    : 106
        // bit 0: DEPTH requested, bit 1: STENCIL requested                  //
        uint8_t targetDepthStencilFlags{ 0 };                                // 1    : 107
        uint8_t multisampleCount{ 0 };                                       // 1    : 108
        uint8_t colorFormatCount{ 0 };                                       // 1    : 109
        uint8_t vertexBufferCount{ 0 };                                      // 1    : 110
        // Compact wgpu::TextureFormat values (standard formats are 0..101). //
        uint8_t depthStencilFormat{ 0 };                                     // 1    : 111
        uint8_t colorFormats[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT]{};      // 8    : 112
    };
    static_assert(sizeof(RenderPipelineKey) == 3 * sizeof(void*) + 96,
            "RenderPipelineKey must not have implicit padding.");
    static_assert(sizeof(RenderPipelineKey) % 4 == 0,
            "RenderPipelineKey size must be a multiple of 4 for murmur hashing.");
    static_assert(std::is_trivially_copyable<RenderPipelineKey>::value,
            "RenderPipelineKey must be a trivially copyable POD for fast hashing.");

    struct RenderPipelineKeyEqual {
        bool operator()(RenderPipelineKey const&, RenderPipelineKey const&) const;
    };

    struct RenderPipelineCacheEntry final {
        wgpu::RenderPipeline pipeline{ nullptr };
        uint64_t lastUsedFrameCount{ 0 };
    };

    static void populateKey(RenderPipelineRequest const&, RenderPipelineKey& outKey);

    [[nodiscard]] wgpu::RenderPipeline createRenderPipeline(RenderPipelineRequest const&);

    void removeExpiredPipelines();

    wgpu::Device mDevice;
    tsl::robin_map<RenderPipelineKey, RenderPipelineCacheEntry,
            utils::hash::MurmurHashFn<RenderPipelineKey>, RenderPipelineKeyEqual>
            mRenderPipelines{};
    uint64_t mFrameCount{ 0 };
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_WEBGPUPIPELINECACHE_H
