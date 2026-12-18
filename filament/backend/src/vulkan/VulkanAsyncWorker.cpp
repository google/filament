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
#include "VulkanAsyncWorker.h"
namespace filament::backend {
VulkanAsyncWorker::VulkanAsyncWorker(const VulkanPlatform* platform, const VulkanContext& context,
    ResourceManager* resourceManager, backend::AsynchronousMode asynchronousMode) {
    bool const asyncWorkerAvailable = ASYNC_VER_2 && UTILS_HAS_THREADING &&
        asynchronousMode == AsynchronousMode::THREAD_PREFERRED &&
        platform->getAsyncQueue() != VK_NULL_HANDLE;
    if (asyncWorkerAvailable) {
        // keep track of our own Semaphore manager for the later Sync work
        mSemaphoreManager = std::make_unique<VulkanSemaphoreManager>(platform->getDevice(), resourceManager);
        mAsyncCommands = std::make_unique<VulkanCommands>(
                        platform->getDevice(),
                        platform->getAsyncQueue(),
                        platform->getAsyncQueueFamilyIndex(),
                        platform->getProtectedGraphicsQueue(),
                        platform->getProtectedGraphicsQueueFamilyIndex(),
                        context,
                        mSemaphoreManager.get()
                        );
    }
}
void VulkanAsyncWorker::terminate() noexcept{
    if (mTaskHandler) {
        mTaskHandler->shutdown();
        mTaskHandler.reset();
    }
    if (mAsyncCommands) {
        mAsyncCommands->terminate();
        mAsyncCommands.reset();
    }
}

void VulkanAsyncWorker::terminateSemaphores() noexcept {
    if (mSemaphoreManager) {
        mSemaphoreManager->terminate();
        mSemaphoreManager.reset();
    }
}
void VulkanAsyncWorker::gc() {
    if (mTaskHandler) {
        mTaskHandler->post([this] (bool const executed){
            if (!executed) {
                return;
            }
            mAsyncCommands->gc();
        });
    }
}

void VulkanAsyncWorker::runUntilComplete() {
    if (mTaskHandler) {
        mTaskHandler->drain();
    }
}

void VulkanAsyncWorker::postUpdateJob(utils::Invocable<void(VulkanCommandBuffer&)>&& job, AsyncCallId jobId,
        DriverBase::AsyncCompletion&& completion, JobQueue* queue) {

    startTaskHandler();
    mTaskHandler->post([this, job = std::move(job), jobId, queue,
                completion = std::move(completion)](bool const executed) mutable {
            // Always remove the pre-issued placeholder from JobQueue (even when !executed during
            // shutdown), otherwise ~JobQueue() asserts on the dangling empty entry.
            // If cancel() returns false, the user already called cancelAsyncJob(jobId).
            bool const claimed = queue->cancel(jobId);
            if (!executed || !claimed) {
                return;
            }
            VulkanCommandBuffer& commands = mAsyncCommands->get();
            job(commands);
            mAsyncCommands->flush();
            mAsyncCommands->wait();
            queue->push([completion = std::move(completion)]() mutable {
                completion.schedule(AsyncCallStatus::COMPLETED);
            });
        });
}

void VulkanAsyncWorker::startTaskHandler () {
    // We don't create a task handler (start a thread) unless an Async method is called.
    if (!mTaskHandler) {
        mTaskHandler = std::make_unique<fvkutils::TaskHandler>();
    }
}
}// namespace filament::backend
