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
#include "Skip.h"

#include "metal/MetalContext.h"
#include "metal/MetalDriver.h"
#include "metal/MetalHandles.h"

#include <backend/DriverEnums.h>

#include <utils/FixedCapacityVector.h>

#include <Metal/Metal.h>

#include <cstring>

namespace test {

using namespace filament;
using namespace filament::backend;

TEST_F(BackendTest, MetalDescriptorSetLayoutSortsBindings) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific descriptor set layout verification");

    DescriptorSetLayout layoutInfo;
    layoutInfo.descriptors.reserve(4);
    layoutInfo.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 63,
    });
    layoutInfo.descriptors.push_back({
        .type = DescriptorType::SAMPLER_CUBE_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 1,
    });
    layoutInfo.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::VERTEX | ShaderStageFlags::FRAGMENT,
        .binding = 32,
        .flags = DescriptorFlags::DYNAMIC_OFFSET,
    });
    layoutInfo.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 0,
    });

    MetalDescriptorSetLayout const layout(std::move(layoutInfo));
    auto const& bindings = layout.getBindings();
    ASSERT_EQ(bindings.size(), 4u);
    EXPECT_EQ(bindings[0].binding, 0u);
    EXPECT_EQ(bindings[0].type, DescriptorType::UNIFORM_BUFFER);
    EXPECT_EQ(bindings[1].binding, 1u);
    EXPECT_EQ(bindings[1].type, DescriptorType::SAMPLER_CUBE_FLOAT);
    EXPECT_EQ(bindings[2].binding, 32u);
    EXPECT_EQ(bindings[2].type, DescriptorType::UNIFORM_BUFFER);
    EXPECT_EQ(bindings[2].flags, DescriptorFlags::DYNAMIC_OFFSET);
    EXPECT_EQ(bindings[3].binding, 63u);
    EXPECT_EQ(bindings[3].type, DescriptorType::SAMPLER_2D_FLOAT);
    EXPECT_EQ(layout.getDynamicOffsetCount(), 1u);
}

TEST_F(BackendTest, MetalDescriptorSetArgumentEncoderMatchesSortedShaderLayout) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific argument encoder verification");

    auto& metalDriver = static_cast<MetalDriver&>(getDriver());
    id<MTLDevice> device = metalDriver.getContext()->device;
    ASSERT_NE(device, nil);

    @autoreleasepool {
        // Intentionally provide sampler (binding 1) before uniform buffer (binding 0).
        DescriptorSetLayout layoutInfo;
        layoutInfo.descriptors.reserve(2);
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::SAMPLER_2D_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 1,
        });
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
        });

        MetalDescriptorSetLayout layout(std::move(layoutInfo));
        utils::FixedCapacityVector<MTLTextureType> const textureTypes = { MTLTextureType2D };
        id<MTLArgumentEncoder> layoutEncoder =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, textureTypes);
        ASSERT_NE(layoutEncoder, nil);

        // Compile the canonical sorted MSL argument buffer struct that MetalArgumentBuffer emits.
        NSError* error = nil;
        NSString* msl =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct Params { float4 color; };\n"
                 "struct spvDescriptorSetBuffer0 {\n"
                 "    constant Params* params [[id(0)]];\n"
                 "    texture2d<float> tex [[id(2)]];\n"
                 "    sampler texSmplr [[id(3)]];\n"
                 "};\n"
                 "fragment float4 fragMain(\n"
                 "        constant spvDescriptorSetBuffer0& args [[buffer(0)]]) {\n"
                 "    return args.params->color + args.tex.sample(args.texSmplr, float2(0.5));\n"
                 "}\n";
        id<MTLLibrary> library = [device newLibraryWithSource:msl options:nil error:&error];
        ASSERT_NE(library, nil) << (error ? error.localizedDescription.UTF8String : "");
        id<MTLFunction> fn = [library newFunctionWithName:@"fragMain"];
        ASSERT_NE(fn, nil);
        id<MTLArgumentEncoder> shaderEncoder = [fn newArgumentEncoderWithBufferIndex:0];
        ASSERT_NE(shaderEncoder, nil);
        ASSERT_EQ(layoutEncoder.encodedLength, shaderEncoder.encodedLength);

        id<MTLBuffer> ubo = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        ASSERT_NE(ubo, nil);
        MTLTextureDescriptor* texDesc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:4
                                                                  height:4
                                                               mipmapped:NO];
        texDesc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [device newTextureWithDescriptor:texDesc];
        ASSERT_NE(tex, nil);
        MTLSamplerDescriptor* smpDesc = [MTLSamplerDescriptor new];
        smpDesc.supportArgumentBuffers = YES;
        id<MTLSamplerState> smp = [device newSamplerStateWithDescriptor:smpDesc];
        ASSERT_NE(smp, nil);

        id<MTLBuffer> layoutArgBuf = [device newBufferWithLength:layoutEncoder.encodedLength
                                                         options:MTLResourceStorageModeShared];
        ASSERT_NE(layoutArgBuf, nil);
        [layoutEncoder setArgumentBuffer:layoutArgBuf offset:0];
        [layoutEncoder setBuffer:ubo offset:0 atIndex:0];
        [layoutEncoder setTexture:tex atIndex:2];
        [layoutEncoder setSamplerState:smp atIndex:3];

        id<MTLBuffer> shaderArgBuf = [device newBufferWithLength:shaderEncoder.encodedLength
                                                         options:MTLResourceStorageModeShared];
        ASSERT_NE(shaderArgBuf, nil);
        [shaderEncoder setArgumentBuffer:shaderArgBuf offset:0];
        [shaderEncoder setBuffer:ubo offset:0 atIndex:0];
        [shaderEncoder setTexture:tex atIndex:2];
        [shaderEncoder setSamplerState:smp atIndex:3];

        EXPECT_EQ(std::memcmp(layoutArgBuf.contents, shaderArgBuf.contents,
                          layoutEncoder.encodedLength),
                0);
    }
}

