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

#include "PipelineCacheFile.h"

#include <filament/Engine.h>

#if FILAMENT_SUPPORTS_VULKAN
#include <backend/platforms/VulkanPlatformAndroid.h>
#endif

#include <utils/CString.h>

#include <android/log.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <stdarg.h>

namespace filament::android {

namespace {

// Header in front of the cache data in the file.
struct FileHeader {
    char magic[4];
    uint32_t version;
    uint64_t size;  // bytes of data after the header
    uint64_t hash;  // FNV-1a of the data
};
static_assert(sizeof(FileHeader) == 24);

constexpr char FILE_MAGIC[4] = { 'F', 'V', 'P', 'C' };
constexpr uint32_t FILE_VERSION = 1;

std::atomic<int64_t> sStats[PipelineCacheFile::STAT_COUNT] = {};
std::atomic<int32_t> sUnsavedCount = 0;
std::atomic<uint32_t> sTempFileCounter = 0;

void bump(PipelineCacheFile::Stat stat) noexcept {
    sStats[stat].fetch_add(1, std::memory_order_relaxed);
}

void logWarning(char const* format, ...) {
    va_list args;
    va_start(args, format);
    __android_log_vprint(ANDROID_LOG_WARN, "Filament", format, args);
    va_end(args);
}

uint64_t fnv1a(uint8_t const* data, size_t size) noexcept {
    uint64_t hash = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ data[i]) * 0x100000001b3ull;
    }
    return hash;
}

bool isPipelineCacheKey(void const* key, size_t keySize) noexcept {
    return keySize == sizeof(PipelineCacheFile::PIPELINE_CACHE_KEY) &&
           memcmp(key, PipelineCacheFile::PIPELINE_CACHE_KEY, keySize) == 0;
}

bool readAll(int fd, void* buffer, size_t size) noexcept {
    auto* p = static_cast<uint8_t*>(buffer);
    while (size > 0) {
        ssize_t const n = read(fd, p, size);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= size_t(n);
    }
    return true;
}

bool writeAll(int fd, void const* buffer, size_t size) noexcept {
    auto const* p = static_cast<uint8_t const*>(buffer);
    while (size > 0) {
        ssize_t const n = ::write(fd, p, size);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            if (n == 0) {
                errno = EIO;
            }
            return false;
        }
        p += n;
        size -= size_t(n);
    }
    return true;
}

// Creates the directories leading to the file at path (like mkdir -p on its parent).
bool makeParentDirectories(std::string const& path) noexcept {
    size_t const last = path.rfind('/');
    if (last == std::string::npos || last == 0) {
        return true;
    }
    std::string dir = path.substr(0, last);
    struct stat st{};
    if (stat(dir.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    for (size_t i = 1; i <= dir.size(); i++) {
        if (i == dir.size() || dir[i] == '/') {
            char const c = dir[i];
            dir[i] = '\0';
            if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
                return false;
            }
            dir[i] = c;
        }
    }
    return true;
}

} // anonymous namespace

PipelineCacheFile::PipelineCacheFile(std::string path) : mPath(std::move(path)) {
}

PipelineCacheFile::~PipelineCacheFile() noexcept {
    if (mUnsaved.exchange(false, std::memory_order_relaxed)) {
        sUnsavedCount.fetch_sub(1, std::memory_order_relaxed);
    }
}

