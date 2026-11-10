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
#ifndef TNT_FILAMENT_DYNAMICSPECCONSTKEY_H
#define TNT_FILAMENT_DYNAMICSPECCONSTKEY_H

#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <array>

namespace filament {
static constexpr size_t DYNAMIC_SPEC_CONST_KEY_BITS =
        CONFIG_NEXT_DYNAMIC_SPEC_CONSTANT - CONFIG_MAX_RESERVED_SPEC_CONSTANTS;
static constexpr size_t DYNAMIC_SPEC_CONST_KEY_COUNT = 1 << DYNAMIC_SPEC_CONST_KEY_BITS;

struct DynamicSpecConstKey {
    using type_t = uint16_t;

    DynamicSpecConstKey() noexcept = default;
    DynamicSpecConstKey(DynamicSpecConstKey const& rhs) noexcept = default;
    DynamicSpecConstKey& operator=(DynamicSpecConstKey const& rhs) noexcept = default;
    constexpr explicit DynamicSpecConstKey(type_t key) noexcept : key(key) { }

    type_t key = 0u;

    static constexpr type_t DYNAMIC_LIGHTING = 0x1;
    static constexpr type_t EXTRA_DIRECTIONAL_LIGHTS = 0x2;
    static constexpr type_t DIRECTIONAL_LIGHTING = 0x4;
    static constexpr type_t FOG = 0x8;
    static constexpr type_t SHADOW_RECEIVER = 0x10;

    constexpr bool operator==(DynamicSpecConstKey rhs) const noexcept {
        return key == rhs.key;
    }

    constexpr bool operator!=(DynamicSpecConstKey rhs) const noexcept {
        return key != rhs.key;
    }

    constexpr DynamicSpecConstKey operator & (type_t rhs) const noexcept {
        return DynamicSpecConstKey(key & rhs);
    }

    constexpr DynamicSpecConstKey operator | (type_t rhs) const noexcept {
        return DynamicSpecConstKey(key | rhs);
    }

    constexpr DynamicSpecConstKey operator ~ () const noexcept {
        return DynamicSpecConstKey(~key);
    }

    constexpr bool hasDynamicLighting() const noexcept {
        return key & DYNAMIC_LIGHTING;
    }

    constexpr void setDynamicLighting(bool v) noexcept {
        key = (key & ~DYNAMIC_LIGHTING) | (v ? DYNAMIC_LIGHTING : type_t(0));
    }

    constexpr bool hasExtraDirectionalLights() const noexcept {
        return key & EXTRA_DIRECTIONAL_LIGHTS;
    }

    constexpr void setExtraDirectionalLights(bool v) noexcept {
        key = (key & ~EXTRA_DIRECTIONAL_LIGHTS) | (v ? EXTRA_DIRECTIONAL_LIGHTS : type_t(0));
    }

    constexpr bool hasDirectionalLighting() const noexcept {
        return key & DIRECTIONAL_LIGHTING;
    }

    constexpr void setDirectionalLighting(bool v) noexcept {
        key = (key & ~DIRECTIONAL_LIGHTING) | (v ? DIRECTIONAL_LIGHTING : type_t(0));
    }

    constexpr bool hasFog() const noexcept {
        return key & FOG;
    }

    constexpr void setFog(bool v) noexcept {
        key = (key & ~FOG) | (v ? FOG : type_t(0));
    }

    constexpr bool hasShadowReceiver() const noexcept {
        return key & SHADOW_RECEIVER;
    }

    constexpr void setShadowReceiver(bool v) noexcept {
        key = (key & ~SHADOW_RECEIVER) | (v ? SHADOW_RECEIVER : type_t(0));
    }

    static constexpr DynamicSpecConstKey filterUserVariant(
            DynamicSpecConstKey key, UserVariantFilterMask filterMask) noexcept {
        if (filterMask & uint32_t(UserVariantFilterBit::DYNAMIC_LIGHTING)) {
            key.setDynamicLighting(false);
        }
        if (filterMask & uint32_t(UserVariantFilterBit::DIRECTIONAL_LIGHTING)) {
            key.setDirectionalLighting(false);
            key.setExtraDirectionalLights(false);
        }
        if (filterMask & uint32_t(UserVariantFilterBit::FOG)) {
            key.setFog(false);
        }
        if (filterMask & uint32_t(UserVariantFilterBit::SHADOW_RECEIVER)) {
            key.setShadowReceiver(false);
        }
        return key;
    }

    static constexpr bool canSupportDynamicLighting(Variant const variant,
        MaterialDomain const materialDomain, bool const isLit) noexcept {
        return materialDomain == MaterialDomain::SURFACE && isLit &&
               !Variant::isValidDepthVariant(variant) && !Variant::isSSRVariant(variant);
    }

    static constexpr bool canSupportDirectionalLighting(Variant const variant,
        MaterialDomain const materialDomain, bool const isLit) noexcept {
        // the directional-lighting bit is only meaningful on standard variants
        return materialDomain == MaterialDomain::SURFACE && isLit &&
               !Variant::isValidDepthVariant(variant) && !Variant::isSSRVariant(variant);
    }

