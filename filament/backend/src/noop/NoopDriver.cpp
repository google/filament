/*
 * Copyright (C) 2015 The Android Open Source Project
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

#include "noop/NoopDriver.h"

#include "CommandStreamDispatcher.h"

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Platform.h>

#include <utils/ImmutableCString.h>

#include <stdint.h>

namespace filament::backend {

Driver* NoopDriver::create() {
    Platform::DriverConfig driverConfig;
    return new NoopDriver(driverConfig);
}

NoopDriver::NoopDriver(const Platform::DriverConfig& driverConfig) noexcept
    : DriverBase(driverConfig) {
}

NoopDriver::~NoopDriver() noexcept = default;

Dispatcher NoopDriver::getDispatcher() const noexcept {
    return ConcreteDispatcher<NoopDriver>::make();
}

ShaderModel NoopDriver::getShaderModel() const noexcept {
#if defined(__ANDROID__) || defined(FILAMENT_IOS) || defined(__EMSCRIPTEN__)
    return ShaderModel::MOBILE;
#else
    return ShaderModel::DESKTOP;
#endif
}

utils::FixedCapacityVector<ShaderLanguage> NoopDriver::getShaderLanguages(
        ShaderLanguage /*preferredLanguage*/) const noexcept {
    return {
        ShaderLanguage::ESSL3,
        ShaderLanguage::ESSL1,
        ShaderLanguage::SPIRV,
        ShaderLanguage::MSL,
        ShaderLanguage::METAL_LIBRARY,
        ShaderLanguage::WGSL,
    };
}

// explicit instantiation of the Dispatcher
template class ConcreteDispatcher<NoopDriver>;


void NoopDriver::terminate() {
}

void NoopDriver::tick(int) {
}

void NoopDriver::beginFrame(int64_t monotonic_clock_ns,
        int64_t refreshIntervalNs, uint32_t frameId) {
}

void NoopDriver::setFrameScheduledCallback(Handle<HwSwapChain> sch,
        CallbackHandler* handler, FrameScheduledCallback&& callback, uint64_t flags) {

}

void NoopDriver::setFrameCompletedCallback(Handle<HwSwapChain> sch,
        CallbackHandler* handler, utils::Invocable<void(void)>&& callback) {

}

bool NoopDriver::isPresentationTimeSupported() {
    return false;
}

void NoopDriver::setPresentationTime(int64_t monotonic_clock_ns) {
}

void NoopDriver::endFrame(uint32_t frameId) {
}

void NoopDriver::skipFrame(SkipFrameFlags) {
}

void NoopDriver::flush(int) {
}

void NoopDriver::finish(int) {
}

void NoopDriver::destroyRenderPrimitive(Handle<HwRenderPrimitive> rph) {
}

void NoopDriver::destroyVertexBufferInfo(Handle<HwVertexBufferInfo> vbih) {
}

void NoopDriver::destroyVertexBuffer(Handle<HwVertexBuffer> vbh) {
}

void NoopDriver::destroyIndexBuffer(Handle<HwIndexBuffer> ibh) {
}

void NoopDriver::destroyBufferObject(Handle<HwBufferObject> boh) {
}

void NoopDriver::destroyTexture(Handle<HwTexture> th) {
}

void NoopDriver::destroyProgram(Handle<HwProgram> ph) {
}

void NoopDriver::destroyRenderTarget(Handle<HwRenderTarget> rth) {
}

void NoopDriver::destroySwapChain(Handle<HwSwapChain> sch) {
}

void NoopDriver::setFrameRate(Handle<HwSwapChain>, float,
        Platform::FrameRateCompatibility, Platform::ChangeFrameRateStrategy) {
}

void NoopDriver::destroyStream(Handle<HwStream> sh) {
}

void NoopDriver::destroySync(Handle<HwSync> sh) {
}

void NoopDriver::destroyTimerQuery(Handle<HwTimerQuery> tqh) {
}

void NoopDriver::destroyDescriptorSetLayout(Handle<HwDescriptorSetLayout> tqh) {
}

void NoopDriver::destroyDescriptorSet(Handle<HwDescriptorSet> tqh) {
}

Handle<HwStream> NoopDriver::createStreamNative(void* nativeStream, utils::ImmutableCString tag) {
    return {};
}

Handle<HwStream> NoopDriver::createStreamAcquired(utils::ImmutableCString tag) {
    return {};
}

void NoopDriver::setAcquiredImage(Handle<HwStream> sh, void* image, const math::mat3f& transform,
        CallbackHandler* handler, StreamCallback cb, void* userData) {
}

void NoopDriver::setStreamDimensions(Handle<HwStream> sh, uint32_t width, uint32_t height) {
}

int64_t NoopDriver::getStreamTimestamp(Handle<HwStream> sh) {
    return 0;
}

void NoopDriver::updateStreams(CommandStream* driver) {
}

void NoopDriver::getPlatformSync(Handle<HwSync> sh, CallbackHandler* handler,
        Platform::SyncCallback cb, void* userData) {
}