bool PipelineCacheFile::load(std::vector<uint8_t>& data) {
    int const fd = open(mPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT) {
            logWarning("pipeline cache file %s: %s (%s)", mPath.c_str(), "not read",
                    strerror(errno));
        }
        return false;
    }
    char const* refusal = nullptr;
    FileHeader header{};
    struct stat st{};
    if (fstat(fd, &st) != 0 || !readAll(fd, &header, sizeof(header))) {
        refusal = "no header";
    } else if (memcmp(header.magic, FILE_MAGIC, sizeof(FILE_MAGIC)) != 0 ||
               header.version != FILE_VERSION) {
        refusal = "not a pipeline cache file of this version";
    } else if (header.size == 0 || header.size > MAX_SIZE ||
               uint64_t(st.st_size) != sizeof(header) + header.size) {
        refusal = "wrong size";
    } else {
        data.resize(header.size);
        if (!readAll(fd, data.data(), data.size())) {
            refusal = "truncated";
        } else if (fnv1a(data.data(), data.size()) != header.hash) {
            refusal = "corrupt";
        }
    }
    close(fd);
    if (refusal) {
        data.clear();
        bump(FILES_REFUSED);
        logWarning("pipeline cache file refused: %s (%s)", mPath.c_str(), refusal);
        return false;
    }
    return true;
}

size_t PipelineCacheFile::retrieve(void const* key, size_t keySize, void* value,
        size_t valueSize) {
    if (!isPipelineCacheKey(key, keySize)) {
        return 0;
    }
    std::lock_guard const lock(mLock);
    if (!mLoaded) {
        // The backend first asks for the size, then for the data: read the file once.
        mLoaded = true;
        sStats[LOADED_BYTES].store(0, std::memory_order_relaxed);
        load(mData);
    }
    size_t const size = mData.size();
    if (size > 0 && valueSize >= size) {
        memcpy(value, mData.data(), size);
        // The backend keeps its own copy from here on.
        std::vector<uint8_t>().swap(mData);
    }
    return size;
}

bool PipelineCacheFile::write(void const* value, size_t valueSize, char const** what,
        int* error) {
    auto fail = [&](char const* step) {
        *what = step;
        *error = errno;
        return false;
    };
    if (!makeParentDirectories(mPath)) {
        return fail("directory not created");
    }
    std::string const temp = mPath + ".tmp." + std::to_string(getpid()) + "." +
            std::to_string(sTempFileCounter.fetch_add(1, std::memory_order_relaxed));
    int const fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fail("not created");
    }
    FileHeader header{};
    memcpy(header.magic, FILE_MAGIC, sizeof(FILE_MAGIC));
    header.version = FILE_VERSION;
    header.size = valueSize;
    header.hash = fnv1a(static_cast<uint8_t const*>(value), valueSize);
    bool ok = true;
    if (!writeAll(fd, &header, sizeof(header)) || !writeAll(fd, value, valueSize)) {
        ok = fail("not written");
    } else if (fsync(fd) != 0) {
        ok = fail("not synced");
    }
    if (close(fd) != 0 && ok) {
        ok = fail("not closed");
    }
    if (ok && rename(temp.c_str(), mPath.c_str()) != 0) {
        ok = fail("not renamed");
    }
    if (!ok) {
        unlink(temp.c_str());
    }
    return ok;
}

void PipelineCacheFile::insert(void const* key, size_t keySize, void const* value,
        size_t valueSize) {
    if (!isPipelineCacheKey(key, keySize)) {
        return;
    }
    std::lock_guard const lock(mLock);
    if (valueSize > MAX_SIZE) {
        // Keeping an older, smaller cache would mean loading pipelines that keep getting
        // compiled again; start the next run empty instead.
        bump(TOO_LARGE);
        if (unlink(mPath.c_str()) != 0 && errno != ENOENT) {
            logWarning("pipeline cache file %s: %s (%s)", mPath.c_str(),
                    "past 8 MB and not removed", strerror(errno));
        }
        return;
    }
    char const* what = nullptr;
    int error = 0;
    if (write(value, valueSize, &what, &error)) {
        bump(FILES_WRITTEN);
    } else {
        bump(WRITE_FAILED);
        logWarning("pipeline cache file %s: %s (%s)", mPath.c_str(), what, strerror(error));
    }
}