    static constexpr bool canSupportExtraDirectionalLights(Variant const variant,
        MaterialDomain const materialDomain, bool const isLit) noexcept {
        return canSupportDirectionalLighting(variant, materialDomain, isLit);
    }

    static constexpr bool canSupportFog(Variant const variant,
        MaterialDomain const materialDomain, bool const /*isLit*/) noexcept {
        // Fog applies to lit and unlit surface materials alike, but never to depth or SSR
        // variants. Whether the material was compiled with fog support at all (variantFilter:
        // [fog]) is handled by MaterialDefinition::resolveProgram() and isValidProgram().
        return materialDomain == MaterialDomain::SURFACE &&
               !Variant::isValidDepthVariant(variant) && !Variant::isSSRVariant(variant);
    }

    static constexpr bool canSupportShadowReceiver(Variant const variant,
        MaterialDomain const materialDomain, bool const isLit) noexcept {
        // isLit includes lit materials and unlit materials with a shadow multiplier
        return materialDomain == MaterialDomain::SURFACE && isLit &&
               !Variant::isValidDepthVariant(variant) && !Variant::isSSRVariant(variant);
    }

    static constexpr bool isValidProgramSpecKey(Variant const variant,
            DynamicSpecConstKey const specKey, MaterialDomain const materialDomain,
            bool const isLit) noexcept {
        return (!specKey.hasDynamicLighting() ||
                       canSupportDynamicLighting(variant, materialDomain, isLit)) &&
               (!specKey.hasExtraDirectionalLights() ||
                       (specKey.hasDirectionalLighting() &&
                               canSupportExtraDirectionalLights(
                                       variant, materialDomain, isLit))) &&
               (!specKey.hasDirectionalLighting() ||
                       canSupportDirectionalLighting(variant, materialDomain, isLit)) &&
               (!specKey.hasFog() ||
                       canSupportFog(variant, materialDomain, isLit)) &&
               (!specKey.hasShadowReceiver() ||
                       canSupportShadowReceiver(variant, materialDomain, isLit));
    }

    // Clears the specKey bits that are meaningless for this kind of program, based only on the
    // variant, material domain and lighting model (e.g. no fog on depth/SSR variants).
    // This doesn't know about a specific material: when one is available, use
    // MaterialDefinition::resolveProgram() instead, which also applies the material's
    // compile-time restrictions. The result always satisfies isValidProgramSpecKey().
    // NOTE: this must only ever clear bits, never set them: isValidProgramSpecKey() relies on
    // filtering being a no-op exactly for valid keys.
    static constexpr DynamicSpecConstKey filterProgramSpecKey(Variant const variant,
            DynamicSpecConstKey specKey, MaterialDomain const materialDomain, bool const isLit) noexcept {
        if (!canSupportDynamicLighting(variant, materialDomain, isLit)) {
            specKey.setDynamicLighting(false);
        }
        if (!canSupportDirectionalLighting(variant, materialDomain, isLit)) {
            specKey.setDirectionalLighting(false);
        }
        if (!specKey.hasDirectionalLighting() ||
                !canSupportExtraDirectionalLights(variant, materialDomain, isLit)) {
            specKey.setExtraDirectionalLights(false);
        }
        if (!canSupportFog(variant, materialDomain, isLit)) {
            specKey.setFog(false);
        }
        if (!canSupportShadowReceiver(variant, materialDomain, isLit)) {
            specKey.setShadowReceiver(false);
        }
        return specKey;
    }

    static constexpr bool isValidProgramSpecKey(Variant const variant,
            DynamicSpecConstKey const specKey, MaterialDomain const materialDomain,
            bool const isLit) noexcept {
        // check if it has no bit that is meaningless for this variant, material domain and lighting
        // model.
        return filterProgramSpecKey(variant, specKey, materialDomain, isLit) == specKey;
    }

    struct ValidKeys;

    [[nodiscard]] static constexpr ValidKeys getValidKeys(Variant const variant,
            MaterialDomain const materialDomain, bool const isLit) noexcept;
};

struct DynamicSpecConstKey::ValidKeys {
    std::array<DynamicSpecConstKey, DYNAMIC_SPEC_CONST_KEY_COUNT> keys{};
    uint8_t size = 0;

    constexpr DynamicSpecConstKey const* begin() const noexcept { return keys.data(); }
    constexpr DynamicSpecConstKey const* end() const noexcept { return keys.data() + size; }
};

inline constexpr DynamicSpecConstKey::ValidKeys DynamicSpecConstKey::getValidKeys(
        Variant const variant, MaterialDomain const materialDomain, bool const isLit) noexcept {
    ValidKeys result{};
    for (size_t i = 0; i < DYNAMIC_SPEC_CONST_KEY_COUNT; ++i) {
        DynamicSpecConstKey const specKey{ static_cast<type_t>(i) };
        if (isValidProgramSpecKey(variant, specKey, materialDomain, isLit)) {
            result.keys[result.size++] = specKey;
        }
    }
    return result;
}

} // namespace filament

#endif // TNT_FILAMENT_DYNAMICSPECCONSTKEY_H
