/*
 * Copyright (C) 2021 The Android Open Source Project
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

#if defined(_MSC_VER)
#pragma warning( push )
#pragma warning( disable : 26812) // Unscoped enums
#endif

#include "VulkanCommands.h"

#include "VulkanConstants.h"
#include "VulkanContext.h"
#include "VulkanTexture.h"

#include "vulkan/utils/Image.h"

#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/Log.h>
#include <utils/Panic.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <utility>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

using Timestamp = VulkanGroupMarkers::Timestamp;

inline bool isGroupMarkerEnabled(VulkanContext const& context) {
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    return true;
#else
    return context.isDebugUtilsNamesEnabled();
#endif
}

VkCommandBuffer createCommandBuffer(VkDevice device, VkCommandPool pool) {
    VkCommandBuffer cmdbuffer;
    // Create the low-level command buffer.
    VkCommandBufferAllocateInfo const allocateInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    // The buffer allocated here will be implicitly reset when vkBeginCommandBuffer is called.
    // We don't need to deallocate since destroying the pool will free all of the buffers.
    vkAllocateCommandBuffers(device, &allocateInfo, &cmdbuffer);
    return cmdbuffer;
}

constexpr size_t MAX_UPLOAD_BOXES_PER_SUBRESOURCE = 64;

inline bool boxesOverlap(VkOffset3D const& aMin, VkOffset3D const& aMax,
        VkOffset3D const& bMin, VkOffset3D const& bMax) noexcept {
    return aMin.x < bMax.x && bMin.x < aMax.x &&
           aMin.y < bMax.y && bMin.y < aMax.y &&
           aMin.z < bMax.z && bMin.z < aMax.z;
}

inline void expandBox(VkOffset3D& minA, VkOffset3D& maxA,
        VkOffset3D const& minB, VkOffset3D const& maxB) noexcept {
    minA.x = std::min(minA.x, minB.x);
    minA.y = std::min(minA.y, minB.y);
    minA.z = std::min(minA.z, minB.z);
    maxA.x = std::max(maxA.x, maxB.x);
    maxA.y = std::max(maxA.y, maxB.y);
    maxA.z = std::max(maxA.z, maxB.z);
}

inline bool tryExactMergeBox(VkOffset3D& aMin, VkOffset3D& aMax,
        VkOffset3D const& bMin, VkOffset3D const& bMax) noexcept {
    bool const sameX = aMin.x == bMin.x && aMax.x == bMax.x;
    bool const sameY = aMin.y == bMin.y && aMax.y == bMax.y;
    bool const sameZ = aMin.z == bMin.z && aMax.z == bMax.z;
    if ((sameY && sameZ && (aMax.x == bMin.x || bMax.x == aMin.x)) ||
            (sameX && sameZ && (aMax.y == bMin.y || bMax.y == aMin.y)) ||
            (sameX && sameY && (aMax.z == bMin.z || bMax.z == aMin.z))) {
        expandBox(aMin, aMax, bMin, bMax);
        return true;
    }
    return false;
}

} // anonymous namespace

void VulkanGroupMarkers::push(CString const& marker, Timestamp start) noexcept {
    mMarkers.push_back({marker,
        start.time_since_epoch().count() > 0.0
        ? start
        : std::chrono::high_resolution_clock::now()});
}

std::pair<CString, Timestamp> VulkanGroupMarkers::pop() noexcept {
    auto ret = mMarkers.back();
    mMarkers.pop_back();
    return ret;
}

std::pair<CString, Timestamp> VulkanGroupMarkers::pop_bottom() noexcept {
    auto ret = mMarkers.front();
    mMarkers.pop_front();
    return ret;
}

std::pair<CString, Timestamp> const& VulkanGroupMarkers::top() const {
    assert_invariant(!empty());
    return mMarkers.back();
}

bool VulkanGroupMarkers::empty() const noexcept { return mMarkers.empty(); }

VulkanCommandBuffer::VulkanCommandBuffer(VulkanContext const& context,
        VulkanFencePool& fencePool, VkDevice device, VkQueue queue,
        VkCommandPool pool, VulkanSemaphoreManager* semaphoreManager,
        bool isProtected)
    : mContext(context),
      mFencePool(fencePool),
      mMarkerCount(0),
      mIsProtected(isProtected),
      mQueue(queue),
      mSemaphoreManager(semaphoreManager),
      mBuffer(createCommandBuffer(device, pool)),
      mSubmission(semaphoreManager->acquire()),
      mAge(0) {
    mFenceStatus = mFencePool.acquireFenceStatus();
}

void VulkanCommandBuffer::reset() noexcept {
    mMarkerCount = 0;
    mPendingTextureUploads.clear();
    mPendingUploadBoxes.clear();
    mResources.clear();
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    mAge = 0; // 0 is an invalid age
    mSubmission = mSemaphoreManager->acquire();

    // Internally we use the VK_INCOMPLETE status to mean "not yet submitted". When this fence
    // gets, gets submitted, its status changes to VK_NOT_READY. Finally, when the GPU actually
    // finishes executing the command buffer, the status changes to VK_SUCCESS.
    // The old fenceStatus may be held by other processes, so we simply create a new one when
    // resetting.
    mFenceStatus = mFencePool.acquireFenceStatus();
}

void VulkanCommandBuffer::pushMarker(char const* marker) noexcept {
    if (mContext.isDebugUtilsEnabled()) {
        VkDebugUtilsLabelEXT labelInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
                .pLabelName = marker,
                .color = {0, 1, 0, 1},
        };
        vkCmdBeginDebugUtilsLabelEXT(mBuffer, &labelInfo);
    } else if (mContext.isDebugMarkersSupported()) {
        VkDebugMarkerMarkerInfoEXT markerInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_MARKER_MARKER_INFO_EXT,
                .pMarkerName = marker,
                .color = {0.0f, 1.0f, 0.0f, 1.0f},
        };
        vkCmdDebugMarkerBeginEXT(mBuffer, &markerInfo);
    }
    mMarkerCount++;
}

void VulkanCommandBuffer::popMarker() noexcept{
    assert_invariant(mMarkerCount > 0);
    if (mContext.isDebugUtilsEnabled()) {
        vkCmdEndDebugUtilsLabelEXT(mBuffer);
    } else if (mContext.isDebugMarkersSupported()) {
        vkCmdDebugMarkerEndEXT(mBuffer);
    }
    mMarkerCount--;
}

void VulkanCommandBuffer::insertEvent(char const* marker) noexcept {
    if (mContext.isDebugUtilsEnabled()) {
        VkDebugUtilsLabelEXT labelInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
                .pLabelName = marker,
                .color = {1, 1, 0, 1},
        };
        vkCmdInsertDebugUtilsLabelEXT(mBuffer, &labelInfo);
    } else if (mContext.isDebugMarkersSupported()) {
        VkDebugMarkerMarkerInfoEXT markerInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_MARKER_MARKER_INFO_EXT,
                .pMarkerName = marker,
                .color = {0.0f, 1.0f, 0.0f, 1.0f},
        };
        vkCmdDebugMarkerInsertEXT(mBuffer, &markerInfo);
    }
}

void VulkanCommandBuffer::begin(uint64_t age) noexcept {
    mAge = age;
    // Begin writing into the command buffer.
    VkCommandBufferBeginInfo const binfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(mBuffer, &binfo);
}

void VulkanCommandBuffer::prepareTextureUpload(VulkanTexture* texture,
        VkImageSubresourceRange const& range, VkOffset3D minOffset, VkOffset3D maxOffset) {
    assert_invariant(texture);
    assert_invariant(range.levelCount == 1);
    assert_invariant(range.layerCount > 0);

    VkImage const vkImage = texture->getVkImage();
    uint32_t const mipLevel = range.baseMipLevel;
    uint32_t const firstLayer = range.baseArrayLayer;
    uint32_t const lastLayer = firstLayer + range.layerCount;

    enum class LayerBarrierKind : uint8_t {
        NONE,
        TRANSITION,
        WAW,
    };

    fvkutils::ImageBarrierBatch barriers;
    LayerBarrierKind runKind = LayerBarrierKind::NONE;
    VulkanLayout runOldLayout = VulkanLayout::UNDEFINED;
    uint32_t runStart = firstLayer;

    auto flushRun = [&](uint32_t endLayer) {
        if (runKind == LayerBarrierKind::NONE || endLayer <= runStart) {
            return;
        }
        VkImageSubresourceRange const subRange = {
            .aspectMask = range.aspectMask,
            .baseMipLevel = mipLevel,
            .levelCount = 1,
            .baseArrayLayer = runStart,
            .layerCount = endLayer - runStart,
        };
        if (runKind == LayerBarrierKind::TRANSITION) {
            barriers.addTransition({
                .image = vkImage,
                .oldLayout = runOldLayout,
                .newLayout = VulkanLayout::TRANSFER_DST,
                .subresources = subRange,
            });
        } else {
            barriers.addBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = vkImage,
                .subresourceRange = subRange,
            });
        }
    };

    for (uint32_t layer = firstLayer; layer < lastLayer; ++layer) {
        VulkanLayout const curLayout = texture->getLayout(layer, mipLevel);
        LayerBarrierKind kind = LayerBarrierKind::NONE;

        if (curLayout != VulkanLayout::TRANSFER_DST) {
            VulkanLayout const targetLayout =
                    (curLayout == VulkanLayout::UNDEFINED) ? texture->getDefaultLayout() : curLayout;
            mPendingTextureUploads.push_back({
                .texture = texture,
                .image = vkImage,
                .aspectMask = range.aspectMask,
                .baseMipLevel = mipLevel,
                .levelCount = 1,
                .baseArrayLayer = layer,
                .layerCount = 1,
                .targetLayout = targetLayout,
            });
            mPendingUploadBoxes.push_back({ vkImage, mipLevel, layer, minOffset, maxOffset });
            kind = LayerBarrierKind::TRANSITION;
        } else {
            bool foundExisting = false;
            for (auto const& e : mPendingTextureUploads) {
                if (e.image == vkImage && e.baseMipLevel == mipLevel &&
                        e.baseArrayLayer == layer) {
                    foundExisting = true;
                    break;
                }
            }
            if (UTILS_UNLIKELY(!foundExisting)) {
                mPendingTextureUploads.push_back({
                    .texture = texture,
                    .image = vkImage,
                    .aspectMask = range.aspectMask,
                    .baseMipLevel = mipLevel,
                    .levelCount = 1,
                    .baseArrayLayer = layer,
                    .layerCount = 1,
                    .targetLayout = texture->getDefaultLayout(),
                });
                mPendingUploadBoxes.push_back({ vkImage, mipLevel, layer, minOffset, maxOffset });
                kind = LayerBarrierKind::WAW;
            } else {
                bool overlaps = false;
                for (auto const& b : mPendingUploadBoxes) {
                    if (b.image == vkImage && b.mipLevel == mipLevel && b.layer == layer &&
                            boxesOverlap(b.min, b.max, minOffset, maxOffset)) {
                        overlaps = true;
                        break;
                    }
                }
                if (overlaps) {
                    // The WAW barrier synchronizes all prior transfer writes to this subresource,
                    // so only the new write box needs to be retained afterwards.
                    size_t write = 0;
                    for (size_t i = 0; i < mPendingUploadBoxes.size(); ++i) {
                        auto const& b = mPendingUploadBoxes[i];
                        if (b.image != vkImage || b.mipLevel != mipLevel || b.layer != layer) {
                            mPendingUploadBoxes[write++] = b;
                        }
                    }
                    mPendingUploadBoxes.erase(
                            mPendingUploadBoxes.begin() + ptrdiff_t(write),
                            mPendingUploadBoxes.end());
                    mPendingUploadBoxes.push_back({ vkImage, mipLevel, layer, minOffset, maxOffset });
                    kind = LayerBarrierKind::WAW;
                } else {
                    VkOffset3D curMin = minOffset;
                    VkOffset3D curMax = maxOffset;
                    for (size_t i = 0; i < mPendingUploadBoxes.size();) {
                        auto const& b = mPendingUploadBoxes[i];
                        if (b.image == vkImage && b.mipLevel == mipLevel && b.layer == layer &&
                                tryExactMergeBox(curMin, curMax, b.min, b.max)) {
                            mPendingUploadBoxes[i] = mPendingUploadBoxes.back();
                            mPendingUploadBoxes.pop_back();
                            i = 0;
                        } else {
                            ++i;
                        }
                    }

                    size_t subresourceBoxes = 0;
                    size_t firstBoxIdx = 0;
                    for (size_t i = 0; i < mPendingUploadBoxes.size(); ++i) {
                        auto const& b = mPendingUploadBoxes[i];
                        if (b.image == vkImage && b.mipLevel == mipLevel && b.layer == layer) {
                            if (subresourceBoxes == 0) {
                                firstBoxIdx = i;
                            }
                            ++subresourceBoxes;
                        }
                    }
                    if (UTILS_UNLIKELY(subresourceBoxes >= MAX_UPLOAD_BOXES_PER_SUBRESOURCE)) {
                        // Conservatively collapse into a single union bounding box to keep
                        // overlap checks bounded.
                        auto& dstBox = mPendingUploadBoxes[firstBoxIdx];
                        expandBox(dstBox.min, dstBox.max, curMin, curMax);
                        size_t write = firstBoxIdx + 1;
                        for (size_t i = firstBoxIdx + 1; i < mPendingUploadBoxes.size(); ++i) {
                            auto const& b = mPendingUploadBoxes[i];
                            if (b.image == vkImage && b.mipLevel == mipLevel && b.layer == layer) {
                                expandBox(dstBox.min, dstBox.max, b.min, b.max);
                            } else {
                                mPendingUploadBoxes[write++] = b;
                            }
                        }
                        mPendingUploadBoxes.erase(
                                mPendingUploadBoxes.begin() + ptrdiff_t(write),
                                mPendingUploadBoxes.end());
                    } else {
                        mPendingUploadBoxes.push_back({ vkImage, mipLevel, layer, curMin, curMax });
                    }
                }
            }
        }

        if (kind != runKind || (kind == LayerBarrierKind::TRANSITION && curLayout != runOldLayout)) {
            flushRun(layer);
            runStart = layer;
            runKind = kind;
            runOldLayout = curLayout;
        }
    }
    flushRun(lastLayer);

    barriers.flush(mBuffer);
    texture->setLayout(range, VulkanLayout::TRANSFER_DST);
}

void VulkanCommandBuffer::flushPendingTextureUploads() {
    if (UTILS_LIKELY(mPendingTextureUploads.empty())) {
        return;
    }

    auto const compareCommon = [](PendingTextureUpload const& a,
                                       PendingTextureUpload const& b) -> int {
        if (a.image != b.image) return a.image < b.image ? -1 : 1;
        if (a.targetLayout != b.targetLayout) return a.targetLayout < b.targetLayout ? -1 : 1;
        if (a.aspectMask != b.aspectMask) return a.aspectMask < b.aspectMask ? -1 : 1;
        return 0;
    };

    // Phase 1: Sort by (common, mip, layer) and coalesce contiguous layers in-place.
    if (mPendingTextureUploads.size() > 1) {
        std::qsort(mPendingTextureUploads.data(), mPendingTextureUploads.size(),
                sizeof(PendingTextureUpload),
                [](void const* lhs, void const* rhs) -> int {
                    auto const& a = *static_cast<PendingTextureUpload const*>(lhs);
                    auto const& b = *static_cast<PendingTextureUpload const*>(rhs);
                    if (a.image != b.image) return a.image < b.image ? -1 : 1;
                    if (a.targetLayout != b.targetLayout) {
                        return a.targetLayout < b.targetLayout ? -1 : 1;
                    }
                    if (a.aspectMask != b.aspectMask) return a.aspectMask < b.aspectMask ? -1 : 1;
                    if (a.baseMipLevel != b.baseMipLevel) {
                        return a.baseMipLevel < b.baseMipLevel ? -1 : 1;
                    }
                    return (a.baseArrayLayer > b.baseArrayLayer) -
                           (a.baseArrayLayer < b.baseArrayLayer);
                });
    }

    size_t count = 0;
    for (size_t i = 0; i < mPendingTextureUploads.size(); ++i) {
        auto const& cur = mPendingTextureUploads[i];
        if (count > 0) {
            auto& prev = mPendingTextureUploads[count - 1];
            if (compareCommon(prev, cur) == 0 &&
                    prev.baseMipLevel == cur.baseMipLevel &&
                    prev.baseArrayLayer + prev.layerCount == cur.baseArrayLayer) {
                prev.layerCount += cur.layerCount;
                continue;
            }
        }
        mPendingTextureUploads[count++] = cur;
    }

    // Phase 2: Sort by (common, layerRange, mip) and coalesce contiguous mips in-place.
    if (count > 1) {
        std::qsort(mPendingTextureUploads.data(), count, sizeof(PendingTextureUpload),
                [](void const* lhs, void const* rhs) -> int {
                    auto const& a = *static_cast<PendingTextureUpload const*>(lhs);
                    auto const& b = *static_cast<PendingTextureUpload const*>(rhs);
                    if (a.image != b.image) return a.image < b.image ? -1 : 1;
                    if (a.targetLayout != b.targetLayout) {
                        return a.targetLayout < b.targetLayout ? -1 : 1;
                    }
                    if (a.aspectMask != b.aspectMask) return a.aspectMask < b.aspectMask ? -1 : 1;
                    if (a.baseArrayLayer != b.baseArrayLayer) {
                        return a.baseArrayLayer < b.baseArrayLayer ? -1 : 1;
                    }
                    if (a.layerCount != b.layerCount) return a.layerCount < b.layerCount ? -1 : 1;
                    return (a.baseMipLevel > b.baseMipLevel) - (a.baseMipLevel < b.baseMipLevel);
                });
    }

    size_t write = 0;
    for (size_t i = 0; i < count; ++i) {
        auto const& cur = mPendingTextureUploads[i];
        if (write > 0) {
            auto& prev = mPendingTextureUploads[write - 1];
            if (compareCommon(prev, cur) == 0 &&
                    prev.baseArrayLayer == cur.baseArrayLayer &&
                    prev.layerCount == cur.layerCount &&
                    prev.baseMipLevel + prev.levelCount == cur.baseMipLevel) {
                prev.levelCount += cur.levelCount;
                continue;
            }
        }
        mPendingTextureUploads[write++] = cur;
    }

    fvkutils::ImageBarrierBatch batch;
    for (size_t i = 0; i < write; ++i) {
        auto const& item = mPendingTextureUploads[i];
        VkImageSubresourceRange const subRange = {
            .aspectMask = item.aspectMask,
            .baseMipLevel = item.baseMipLevel,
            .levelCount = item.levelCount,
            .baseArrayLayer = item.baseArrayLayer,
            .layerCount = item.layerCount,
        };
        batch.addTransition({
            .image = item.image,
            .oldLayout = VulkanLayout::TRANSFER_DST,
            .newLayout = item.targetLayout,
            .subresources = subRange,
        });
        item.texture->setLayout(subRange, item.targetLayout);
    }

    batch.flush(mBuffer);
    mPendingTextureUploads.clear();
    mPendingUploadBoxes.clear();
}

void VulkanCommandBuffer::consumePendingTextureUploads(VkImage image,
        VkImageSubresourceRange const& range) {
    if (mPendingTextureUploads.empty()) {
        return;
    }
    uint32_t const firstLevel = range.baseMipLevel;
    uint32_t const lastLevel = firstLevel + range.levelCount;
    uint32_t const firstLayer = range.baseArrayLayer;
    uint32_t const lastLayer = firstLayer + range.layerCount;

    size_t writeUploads = 0;
    for (size_t i = 0; i < mPendingTextureUploads.size(); ++i) {
        auto const& e = mPendingTextureUploads[i];
        if (e.image != image || e.baseMipLevel < firstLevel || e.baseMipLevel >= lastLevel ||
                e.baseArrayLayer < firstLayer || e.baseArrayLayer >= lastLayer) {
            mPendingTextureUploads[writeUploads++] = e;
        }
    }
    mPendingTextureUploads.erase(
            mPendingTextureUploads.begin() + ptrdiff_t(writeUploads),
            mPendingTextureUploads.end());

    size_t writeBoxes = 0;
    for (size_t i = 0; i < mPendingUploadBoxes.size(); ++i) {
        auto const& b = mPendingUploadBoxes[i];
        if (b.image != image || b.mipLevel < firstLevel || b.mipLevel >= lastLevel ||
                b.layer < firstLayer || b.layer >= lastLayer) {
            mPendingUploadBoxes[writeBoxes++] = b;
        }
    }
    mPendingUploadBoxes.erase(
            mPendingUploadBoxes.begin() + ptrdiff_t(writeBoxes),
            mPendingUploadBoxes.end());
}

fvkmemory::resource_ptr<VulkanSemaphore> VulkanCommandBuffer::submit() {
    flushPendingTextureUploads();

    while (mMarkerCount > 0) {
        popMarker();
    }

    vkEndCommandBuffer(mBuffer);

    VkSemaphore submissionSemaphore = mSubmission->getVkSemaphore();
    VkSubmitInfo submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = mWaitSemaphores.size(),
        .pWaitSemaphores = mWaitSemaphores.data(),
        .pWaitDstStageMask = mWaitSemaphoreStages.data(),
        .commandBufferCount = 1u,
        .pCommandBuffers = &mBuffer,
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &submissionSemaphore,
    };
    // add submit protection if needed
    VkProtectedSubmitInfo protectedSubmitInfo{
        .sType = VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO,
        .protectedSubmit = VK_TRUE,
    };

    if (mIsProtected) {
        submitInfo.pNext = &protectedSubmitInfo;
    }

#if FVK_ENABLED(FVK_DEBUG_COMMAND_BUFFER)
    FVK_LOGI << "Submitting cmdbuffer=" << mBuffer
             << " wait=(";
    for (size_t s = 0, count = mWaitSemaphores.size(); s < count; ++s) {
        FVK_LOGI << "\tsemaphore=" << mWaitSemaphores[s] << "|stage="
                 << mWaitSemaphoreStages[s]
                 << (s <  mWaitSemaphores.size() - 1 ? "\n" : "");
    }
    FVK_LOGI << ") "
             << " signal=" << submissionSemaphore
             << " fence=" << getVkFence();
#endif

    VkResult const result =
        vkQueueSubmit(mQueue, 1, &submitInfo, getVkFence());

#if FVK_ENABLED(FVK_DEBUG_COMMAND_BUFFER)
    if (result != VK_SUCCESS) {
        FVK_LOGD << "Failed command buffer submission result: " << result;
    }
#endif
    assert_invariant(result == VK_SUCCESS);
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
        static bool sLoggedSubmitError = false;
        if (!sLoggedSubmitError) {
            sLoggedSubmitError = true;
            FVK_LOGE << "vkQueueSubmit failed with error=" << static_cast<int32_t>(result)
                     << "; dropping command buffer.";
        }
        mFenceStatus->fail(result < 0 ? result : VK_ERROR_UNKNOWN);
        return {};
    }
    mFenceStatus->markSubmitted();
    return mSubmission;
}

CommandBufferPool::CommandBufferPool(VulkanContext const& context, VkDevice device, VkQueue queue,
        uint8_t queueFamilyIndex, VulkanSemaphoreManager* semaphoreManager, bool isProtected,
        fvkutils::CommandBufferAgeCounter& ageCounter, std::function<void()> drainAllPools)
    : mDevice(device),
      mRecording(INVALID),
      mFencePool(context, device, CAPACITY),
      mCounter(ageCounter),
      mDrainAllPools(std::move(drainAllPools)) {
    VkCommandPoolCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                 VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                (isProtected ? VK_COMMAND_POOL_CREATE_PROTECTED_BIT : 0u),
        .queueFamilyIndex = queueFamilyIndex,
    };
    vkCreateCommandPool(device, &createInfo, VKALLOC, &mPool);

    for (size_t i = 0; i < CAPACITY; ++i) {
        mBuffers.emplace_back(std::make_unique<VulkanCommandBuffer>(
                context, mFencePool, device, queue, mPool, semaphoreManager, isProtected));
    }
}

CommandBufferPool::~CommandBufferPool() {
    wait();
    gc();
    vkDestroyCommandPool(mDevice, mPool, VKALLOC);
    mFencePool.terminate();
}

VulkanCommandBuffer& CommandBufferPool::getRecording() {
    if (isRecording()) {
        return *mBuffers[mRecording];
    }

    auto const findNext = [this]() {
        auto freeBuffers = ~mSubmitted;
        if (auto ind = freeBuffers.firstSetBit(); ind < CAPACITY) {
            return int8_t(ind);
        }
        return INVALID;
    };

    while ((mRecording = findNext()) == INVALID) {
        wait();
        gc();
    }

    // The age window is shared with the other pool and only advances once the oldest in-flight
    // age is released, so a free slot here does not imply room in the counter. Retire the
    // completed buffers of every pool first; count() hard-fails otherwise.
    if (UTILS_UNLIKELY(!mCounter.hasCapacity())) {
        mDrainAllPools();
    }

    auto& recording = *mBuffers[mRecording];
    recording.begin(mCounter.count());

    if (mGroupMarkers) {
        std::unique_ptr<VulkanGroupMarkers> markers = std::make_unique<VulkanGroupMarkers>();
        while (!mGroupMarkers->empty()) {
            auto [marker, timestamp] = mGroupMarkers->pop_bottom();
            recording.pushMarker(marker.c_str());
            markers->push(marker, timestamp);
        }
        std::swap(mGroupMarkers, markers);
    }

    return recording;
}

void CommandBufferPool::gc() {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("CommandBufferPool::gc");
    ActiveBuffers reclaimed;
    mSubmitted.forEachSetBit([this,&reclaimed] (size_t index) {
        auto& buffer = mBuffers[index];
        VkResult const status = buffer->getStatus();
        if (status == VK_SUCCESS || status < 0) {
            reclaimed.set(index, true);
            mCounter.release(buffer->age());
            buffer->reset();
        }
    });
    mSubmitted &= ~reclaimed;
    mFencePool.gc();
    FVK_SYSTRACE_END();
}

void CommandBufferPool::update() {
    mSubmitted.forEachSetBit([this] (size_t index) {
        auto& buffer = mBuffers[index];
        // Updates the buffer's status, and marks it complete
        // if the fence has signaled.
        buffer->refreshStatus(mDevice);
    });
}

fvkmemory::resource_ptr<VulkanSemaphore> CommandBufferPool::flush() {
    // We're not recording right now.
    if (!isRecording()) {
        return {};
    }
    int8_t const recordingIndex = mRecording;
    mRecording = INVALID;
    auto submitSemaphore = mBuffers[recordingIndex]->submit();
    if (UTILS_LIKELY(submitSemaphore)) {
        mSubmitted.set(recordingIndex, true);
    } else {
        mBuffers[recordingIndex]->reset();
    }
    return submitSemaphore;
}

void CommandBufferPool::wait() {
    uint8_t count = 0;
    VkFence fences[CAPACITY];
    mSubmitted.forEachSetBit([this, &count, &fences] (size_t index) {
        fences[count++] = mBuffers[index]->getVkFence();
    });
    if (count) {
        VkResult const result = vkWaitForFences(mDevice, count, fences, VK_TRUE, UINT64_MAX);
        assert_invariant(result == VK_SUCCESS);
        if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
            static bool sLoggedWaitError = false;
            if (!sLoggedWaitError) {
                sLoggedWaitError = true;
                FVK_LOGE << "vkWaitForFences failed with error=" << static_cast<int32_t>(result);
            }
            VkResult const err = result < 0 ? result : VK_ERROR_UNKNOWN;
            mSubmitted.forEachSetBit([this, err](size_t index) {
                mBuffers[index]->getFenceStatus()->fail(err);
            });
            return;
        }
    }
    update();
}

void CommandBufferPool::waitFor(VkSemaphore previousAction, VkPipelineStageFlags waitStage) {
    if (!isRecording()) {
        return;
    }
    auto& recording = mBuffers[mRecording];
    recording->insertWait(previousAction, waitStage);
}

CString CommandBufferPool::topMarker() const {
    if (!mGroupMarkers || mGroupMarkers->empty()) {
        return "";
    }
    return std::get<0>(mGroupMarkers->top());
}

void CommandBufferPool::pushMarker(char const* marker, VulkanGroupMarkers::Timestamp timestamp) {
    if (!mGroupMarkers) {
        mGroupMarkers = std::make_unique<VulkanGroupMarkers>();
    }
    mGroupMarkers->push(CString{ marker }, timestamp);
    getRecording().pushMarker(marker);
}

std::pair<CString, VulkanGroupMarkers::Timestamp> CommandBufferPool::popMarker() {
    assert_invariant(mGroupMarkers && !mGroupMarkers->empty());
    auto ret = mGroupMarkers->pop();

    // Note that if we're popping a marker while not recording, we would just pop the conceptual
    // stack of marker (i.e. mGroupMarkers) and not carry out the pop on the command buffer.
    if (isRecording()) {
        getRecording().popMarker();
    }
    return ret;
}

void CommandBufferPool::insertEvent(char const* marker) { getRecording().insertEvent(marker); }

void CommandBufferPool::flushPendingTextureUploads() {
    if (isRecording()) {
        mBuffers[mRecording]->flushPendingTextureUploads();
    }
}

VulkanCommands::VulkanCommands(VkDevice device, VkQueue queue, uint32_t queueFamilyIndex,
        VkQueue protectedQueue, uint32_t protectedQueueFamilyIndex, VulkanContext const& context,
        VulkanSemaphoreManager* semaphoreManager)
    : mDevice(device),
      mProtectedQueue(protectedQueue),
      mProtectedQueueFamilyIndex(protectedQueueFamilyIndex),
      mContext(context),
      mSemaphoreManager(semaphoreManager),
      mPool(std::make_unique<CommandBufferPool>(context, device, queue, queueFamilyIndex,
              semaphoreManager, false, mAgeCounter, [this] { drainAllPools(); })) {}

void VulkanCommands::drainAllPools() {
    // Waiting on every submitted fence and reclaiming the buffers releases every submitted age,
    // which leaves at most one recording buffer per pool in the counter's window.
    wait();
    gc();
}

void VulkanCommands::terminate() {
    mPool.reset();
    mProtectedPool.reset();
    mLastSubmit = {};
    mLastFenceStatus = {};
}

VulkanCommandBuffer& VulkanCommands::get() {
    auto& ret = mPool->getRecording();
    return ret;
}

VulkanCommandBuffer& VulkanCommands::getProtected() {
    assert_invariant(mProtectedQueue != VK_NULL_HANDLE);

    if (!mProtectedPool) {
        mProtectedPool = std::make_unique<CommandBufferPool>(mContext, mDevice, mProtectedQueue,
                mProtectedQueueFamilyIndex, mSemaphoreManager, true, mAgeCounter,
                [this] { drainAllPools(); });
    }
    auto& ret = mProtectedPool->getRecording();
    return ret;
}

void VulkanCommands::flushPendingTextureUploads() {
    if (mPool) {
        mPool->flushPendingTextureUploads();
    }
    if (mProtectedPool) {
        mProtectedPool->flushPendingTextureUploads();
    }
}

bool VulkanCommands::flush() {
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return false;
    }

    VkSemaphore injectedDependency = mInjectedDependency;
    bool hasSubmitted = false;

    std::shared_ptr<VulkanCmdFence> flushedFenceStatus;

    // Note that we've ordered it so that the non-protected commands are followed by the protected
    // commands.  This assumes that the protected commands will be that one doing the rendering into
    // the protected memory (i.e. protected render target).
    for (auto pool: {mPool.get(), mProtectedPool.get()}) {
        if (!pool || !pool->isRecording()) {
            continue;
        }
        if (injectedDependency != VK_NULL_HANDLE) {
            pool->waitFor(injectedDependency, mInjectedDependencyWaitStage);
        }
        if (mLastSubmit) {
            // Note that the stage we're waiting on is the fragment shader stage.  This assumes
            // that the subsequent command buffer will only depend on
            //    1) fragment output of the previous command buffer
            //    2) reading/writing of buffers (i.e. UBO) of the previous command buffer
            // Restricting the wait stages will allow for vertex work to proceed (more overlapping
            // vertex/fragment work).
            pool->getRecording().acquire(mLastSubmit);
            pool->waitFor(mLastSubmit->getVkSemaphore(),
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        flushedFenceStatus = pool->getRecording().getFenceStatus();
        auto dependency = pool->flush();
        if (UTILS_LIKELY(dependency)) {
            injectedDependency = VK_NULL_HANDLE;
            mInjectedDependency = VK_NULL_HANDLE;
            mLastSubmit = dependency;
            hasSubmitted = true;
        }
        mLastFenceStatus = flushedFenceStatus;
    }

    return hasSubmitted;
}

void VulkanCommands::wait() {
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::wait");

    mPool->wait();
    if (mProtectedPool) {
        mProtectedPool->wait();
    }
    FVK_SYSTRACE_END();
}

void VulkanCommands::gc() {
    // Like flush() and wait(), this can be reached (e.g. from finish()) after terminate().
    if (!mPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::gc");

    // Pool gc() only reclaims buffers whose cached fence status is VK_SUCCESS, which is otherwise
    // refreshed only in tick(). Refresh it here so that ages of buffers that completed since then
    // are released now, rather than leaving the staging buffer bypass to treat them as busy.
    updateFences();

    mPool->gc();
    if (mProtectedPool) {
        mProtectedPool->gc();
    }
    FVK_SYSTRACE_END();
}

void VulkanCommands::updateFences() {
    mPool->update();
    if (mProtectedPool) {
        mProtectedPool->update();
    }
}

void VulkanCommands::pushGroupMarker(char const* str, VulkanGroupMarkers::Timestamp timestamp) {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }
    mPool->pushMarker(str, timestamp);
    if (mProtectedPool) {
        mProtectedPool->pushMarker(str, timestamp);
    }
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    FVK_LOGD << "----> " << str;
#endif
}

void VulkanCommands::popGroupMarker() {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }

#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    auto ret = mPool->popMarker();
    auto const& marker = ret.first;
    auto const& startTime = ret.second;
    auto const endTime = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> diff = endTime - startTime;
    FVK_LOGD << "<---- " << marker << " elapsed: " << (diff.count() * 1000) << " ms";
#else
    mPool->popMarker();
#endif // FVK_DEBUG_PRINT_GROUP_MARKERS

    if (mProtectedPool) {
        mProtectedPool->popMarker();
    }
}

void VulkanCommands::insertEventMarker(char const* str, uint32_t len) {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }
    mPool->insertEvent(str);
    if (mProtectedPool) {
        mProtectedPool->insertEvent(str);
    }
}

CString VulkanCommands::getTopGroupMarker() const {
    if (mProtectedPool) {
        return mProtectedPool->topMarker();
    }
    return mPool->topMarker();
}

} // namespace filament::backend

#if defined(_MSC_VER)
#pragma warning( pop )
#endif