void NoopDriver::destroyFence(Handle<HwFence> fh) {
}

void NoopDriver::fenceCancel(FenceHandle fh) {
}

FenceStatus NoopDriver::getFenceStatus(Handle<HwFence> fh) {
    return FenceStatus::CONDITION_SATISFIED;
}

FenceStatus NoopDriver::fenceWait(Handle<HwFence> fh, uint64_t timeout) {
    return FenceStatus::ERROR;
}

// We create all textures using VK_IMAGE_TILING_OPTIMAL, so our definition of "supported" is that
// the GPU supports the given texture format with non-zero optimal tiling features.
bool NoopDriver::isTextureFormatSupported(TextureFormat format) {
    return true;
}

bool NoopDriver::isTextureSwizzleSupported() {
    return true;
}

bool NoopDriver::isTextureFormatMipmappable(TextureFormat format) {
    return true;
}

bool NoopDriver::isTextureFormatFilterable(TextureFormat format) {
    return true;
}

bool NoopDriver::isRenderTargetFormatSupported(TextureFormat format) {
    return true;
}

bool NoopDriver::isFrameBufferFetchSupported() {
    return false;
}

bool NoopDriver::isFrameBufferFetchMultiSampleSupported() {
    return false; // TODO: add support for MS framebuffer_fetch
}

bool NoopDriver::isFrameTimeSupported() {
    return false;
}

bool NoopDriver::isAutoDepthResolveSupported() {
    return true;
}

bool NoopDriver::isSRGBSwapChainSupported() {
    return false;
}

bool NoopDriver::isMSAASwapChainSupported(uint32_t) {
    return false;
}

bool NoopDriver::isProtectedContentSupported() {
    return false;
}


bool NoopDriver::isStereoSupported() {
    return false;
}

bool NoopDriver::isParallelShaderCompileSupported() {
    return false;
}

bool NoopDriver::isDepthStencilResolveSupported() {
    return true;
}

bool NoopDriver::isDepthStencilBlitSupported(TextureFormat format) {
    return true;
}

bool NoopDriver::isProtectedTexturesSupported() {
    return true;
}

bool NoopDriver::isDepthClampSupported() {
    return false;
}

bool NoopDriver::isAsynchronousModeEnabled() {
    return false;
}

bool NoopDriver::isWorkaroundNeeded(Workaround) {
    return false;
}

FeatureLevel NoopDriver::getFeatureLevel() {
    return FeatureLevel::FEATURE_LEVEL_1;
}

math::float2 NoopDriver::getClipSpaceParams() {
    return math::float2{ 1.0f, 0.0f };
}

uint8_t NoopDriver::getMaxDrawBuffers() {
    return MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT;
}

size_t NoopDriver::getMaxUniformBufferSize() {
    return 16384u;
}

size_t NoopDriver::getMaxTextureSize(SamplerType target) {
    // NoopDriver is being actively used for other purposes.  This needs to be resolved before we
    // can change it to 2048. b/406832484
    return 16384u;
}

size_t NoopDriver::getMaxArrayTextureLayers() {
    return 256u;
}

size_t NoopDriver::getMaxTextureCount(ShaderStage const stage) {
    auto const& caps = FEATURE_LEVEL_CAPS[+FeatureLevel::FEATURE_LEVEL_3];
    return stage == ShaderStage::VERTEX ? caps.MAX_VERTEX_SAMPLER_COUNT
                                        : caps.MAX_FRAGMENT_SAMPLER_COUNT;
}

size_t NoopDriver::getMaxSamplerCount(ShaderStage const stage) {
    return getMaxTextureCount(stage);
}

size_t NoopDriver::getExternalTextureCost() {
    return 1;
}

size_t NoopDriver::getExternalSamplerCost() {
    return 1;
}

size_t NoopDriver::getUniformBufferOffsetAlignment() {
    return 256u;
}

void NoopDriver::updateIndexBuffer(Handle<HwIndexBuffer> ibh, BufferDescriptor&& p,
        uint32_t byteOffset) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::updateBufferObject(Handle<HwBufferObject> ibh, BufferDescriptor&& p,
        uint32_t byteOffset) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::updateBufferObjectUnsynchronized(Handle<HwBufferObject> ibh, BufferDescriptor&& p,
        uint32_t byteOffset) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::resetBufferObject(Handle<HwBufferObject> boh) {
}

void NoopDriver::setVertexBufferObject(Handle<HwVertexBuffer> vbh, uint32_t index,
        Handle<HwBufferObject> boh) {
}

void NoopDriver::update3DImage(Handle<HwTexture> th,
        uint32_t level, uint32_t xoffset, uint32_t yoffset, uint32_t zoffset,
        uint32_t width, uint32_t height, uint32_t depth,
        PixelBufferDescriptor&& data) {
    scheduleDestroy(std::move(data));
}

void NoopDriver::setupExternalImage2(Platform::ExternalImageHandleRef image) {
}

