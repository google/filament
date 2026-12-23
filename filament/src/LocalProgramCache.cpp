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

#include "LocalProgramCache.h"

#include "MaterialParser.h"

#include "details/Engine.h"
#include "details/Material.h"

#include <backend/DriverApiForward.h>

#include <utils/Panic.h>

#include <cstdlib>
#include <limits>

namespace filament {

using namespace backend;
using namespace utils;

LocalProgramCache::LocalProgramCache(LocalProgramCache const& other) {
    *this = other;
}

LocalProgramCache& LocalProgramCache::operator=(LocalProgramCache const& other) {
    assert_invariant(mMaterial == nullptr);
    assert_invariant(mCachedPrograms.empty());
    assert_invariant(mSpecializationConstants.empty());

    mMaterial = other.mMaterial;
    mSlotMap = other.mSlotMap;
    mSpecializationConstants = other.mSpecializationConstants.clone();
    if (mMaterial != nullptr) {
        mCachedPrograms = FixedCapacityVector<Handle<HwProgram>>(other.mCachedPrograms.size());
        // The copy releases its programs in terminate(), so it must acquire its own references.
        mMaterial->getDefinition().acquirePrograms(mMaterial->getEngine(),
                mCachedPrograms.as_slice(), mMaterial->getMaterialParser(),
                mSpecializationConstants.get(), mMaterial->isDefaultMaterial());
    }

    return *this;
}

void LocalProgramCache::initializeForMaterial(FEngine& engine, FMaterial const& material,
        utils::FixedCapacityVector<backend::Program::SpecializationConstant>
                specializationConstants) {
    assert_invariant(mMaterial == nullptr);
    assert_invariant(mCachedPrograms.empty());
    assert_invariant(mSpecializationConstants.empty());

    mMaterial = &material;
    mSlotMap = &material.getDefinition().getProgramSlotMap();

    mSpecializationConstants =
            engine.getMaterialCache().getSpecializationConstantsInternPool().acquire(
                    std::move(specializationConstants));

    mCachedPrograms = FixedCapacityVector<Handle<HwProgram>>(mSlotMap->size());

    material.getDefinition().acquirePrograms(engine, mCachedPrograms.as_slice(),
            material.getMaterialParser(), mSpecializationConstants.get(),
            material.isDefaultMaterial());
}

Handle<HwProgram> LocalProgramCache::prepareProgramSlow(DriverApi& driver, Variant const variant,
        DynamicSpecConstKey const specKey, CompilerPriorityQueue const priorityQueue) const noexcept {
    assert_invariant(mMaterial != nullptr);

    FEngine& engine = mMaterial->getEngine();

    Handle<HwProgram> result;
    CacheKey const mappedKey = mSlotMap->map(variant, specKey);
    if (mMaterial->isSharedVariant(variant)) {
        FMaterial const* defaultMaterial = engine.getDefaultMaterial();
        assert_invariant(defaultMaterial);
        LocalProgramCache const& defaultPrograms = defaultMaterial->getPrograms();
        CacheKey const defaultMappedKey = defaultPrograms.mSlotMap->map(variant, specKey);
        result = defaultPrograms.mCachedPrograms[defaultMappedKey];
        if (!result) {
            result = defaultPrograms.prepareProgram(driver, variant, specKey, priorityQueue);
        }
    } else {
        result = mMaterial->getDefinition().prepareProgram(engine, driver,
                mMaterial->getMaterialParser(), getProgramSpecialization(variant, specKey),
                priorityQueue);
    }

    // FIXME: this throws in a noexcept context
    FILAMENT_CHECK_POSTCONDITION(result)
            << "Requested variant " << variant << " with specKey "
            << uint32_t(specKey.key) << " does not exist for material " << mMaterial->getName();

    return mCachedPrograms[mappedKey] = result;
}

ProgramSpecialization LocalProgramCache::getProgramSpecialization(Variant const variant,
        DynamicSpecConstKey const specKey) const noexcept {
    assert_invariant(mMaterial != nullptr);

    return ProgramSpecialization{
        .definitionId = mMaterial->getDefinition().uniqueId,
        .variant = variant,
        .specKey = specKey,
        .specializationConstants = mSpecializationConstants.get(),
    };
}

void LocalProgramCache::terminate(FEngine& engine) {
    assert_invariant(mMaterial != nullptr);

    // We only release programs here; the material definition is released by the material.
    mMaterial->getDefinition().releasePrograms(engine, mCachedPrograms.as_slice(),
            mMaterial->getMaterialParser(), mSpecializationConstants.get(),
            mMaterial->isDefaultMaterial());
}

void LocalProgramCache::clear(FEngine& engine) {
    assert_invariant(mMaterial != nullptr);

    mMaterial->getDefinition().releasePrograms(engine, mCachedPrograms.as_slice(),
            mMaterial->getMaterialParser(), mSpecializationConstants.get(),
            mMaterial->isDefaultMaterial());
}

void LocalProgramCache::filterForGetProgram(DynamicSpecConstKey& specKey) const noexcept {
    if (UTILS_UNLIKELY(mMaterial->getEngine().features.material.enable_fog_as_postprocess)) {
        // if the fog as post-process feature is enabled, we need to proceed "as-if" the material
        // didn't have fog enabled.
        if (mMaterial->getMaterialDomain() == MaterialDomain::SURFACE) {
            BlendingMode const blendingMode = mMaterial->getBlendingMode();
            bool const hasScreenSpaceRefraction =
                    mMaterial->getRefractionMode() == RefractionMode::SCREEN_SPACE;
            bool const isBlendingCommand =
                    !hasScreenSpaceRefraction &&
                    (blendingMode != BlendingMode::OPAQUE && blendingMode != BlendingMode::MASKED);
            if (!isBlendingCommand) {
                specKey.setFog(false);
            }
        }
    }
}

Program::SpecializationConstant LocalProgramCache::getConstantImpl(uint32_t const id) const noexcept {
    return mSpecializationConstants.get()[id];
}

Program::SpecializationConstant LocalProgramCache::getConstantImpl(
        std::string_view const name) const noexcept {
    assert_invariant(mMaterial != nullptr);

    auto const& constants = mMaterial->getDefinition().specializationConstantsNameToIndex;
    auto it = constants.find(name);
    FILAMENT_CHECK_PRECONDITION(it != constants.end()) << "Constant " << name << " does not exist";

    return getConstantImpl(it->second + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS);
}

void LocalProgramCache::setConstants(
        std::initializer_list<std::pair<uint32_t, Program::SpecializationConstant>>
                constants) noexcept {
    assert_invariant(mMaterial != nullptr);

    SpecializationConstants const current = mSpecializationConstants.get();
    for (auto it = constants.begin(); it != constants.end(); ++it) {
        if (current[it->first] != it->second) {
            FixedCapacityVector<Program::SpecializationConstant> updated(current);
            for (; it != constants.end(); ++it) {
                updated[it->first] = it->second;
            }
            setConstantsImpl(std::move(updated));
            return;
        }
    }
}

void LocalProgramCache::setConstants(
        std::initializer_list<std::pair<std::string_view, Program::SpecializationConstant>>
                constants) noexcept {
    assert_invariant(mMaterial != nullptr);

    auto const& nameToIndex = mMaterial->getDefinition().specializationConstantsNameToIndex;
    SpecializationConstants const current = mSpecializationConstants.get();
    for (auto it = constants.begin(); it != constants.end(); ++it) {
        auto const found = nameToIndex.find(it->first);
        if (found == nameToIndex.cend()) {
            continue;
        }
        uint32_t const id = found->second + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS;
        if (current[id] != it->second) {
            FixedCapacityVector<Program::SpecializationConstant> updated(current);
            updated[id] = it->second;
            for (++it; it != constants.end(); ++it) {
                if (auto const next = nameToIndex.find(it->first); next != nameToIndex.cend()) {
                    updated[next->second + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS] = it->second;
                }
            }
            setConstantsImpl(std::move(updated));
            return;
        }
    }
}

void LocalProgramCache::setConstants(
        FixedCapacityVector<Program::SpecializationConstant> constants) noexcept {
    assert_invariant(mMaterial != nullptr);

    setConstantsImpl(std::move(constants));
}

void LocalProgramCache::setConstantsImpl(
        FixedCapacityVector<Program::SpecializationConstant> constants) noexcept {
    FEngine& engine = mMaterial->getEngine();

    auto& internPool = engine.getMaterialCache().getSpecializationConstantsInternPool();
    MaterialParser const& materialParser = mMaterial->getMaterialParser();
    MaterialDefinition const& definition = mMaterial->getDefinition();
    const bool isDefaultMaterial = mMaterial->isDefaultMaterial();

    // Release old resources...
    definition.releasePrograms(engine, mCachedPrograms.as_slice(), materialParser,
            mSpecializationConstants.get(), isDefaultMaterial);

    // Then acquire new ones.
    mSpecializationConstants = internPool.acquire(std::move(constants));
    definition.acquirePrograms(engine, mCachedPrograms.as_slice(), materialParser,
            mSpecializationConstants.get(), isDefaultMaterial);
}

template int32_t LocalProgramCache::getConstant<int32_t>(uint32_t id) const noexcept;
template float LocalProgramCache::getConstant<float>(uint32_t id) const noexcept;
template bool LocalProgramCache::getConstant<bool>(uint32_t id) const noexcept;

template int32_t LocalProgramCache::getConstant<int32_t>(std::string_view name) const noexcept;
template float LocalProgramCache::getConstant<float>(std::string_view name) const noexcept;
template bool LocalProgramCache::getConstant<bool>(std::string_view name) const noexcept;

} // namespace filament