void PipelineCacheFile::updateStat(char const* key, uint64_t value) noexcept {
    if (strcmp(key, UNSAVED_STAT) == 0) {
        bool const unsaved = value != 0;
        if (mUnsaved.exchange(unsaved, std::memory_order_relaxed) != unsaved) {
            sUnsavedCount.fetch_add(unsaved ? 1 : -1, std::memory_order_relaxed);
        }
    } else if (strcmp(key, LOADED_STAT) == 0) {
        // The backend checks the data against the device and driver before using it.
        sStats[LOADED_BYTES].store(int64_t(value), std::memory_order_relaxed);
        if (value == 0) {
            bump(FILES_REFUSED);
            logWarning("pipeline cache file refused: %s (%s)", mPath.c_str(),
                    "not for this device or driver");
        }
    }
}

size_t getPipelineCacheFileStats(int64_t* stats, size_t count) noexcept {
    count = std::min(count, size_t(PipelineCacheFile::STAT_COUNT));
    for (size_t i = 0; i < count; i++) {
        stats[i] = sStats[i].load(std::memory_order_relaxed);
    }
    return count;
}

bool isPipelineCacheUnsaved() noexcept {
    return sUnsavedCount.load(std::memory_order_relaxed) > 0;
}

#if FILAMENT_SUPPORTS_VULKAN

namespace {

constexpr char PERSISTENCE_FEATURE[] = "backend.vulkan.enable_pipeline_cache_persistence";

// The default Android Vulkan platform, with its blob cache in a PipelineCacheFile.
class PipelineCacheFilePlatform final : public backend::VulkanPlatformAndroid {
public:
    explicit PipelineCacheFilePlatform(std::string path) : mFile(std::move(path)) {
        setBlobFunc(
                [this](void const* key, size_t keySize, void const* value, size_t valueSize) {
                    mFile.insert(key, keySize, value, valueSize);
                },
                [this](void const* key, size_t keySize, void* value, size_t valueSize) {
                    return mFile.retrieve(key, keySize, value, valueSize);
                });
        setDebugUpdateStatFunc([this](char const* key, uint64_t intValue, utils::CString) {
            mFile.updateStat(key, intValue);
        });
    }

private:
    PipelineCacheFile mFile;
};

std::mutex sPlatformsLock;
std::unordered_map<Engine const*, PipelineCacheFilePlatform*> sPlatforms;

} // anonymous namespace

// Builds an Engine whose platform keeps its pipeline cache in the file at path. The platform
// lives until releasePipelineCacheFile(), called after Engine::destroy().
Engine* buildEngineWithPipelineCacheFile(Engine::Builder& builder, char const* path) {
    auto platform = std::make_unique<PipelineCacheFilePlatform>(path);
    builder.platform(platform.get());
    builder.feature(PERSISTENCE_FEATURE, true);
    Engine* engine = nullptr;
#ifdef __EXCEPTIONS
    try {
        engine = builder.build();
    } catch (...) {
        // The driver thread may still use the platform: leave it alive.
        builder.platform(nullptr);
        (void) platform.release();
        throw;
    }
#else
    engine = builder.build();
#endif
    // A Builder built again must not hand this platform to another Engine.
    builder.platform(nullptr);
    if (engine) {
        std::lock_guard const lock(sPlatformsLock);
        sPlatforms[engine] = platform.release();
    }
    return engine;
}

void releasePipelineCacheFile(Engine const* engine) noexcept {
    PipelineCacheFilePlatform* platform = nullptr;
    {
        std::lock_guard const lock(sPlatformsLock);
        auto const it = sPlatforms.find(engine);
        if (it == sPlatforms.end()) {
            return;
        }
        platform = it->second;
        sPlatforms.erase(it);
    }
    delete platform;
}

#else

Engine* buildEngineWithPipelineCacheFile(Engine::Builder& builder, char const*) {
    return builder.build();
}

void releasePipelineCacheFile(Engine const*) noexcept {
}

#endif

} // namespace filament::android
