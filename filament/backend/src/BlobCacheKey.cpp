/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "BlobCacheKey.h"

#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif

#include <utils/algorithm.h>
#include <utils/Hash.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <variant>

namespace filament::backend {

namespace {

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
// Domain-separation seed distinguishing UIR / mixed-stage IDs from legacy computeProgramId().
constexpr uint64_t UIR_PROGRAM_ID_SEED = 0x554952424C4F4231ull; // "UIRBLOB1"

uint64_t fnv1a64(uint8_t const* data, size_t const size) noexcept {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        hash ^= uint64_t(data[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t splitMix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31u);
}

uint64_t mix64(uint64_t const h, uint64_t const v) noexcept {
    return splitMix64(h ^ splitMix64(v));
}
#endif

uint32_t encodeSpecConstantValue(Program::SpecializationConstant const& sc) noexcept {
    uint32_t encoded = 0;
    // Encode explicitly so the layout doesn't depend on endianness, and require every
    // non-bool alternative to be exactly 32 bits so new types must pick an encoding.
    std::visit([&encoded](auto v) {
        using T = decltype(v);
        if constexpr (std::is_same_v<T, bool>) {
            encoded = v ? 1u : 0u;
        } else {
            static_assert(sizeof(T) == sizeof(encoded),
                    "new SpecializationConstant types need an explicit encoding");
            std::memcpy(&encoded, &v, sizeof(v));
        }
    }, sc);
    return encoded;
}

} // namespace

uint64_t BlobCacheKey::computeProgramId(Program const& program) noexcept {
    // Each stage is hashed separately and combined in order, so stage boundaries matter.
    std::hash<std::string_view> const hasher;
    size_t h = 0;
    auto const& sources = program.getShadersSource();
    for (size_t i = 0; i < Program::SHADER_TYPE_COUNT; i++) {
        auto const& source = sources[i];
        h = utils::hash::combine(h,
                hasher({ reinterpret_cast<char const*>(source.data()), source.size() }));
    }
    return h;
}

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
uint64_t BlobCacheKey::computeProgramId(Program const& program,
        uint64_t const targetFlags) noexcept {
    if (!program.hasShaderIr()) {
        return computeProgramId(program);
    }

    uint64_t h = mix64(UIR_PROGRAM_ID_SEED, targetFlags);
    auto const& irSources = program.getShadersIr();
    auto const& sources = program.getShadersSource();
    for (size_t i = 0; i < Program::SHADER_TYPE_COUNT; i++) {
        if (irSources[i]) {
            h = mix64(h, (uint64_t(i) << 8u) | 1ull);
            h = mix64(h, irSources[i].contentHash64);
        } else if (!sources[i].empty()) {
            h = mix64(h, (uint64_t(i) << 8u) | 2ull);
            h = mix64(h, uint64_t(sources[i].size()));
            h = mix64(h, fnv1a64(sources[i].data(), sources[i].size()));
        } else {
            h = mix64(h, (uint64_t(i) << 8u) | 0ull);
        }
    }
    return h;
}
#endif

struct BlobCacheKey::Key {
    // The key is hashed/compared as raw bytes by the platform blob cache, so its
    // object representation must be fully deterministic (no padding, no unused bytes).
    // This is why we can't store Program::SpecializationConstant (a std::variant) directly.
    struct Entry {
        uint32_t type;      // index of the active variant alternative (or (specId << 2) | idx)
        uint32_t value;     // bool as 0/1, other alternatives as their raw 32 bits
    };
    uint64_t id;
    Entry constants[];
};

BlobCacheKey::Key* BlobCacheKey::allocateKey(uint64_t const id, size_t const entryCount) {
    static_assert(std::has_unique_object_representations_v<Key::Entry>,
            "BlobCacheKey bytes are hashed/compared directly; no padding allowed");
    static_assert(sizeof(Key) == sizeof(uint64_t),
            "BlobCacheKey::Key must not have padding");

    mSize = sizeof(Key) + sizeof(Key::Entry) * entryCount;

    auto* const pKey = static_cast<Key*>(std::malloc(mSize));
    std::memset(pKey, 0, mSize);
    mData.reset(pKey, std::free);
    pKey->id = id;
    return pKey;
}

BlobCacheKey::BlobCacheKey() noexcept = default;

BlobCacheKey::BlobCacheKey(uint64_t id,
        BlobCacheKey::SpecializationConstants const& specConstants) {
    Key* const pKey = allocateKey(id, specConstants.size());
    for (size_t i = 0; i < specConstants.size(); i++) {
        auto const& sc = specConstants[i];
        Key::Entry& entry = pKey->constants[i];
        entry.type = uint32_t(sc.index());
        entry.value = encodeSpecConstantValue(sc);
    }
}

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
BlobCacheKey BlobCacheKey::create(Program const& program, uint64_t const targetFlags) {
    uint64_t const id = computeProgramId(program, targetFlags);
    auto const& specConstants = program.getSpecializationConstants();
    if (!program.hasShaderIr()) {
        return { id, specConstants };
    }

    auto const& irSources = program.getShadersIr();
    auto const& sources = program.getShadersSource();
    uint64_t usedMask[4] = {};

    for (size_t stage = 0; stage < Program::SHADER_TYPE_COUNT; stage++) {
        if (!sources[stage].empty()) {
            // Mixed-stage program (e.g. MOT FS borrow from legacy default material):
            // cannot assume the legacy ShaderBlob only reads UIR-listed spec constants.
            return { id, specConstants };
        }
        auto const& ir = irSources[stage];
        if (!ir) {
            continue;
        }
        if (!ir.package->valid() || ir.entryIndex >= ir.package->entryCount()) {
            return { id, specConstants };
        }
        filair::EntryRecord const& entry = ir.package->entry(ir.entryIndex);
        for (uint32_t k = 0; k < entry.specConstCount; k++) {
            uint16_t const constId = ir.package->entrySpecConstId(entry, k);
            if (constId == filair::kInvalidConstId) {
                return { id, specConstants };
            }
            uint16_t const specId = ir.package->constant(constId).specIdOrOp;
            if (specId >= filair::kIntrinsicSpecIdFirst &&
                    specId <= filair::kIntrinsicSpecIdLast) {
                continue;
            }
            if (specId >= 256u) {
                return { id, specConstants };
            }
            usedMask[specId >> 6u] |= (1ull << (specId & 63u));
        }
    }

    static_assert(std::variant_size_v<Program::SpecializationConstant> <= 4,
            "Key::Entry::type packs (specId << 2) | variantIndex");

    size_t const specCount = specConstants.size();
    size_t keptCount = 0;
    for (size_t w = 0; w < 4; w++) {
        size_t const base = w * 64u;
        if (base >= specCount) {
            usedMask[w] = 0u;
        } else if (specCount - base < 64u) {
            usedMask[w] &= (1ull << (specCount - base)) - 1ull;
        }
        keptCount += size_t(utils::popcount(usedMask[w]));
    }

    BlobCacheKey key;
    Key* const pKey = key.allocateKey(id, keptCount);
    size_t outIdx = 0;
    for (size_t w = 0; w < 4; w++) {
        uint64_t word = usedMask[w];
        while (word != 0u) {
            size_t const bit = size_t(utils::ctz(word));
            size_t const i = w * 64u + bit;
            auto const& sc = specConstants[i];
            Key::Entry& entry = pKey->constants[outIdx++];
            entry.type = (uint32_t(i) << 2u) | uint32_t(sc.index());
            entry.value = encodeSpecConstantValue(sc);
            word &= word - 1ull;
        }
    }
    return key;
}
#endif

BlobCacheKey::BlobCacheKey(BlobCacheKey&& rhs) noexcept
        : mData(std::move(rhs.mData)), mSize(rhs.mSize) {
    rhs.mSize = 0;
}

BlobCacheKey& BlobCacheKey::operator=(BlobCacheKey&& rhs) noexcept {
    if (this != &rhs) {
        using std::swap;
        swap(mData, rhs.mData);
        swap(mSize, rhs.mSize);
    }
    return *this;
}

} // namespace filament::backend