void NoopDriver::setupExternalImage(void* image) {
}

TimerQueryResult NoopDriver::getTimerQueryValue(Handle<HwTimerQuery> tqh, uint64_t* elapsedTime) {
    return TimerQueryResult::ERROR;
}

void NoopDriver::setExternalStream(Handle<HwTexture> th, Handle<HwStream> sh) {
}

void NoopDriver::generateMipmaps(Handle<HwTexture> th) { }

void NoopDriver::compilePrograms(CompilerPriorityQueue priority,
        CallbackHandler* handler, CallbackHandler::Callback callback, void* user) {
    if (callback) {
        scheduleCallback(handler, user, callback);
    }
}

void NoopDriver::beginRenderPass(Handle<HwRenderTarget> rth, const RenderPassParams& params) {
}

void NoopDriver::endRenderPass(int) {
}

void NoopDriver::nextSubpass(int) {
}

void NoopDriver::makeCurrent(Handle<HwSwapChain> drawSch, Handle<HwSwapChain> readSch) {
}

void NoopDriver::commit(Handle<HwSwapChain> sch) {
}

void NoopDriver::setPushConstant(ShaderStage stage, uint8_t index,
        PushConstantVariant value) {
}

void NoopDriver::insertEventMarker(char const* string) {
}

void NoopDriver::pushGroupMarker(char const* string) {
}

void NoopDriver::popGroupMarker(int) {
}

void NoopDriver::startCapture(int) {
}

void NoopDriver::stopCapture(int) {
}

void NoopDriver::readPixels(Handle<HwRenderTarget> src,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        PixelBufferDescriptor&& p) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::readTexture(Handle<HwTexture> src, uint8_t level, uint16_t layer, uint32_t x,
        uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& p) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::readBufferSubData(BufferObjectHandle boh,
        uint32_t offset, uint32_t size, BufferDescriptor&& p) {
    scheduleDestroy(std::move(p));
}

void NoopDriver::blitDEPRECATED(TargetBufferFlags buffers,
        Handle<HwRenderTarget> dst, Viewport dstRect,
        Handle<HwRenderTarget> src, Viewport srcRect,
        SamplerMagFilter filter) {
}

void NoopDriver::resolve(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer) {
}

void NoopDriver::blit(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer, math::uint2 dstOrigin,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer, math::uint2 srcOrigin,
        math::uint2 size) {
}

void NoopDriver::bindPipeline(PipelineState const& pipelineState) {
}

void NoopDriver::bindRenderPrimitive(Handle<HwRenderPrimitive> rph) {
}

void NoopDriver::draw2(uint32_t indexOffset, uint32_t indexCount, uint32_t instanceCount) {
}

void NoopDriver::drawArrays(uint32_t vertexOffset, uint32_t vertexCount,
        uint32_t instanceCount) {
}

void NoopDriver::draw(PipelineState pipelineState, Handle<HwRenderPrimitive> rph,
        uint32_t indexOffset, uint32_t indexCount, uint32_t instanceCount) {
}

void NoopDriver::dispatchCompute(Handle<HwProgram> program, math::uint3 workGroupCount) {
}

void NoopDriver::scissor(
        Viewport scissor) {
}

void NoopDriver::beginTimerQuery(Handle<HwTimerQuery> tqh) {
}

void NoopDriver::endTimerQuery(Handle<HwTimerQuery> tqh) {
}

void NoopDriver::resetState(int) {
}

void NoopDriver::updateDescriptorSetBuffer(
        DescriptorSetHandle dsh,
        descriptor_binding_t binding,
        BufferObjectHandle boh,
        uint32_t offset,
        uint32_t size) {
}

void NoopDriver::updateDescriptorSetTexture(
        DescriptorSetHandle dsh,
        descriptor_binding_t binding,
        TextureHandle th,
        SamplerParams params) {
}

void NoopDriver::bindDescriptorSet(
        DescriptorSetHandle dsh,
        descriptor_set_t set,
        DescriptorSetOffsetArray&& offsets) {
}

void NoopDriver::unmapBuffer(MemoryMappedBufferHandle mmbh) {
}

void NoopDriver::copyToMemoryMappedBuffer(MemoryMappedBufferHandle mmbh, size_t offset,
        BufferDescriptor&& data) {
}

bool NoopDriver::isCompositorTimingSupported() {
    return false;
}

bool NoopDriver::queryCompositorTiming(backend::SwapChainHandle swapChain,
        backend::CompositorTiming* outCompositorTiming) {
    return false;
}

bool NoopDriver::queryFrameTimestamps(SwapChainHandle swapChain, uint64_t frameId,
        FrameTimestamps* outFrameTimestamps) {
    return false;
}

SurfaceTransform NoopDriver::getSwapChainPreTransform(SwapChainHandle) {
    return SurfaceTransform::IDENTITY;
}

bool NoopDriver::cancelAsyncJob(AsyncCallId jobId) {
    return false;
}

} // namespace filament
