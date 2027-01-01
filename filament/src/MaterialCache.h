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
#ifndef TNT_FILAMENT_MATERIALCACHE_H
#define TNT_FILAMENT_MATERIALCACHE_H

#include "MaterialDefinition.h"
#include "ProgramSpecialization.h"

#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Program.h>

#include <utils/FixedCapacityVector.h>
#include <utils/InternPool.h>
#include <utils/Invocable.h>
#include <utils/RefCountedMap.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace filament {

class Material;
class ProgramSlotMap;

class MaterialCache {
    // A newtype around a material parser used as a key for the material cache. The material file's
    // CRC32 is used as the hash function.
    //
    // See mDefinitions.
    struct MaterialKey {
        struct Hash {
            size_t operator()(MaterialKey const& x) const noexcept;
        };
        bool operator==(MaterialKey const& rhs) const noexcept;

        MaterialParser const* UTILS_NONNULL parser;
    };

public:
    using SpecializationConstantInternPool =
            utils::InternPool<backend::Program::SpecializationConstant>;

    // ProgramSpecialization keys hold a Slice into mSpecializationConstantsInternPool.
    // Storing the owning Ref in the cache value keeps that slice valid while the entry
    // resides in the active map or LRU cache, until final eviction.
    struct ProgramCacheEntry {
        bool operator==(ProgramCacheEntry const& rhs) const noexcept {
            return program == rhs.program;
        }

        bool operator!=(ProgramCacheEntry const& rhs) const noexcept {
            return !(*this == rhs);
        }

        backend::Handle<backend::HwProgram> program;
        SpecializationConstantInternPool::Ref constants;
    };

    using ProgramCache = utils::RefCountedMap<ProgramSpecialization, ProgramCacheEntry>;

    MaterialCache(uint32_t materialCapacity, uint32_t programCapacity);
    ~MaterialCache();

    // All reference-counted resources should be freed by the time MaterialCache is destructed, but
    // the LRU cache needs to be explicitly freed in addition.
    void terminate(FEngine& engine);

    SpecializationConstantInternPool& getSpecializationConstantsInternPool() {
        return mSpecializationConstantsInternPool;
    }

    ProgramCache& getProgramCache() {
        return mPrograms;
    }

    // Acquire or create a new entry in the cache for the given material data.
    MaterialDefinition* UTILS_NULLABLE acquireMaterial(FEngine& engine, const void* UTILS_NONNULL data,
            size_t size, bool copyPayload = true) noexcept;

    // Release an entry in the cache, potentially freeing its GPU resources.
    void releaseMaterial(FEngine& engine, MaterialDefinition const& definition) noexcept;

    backend::Handle<backend::HwProgram> acquireProgram(ProgramSpecialization const& key) noexcept;

    backend::Handle<backend::HwProgram> getOrAcquireProgram(FEngine& engine,
            ProgramSpecialization const& key, MaterialDefinition const& definition,
            MaterialParser const& parser, backend::CompilerPriorityQueue priorityQueue,
            bool isGet) noexcept;

    void releaseProgram(FEngine& engine, ProgramSpecialization const& key) noexcept;

    // Never reused, so program cache keys can't alias a freed definition.
    // Main thread only, like material creation.
    uint64_t allocateDefinitionId() noexcept { return ++mNextDefinitionId; }

    // Returns the shared slot map for (domain, isVariantLit), creating it on first use.
    // Ignores isVariantLit outside SURFACE; the returned reference stays valid for the lifetime of
    // this MaterialCache (including after terminate()). Main thread only, like material creation.
    ProgramSlotMap const& getProgramSlotMap(MaterialDomain domain, bool isVariantLit) noexcept;

private:
    enum : size_t {
        SLOT_MAP_SURFACE_LIT,
        SLOT_MAP_SURFACE_UNLIT,
        SLOT_MAP_POST_PROCESS,
        SLOT_MAP_COMPUTE,
        SLOT_MAP_COUNT,
    };

    // TODO: investigate using custom allocators for the below data structures?

    // Declared before mDefinitions so MaterialDefinitions are destroyed before the maps they use.
    std::array<std::unique_ptr<ProgramSlotMap>, SLOT_MAP_COUNT> mProgramSlotMaps;

    // We use unique_ptr here because we need these pointers to be stable.
    //
    // Each MaterialKey points to its value's MaterialParser. We take care to not expose this
    // lifetime concern to the clients of MaterialCache.
    utils::RefCountedMap<MaterialKey, std::unique_ptr<MaterialDefinition>, MaterialKey::Hash>
            mDefinitions;

    utils::InternPool<backend::Program::SpecializationConstant> mSpecializationConstantsInternPool;

    ProgramCache mPrograms;

    uint64_t mNextDefinitionId = 0;
};

} // namespace filament

#endif  // TNT_FILAMENT_MATERIALCACHE_H
