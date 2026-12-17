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

#ifndef TNT_FILAMENT_ANDROID_PIPELINECACHEFILE_H
#define TNT_FILAMENT_ANDROID_PIPELINECACHEFILE_H

#include <filament/Engine.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include <stddef.h>
#include <stdint.h>

namespace filament::android {

/**
 * A blob cache that keeps the Vulkan backend's VkPipelineCache in one file, for
 * Engine.Builder.pipelineCacheFile() (see backend.vulkan.enable_pipeline_cache_persistence).
 *
 * The file is read when the backend first asks for the cache (on the driver thread, when the
 * Engine is created) and written whenever the backend saves it (on its compiler thread, or on the
 * driver thread when the Engine is destroyed). Its directory is created on the first write, so
 * nothing touches the disk on the thread that builds the Engine.
 *
 * A write goes to a temporary file next to the cache file, which is then renamed over it, so a
 * process killed mid-write never leaves a torn file. The file starts with a small header (magic,
 * version, size and hash of the data); a file whose header does not match is refused. A cache
 * past MAX_SIZE is not written, and the file is removed instead, so the next run starts empty.
 *
 * Only the pipeline cache key is stored; any other key is ignored.
 */
class PipelineCacheFile {
public:
    // Largest cache written to the file.
    static constexpr size_t MAX_SIZE = 8u * 1024u * 1024u;

    // The process-wide counts returned by getStats(), in this order.
    enum Stat : size_t {
        LOADED_BYTES,   // bytes the driver's cache was created from on the last load
        FILES_WRITTEN,  // files written
        FILES_REFUSED,  // files read and refused (by this store or by the backend)
        TOO_LARGE,      // caches not written because they were past MAX_SIZE
        WRITE_FAILED,   // writes that failed (directory not created, disk full, ...)
        STAT_COUNT
    };

    explicit PipelineCacheFile(std::string path);
    ~PipelineCacheFile() noexcept;

    PipelineCacheFile(PipelineCacheFile const&) = delete;
    PipelineCacheFile& operator=(PipelineCacheFile const&) = delete;

    // Platform::RetrieveBlobFunc
    size_t retrieve(void const* key, size_t keySize, void* value, size_t valueSize);

    // Platform::InsertBlobFunc
    void insert(void const* key, size_t keySize, void const* value, size_t valueSize);

    // Platform::DebugUpdateStatFunc: follows the backend's pipeline cache statistics.
    void updateStat(char const* key, uint64_t value) noexcept;

    // Whether the backend this file belongs to reported pipelines the file does not hold yet.
    bool isUnsaved() const noexcept { return mUnsaved.load(std::memory_order_relaxed); }

    // Process-wide statistics, see Stat.
    static void getStats(int64_t out[STAT_COUNT]) noexcept;

    // Whether any live PipelineCacheFile of the process isUnsaved().
    static bool isAnyUnsaved() noexcept;

    // Must match the backend's keys (VulkanPipelineCache.cpp).
    static constexpr char PIPELINE_CACHE_KEY[] = "filament.vulkan.VkPipelineCache";
    static constexpr char LOADED_STAT[] = "filament.vulkan.pipeline_cache_loaded";
    static constexpr char UNSAVED_STAT[] = "filament.vulkan.pipeline_cache_unsaved";

private:
    bool load(std::vector<uint8_t>& data);
    bool write(void const* value, size_t valueSize, char const** what, int* error);

    std::string const mPath;
    std::mutex mLock;                   // guards mData, mLoaded and the file itself
    std::vector<uint8_t> mData;         // what load() read, until the backend copied it
    bool mLoaded = false;
    std::atomic<bool> mUnsaved = false;
};

/**
 * Builds an Engine whose Vulkan platform keeps its pipeline cache in the file at `path`, and
 * enables backend.vulkan.enable_pipeline_cache_persistence for it. The platform belongs to the
 * Engine: call releasePipelineCacheFile() once the Engine is destroyed. Without Vulkan support,
 * just builds the Engine.
 */
Engine* buildEngineWithPipelineCacheFile(Engine::Builder& builder, char const* path);

/**
 * Destroys the platform buildEngineWithPipelineCacheFile() made for `engine`, if any. Call it
 * after Engine::destroy(), which saves the cache a last time.
 */
void releasePipelineCacheFile(Engine const* engine) noexcept;

} // namespace filament::android

#endif // TNT_FILAMENT_ANDROID_PIPELINECACHEFILE_H