TEST_F(BackendTest, MetalDescriptorSetArgumentEncoderCacheChecksTextureTypesLength) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific argument encoder cache verification");

    auto& metalDriver = static_cast<MetalDriver&>(getDriver());
    id<MTLDevice> device = metalDriver.getContext()->device;
    ASSERT_NE(device, nil);

    @autoreleasepool {
        DescriptorSetLayout layoutInfo;
        layoutInfo.descriptors.reserve(2);
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::SAMPLER_2D_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
        });
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::SAMPLER_CUBE_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 1,
        });

        MetalDescriptorSetLayout layout(std::move(layoutInfo));

        utils::FixedCapacityVector<MTLTextureType> const twoTypes = {
            MTLTextureType2D, MTLTextureTypeCube
        };
        id<MTLArgumentEncoder> encTwo =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, twoTypes);
        ASSERT_NE(encTwo, nil);

        // Identical textureTypes must hit the cache.
        id<MTLArgumentEncoder> encTwoRepeat =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, twoTypes);
        EXPECT_EQ((__bridge const void*) encTwo, (__bridge const void*) encTwoRepeat);

        // A shorter prefix must NOT falsely match the cached longer textureTypes vector.
        utils::FixedCapacityVector<MTLTextureType> const oneType = { MTLTextureType2D };
        id<MTLArgumentEncoder> encOne =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, oneType);
        ASSERT_NE(encOne, nil);
        EXPECT_NE((__bridge const void*) encTwo, (__bridge const void*) encOne);

        // Switching back to twoTypes must not read out of bounds against the cached shorter vector.
        id<MTLArgumentEncoder> encTwoAgain =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, twoTypes);
        ASSERT_NE(encTwoAgain, nil);
        EXPECT_NE((__bridge const void*) encOne, (__bridge const void*) encTwoAgain);
    }
}

TEST_F(BackendTest, MetalDescriptorSetFinalizeSkipsNonSamplersForTextureTypes) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific descriptor set textureTypes verification");

    auto& metalDriver = static_cast<MetalDriver&>(getDriver());
    id<MTLDevice> device = metalDriver.getContext()->device;
    ASSERT_NE(device, nil);

    @autoreleasepool {
        // Mixed UBO (binding 0) + cubemap sampler (binding 1), supplied unsorted.
        DescriptorSetLayout layoutInfo;
        layoutInfo.descriptors.reserve(2);
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::SAMPLER_CUBE_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 1,
        });
        layoutInfo.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
        });

        MetalDescriptorSetLayout layout(std::move(layoutInfo));

        // Prime the cache using the documented contract: textureTypes contains ONLY sampler types
        // for this stage ({ MTLTextureTypeCube }).
        utils::FixedCapacityVector<MTLTextureType> const expectedTextureTypes = {
            MTLTextureTypeCube
        };
        id<MTLArgumentEncoder> expectedEncoder =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, expectedTextureTypes);
        ASSERT_NE(expectedEncoder, nil);

        MTLTextureDescriptor* cubeDesc =
                [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                      size:4
                                                                 mipmapped:NO];
        cubeDesc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cubeTexture = [device newTextureWithDescriptor:cubeDesc];
        ASSERT_NE(cubeTexture, nil);

        MetalDescriptorSet descriptorSet(&layout);
        descriptorSet.textures[1] = MetalDescriptorSet::TextureBinding{ cubeTexture, {} };

        id<MTLBuffer> argBuffer =
                descriptorSet.finalizeAndGetBuffer(&metalDriver, ShaderStage::FRAGMENT);
        ASSERT_NE(argBuffer, nil);

        // finalizeAndGetBuffer must have passed { MTLTextureTypeCube } (skipping the UBO at
        // binding 0), hitting the primed encoder without evicting it.
        id<MTLArgumentEncoder> afterEncoder =
                layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, expectedTextureTypes);
        EXPECT_EQ((__bridge const void*) afterEncoder, (__bridge const void*) expectedEncoder);
    }
}

TEST_F(BackendTest, MetalDescriptorSetEmptyLayoutReturnsNilEncoder) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific empty descriptor set layout verification");

    auto& metalDriver = static_cast<MetalDriver&>(getDriver());
    id<MTLDevice> device = metalDriver.getContext()->device;
    ASSERT_NE(device, nil);

    @autoreleasepool {
        MetalDescriptorSetLayout layout(DescriptorSetLayout{});
        EXPECT_TRUE(layout.getBindings().empty());
        EXPECT_EQ(layout.getDynamicOffsetCount(), 0u);
        utils::FixedCapacityVector<MTLTextureType> const emptyTypes;
        EXPECT_EQ(layout.getArgumentEncoder(device, ShaderStage::FRAGMENT, emptyTypes), nil);
    }
}

} // namespace test
