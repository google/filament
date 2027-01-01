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

#include "Allocators.h"
#include "Culler.h"
#include "Froxelizer.h"
#include "MaterialParser.h"
#include "RenderPrimitive.h"
#include "ShadowMapManager.h"
#include "TextureCache.h"
#include "UniformBuffer.h"

#include "components/RenderableManager.h"
#include "components/TransformManager.h"

#include "details/Camera.h"
#include "details/Engine.h"
#include "details/InstanceBuffer.h"
#include "details/Material.h"
#include "details/MaterialInstance.h"
#include "details/Renderer.h"
#include "details/Scene.h"
#include "details/SkinningBuffer.h"
#include "details/View.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/UibStructs.h>

#include <filament/Box.h>
#include <filament/BufferObject.h>
#include <filament/Camera.h>
#include <filament/Color.h>
#include <filament/ColorGrading.h>
#include <filament/ColorSpace.h>
#include <filament/DebugRegistry.h>
#include <filament/Engine.h>
#include <filament/FrameHistoryStream.h>
#include <filament/Frustum.h>
#include <filament/IndexBuffer.h>
#include <filament/InstanceBuffer.h>
#include <filament/RenderTarget.h>
#include <filament/SkinningBuffer.h>
#include <filament/SwapChain.h>
#include <filament/Texture.h>
#include <filament/ToneMapper.h>
#include <filament/VertexBuffer.h>
#include <filament/Viewport.h>

#include <private/backend/BackendUtils.h>

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>

#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/memalign.h>
#include <utils/NameComponentManager.h>
#include <utils/PagedArenaBitset.h>
#include <utils/Slice.h>

#include <math/half.h>
#include <math/mat3.h>
#include <math/mat4.h>
#include <math/quat.h>
#include <math/scalar.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <random>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

#include <stdint.h>
#include <string.h>

using namespace filament;
using namespace filament::math;
using namespace filament::color;
using namespace utils;

static bool isGray(float3 const v) {
    return v.r == v.g && v.g == v.b;
}

static bool almostEqualUlps(float a, float b, int const maxUlps) {
    if (a == b) return true;
    int const intDiff = abs(*reinterpret_cast<int32_t*>(&a) - *reinterpret_cast<int32_t*>(&b));
    return intDiff <= maxUlps;
}

static bool vec3eq(float3 a, float3 b) {
    return  almostEqualUlps(a.x, b.x, 1) &&
            almostEqualUlps(a.y, b.y, 1) &&
            almostEqualUlps(a.z, b.z, 1);
}

TEST(FilamentTest, AabbMath) {
    constexpr Aabb aabb = {{4, 5, 6}, {12, 14, 11}};

    const mat4f m(mat3f::rotation(F_PI_2, float3 {0, 0, 1}), float3 {-4, -5, -6});
    const Aabb result = aabb.transform(m);

    // Compare Arvo's method (above) with the naive method (below).
    const float3 a = (m * float4(aabb.min.x, aabb.min.y, aabb.min.z, 1.0)).xyz;
    const float3 b = (m * float4(aabb.min.x, aabb.min.y, aabb.max.z, 1.0)).xyz;
    const float3 c = (m * float4(aabb.min.x, aabb.max.y, aabb.min.z, 1.0)).xyz;
    const float3 d = (m * float4(aabb.min.x, aabb.max.y, aabb.max.z, 1.0)).xyz;
    const float3 e = (m * float4(aabb.max.x, aabb.min.y, aabb.min.z, 1.0)).xyz;
    const float3 f = (m * float4(aabb.max.x, aabb.min.y, aabb.max.z, 1.0)).xyz;
    const float3 g = (m * float4(aabb.max.x, aabb.max.y, aabb.min.z, 1.0)).xyz;
    const float3 h = (m * float4(aabb.max.x, aabb.max.y, aabb.max.z, 1.0)).xyz;
    const Aabb expected {
        .min = min(min(min(min(min(min(min(a, b), c), d), e), f), g), h),
        .max = max(max(max(max(max(max(max(a, b), c), d), e), f), g), h),
    };

    EXPECT_PRED2(vec3eq, result.min, expected.min);
    EXPECT_PRED2(vec3eq, result.max, expected.max);
}

TEST(FilamentTest, SkinningMath) {

    struct Bone {
        quatf q;
        float4 t;
        float4 s;
    };

    auto makeBone = [&](mat4f m) -> Bone {
        // figure out the scales
        float4 s = { length(m[0]), length(m[1]), length(m[2]), 0.0f };
        if (dot(cross(m[0].xyz, m[1].xyz), m[2].xyz) < 0) {
            s[2] = -s[2];
        }

        // compute the inverse scales
        float4 is = { 1.0f/s.x, 1.0f/s.y, 1.0f/s.z, 0.0f };

        // normalize the matrix
        m[0] *= is[0];
        m[1] *= is[1];
        m[2] *= is[2];


        Bone bone;
        bone.s = s;
        bone.q = m.toQuaternion();
        bone.t = m[3];
        return bone;
    };

    auto applyBone = [](Bone const& bone, float3 v) -> float3 {
        float4 q = bone.q.xyzw;
        float3 t = bone.t.xyz;
        float3 s = bone.s.xyz;

        // apply the non-uniform scales
        v *= s;

        // apply the rigid transform (valid only for unit quaternions)
        v += 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);

        // apply the translation
        v += t;

        return v;
    };

    auto check = [&](mat4f m, float3 v) {
        float3 expect = (m * v).xyz;
        float3 actual = applyBone(makeBone(m), v);
        static constexpr float value_eps = 40 * std::numeric_limits<float>::epsilon();
        EXPECT_NEAR(expect.x, actual.x, value_eps);
        EXPECT_NEAR(expect.y, actual.y, value_eps);
        EXPECT_NEAR(expect.z, actual.z, value_eps);
    };

    mat4f m;
    constexpr float3 v = {1, 2, 3};

    m = mat4f::translation(float3{1, 2, 3});
    check(m, v);

    m = mat4f::scaling(float3{1, 2, 3});
    check(m, v);

    m = mat4f::scaling(float3{1, 2, 3}) * mat4f::translation(float3{1, 2, 3});
    check(m, v);

    m = mat4f::translation(float3{1, 2, 3}) * mat4f::scaling(float3{1, 2, 3});
    check(m, v);

    m = mat4f::translation(float3{1, 2, 3}) * mat4f::scaling(float3{1, -4, 1});
    check(m, v);


    std::default_random_engine generator(82828); // NOLINT
    std::uniform_real_distribution<float> distribution(-4.0f, 4.0f);
    std::uniform_real_distribution<float> scale_dist(0.5f, 4.0f);
    std::uniform_real_distribution<float> dangle(-f::TAU, f::TAU);
    auto rand_gen = [&]() { return distribution(generator); };
    auto rand_scale = [&]() {
        float const s = scale_dist(generator);
        return rand_gen() < 0.0f ? -s : s;
    };

    for (size_t i = 0; i < 100; ++i) {
        float3 axis{ rand_gen(), rand_gen(), rand_gen() };
        if (length(axis) < 1e-3f) {
            axis = float3{ 0.0f, 1.0f, 0.0f };
        }
        m =
                mat4f::translation(float3{ rand_gen(), rand_gen(), rand_gen() }) *
                mat4f::rotation(dangle(generator), normalize(axis)) *
                mat4f::scaling(float3{ rand_scale(), rand_scale(), rand_scale() });
        check(m, v);
    }
}

namespace filament {

TEST(FilamentTest, Bones) {
    EXPECT_EQ(FSkinningBuffer::getPhysicalBoneCount(0), 0u);
    EXPECT_EQ(FSkinningBuffer::getPhysicalBoneCount(1), size_t(CONFIG_MAX_BONE_COUNT));
    EXPECT_EQ(FSkinningBuffer::getPhysicalBoneCount(CONFIG_MAX_BONE_COUNT),
            size_t(CONFIG_MAX_BONE_COUNT));
    EXPECT_EQ(FSkinningBuffer::getPhysicalBoneCount(CONFIG_MAX_BONE_COUNT + 1),
            size_t(2 * CONFIG_MAX_BONE_COUNT));

    auto mulBoneVertex = [](PerRenderableBoneUib::BoneData const& bone, float3 v) -> float3 {
        mat4f const t(
                bone.transform[0],
                bone.transform[1],
                bone.transform[2],
                float4{ 0.0f, 0.0f, 0.0f, 1.0f });
        mat4f const m = transpose(t);
        return v.x * m[0].xyz + (v.y * m[1].xyz + (v.z * m[2].xyz + m[3].xyz));
    };

    auto mulBoneNormal = [](PerRenderableBoneUib::BoneData const& bone, float3 n) -> float3 {
        float const a = bone.transform[0][0];
        float const b = bone.transform[0][1];
        float const c = bone.transform[0][2];
        float const d = bone.transform[1][0];
        float const e = bone.transform[1][1];
        float const f = bone.transform[1][2];
        float const g = bone.transform[2][0];
        float const h = bone.transform[2][1];
        float const i = bone.transform[2][2];

        mat3f cof;
        cof[0] = bone.cof0;
        cof[1] = float3{ bone.cof1x, a * i - c * g, c * d - a * f };
        cof[2] = float3{ d * h - e * g, b * g - a * h, a * e - b * d };
        return normalize(cof * n);
    };

    std::default_random_engine generator(82828); // NOLINT
    std::uniform_real_distribution<float> distribution(-4.0f, 4.0f);
    std::uniform_real_distribution<float> scale_dist(0.5f, 4.0f);
    std::uniform_real_distribution<float> dangle(-f::TAU, f::TAU);
    auto rand_gen = [&]() { return distribution(generator); };
    auto rand_scale = [&]() {
        float const s = scale_dist(generator);
        return rand_gen() < 0.0f ? -s : s;
    };

    constexpr float3 v = { 1.0f, 2.0f, 3.0f };
    float3 const n = normalize(float3{ 1.0f, -2.0f, 0.5f });

    for (size_t i = 0; i < 100; ++i) {
        float3 axis{ rand_gen(), rand_gen(), rand_gen() };
        if (length(axis) < 1e-3f) {
            axis = float3{ 0.0f, 1.0f, 0.0f };
        }
        mat4f const m =
                mat4f::translation(float3{ rand_gen(), rand_gen(), rand_gen() }) *
                mat4f::rotation(dangle(generator), normalize(axis)) *
                mat4f::scaling(float3{ rand_scale(), rand_scale(), rand_scale() });

        PerRenderableBoneUib::BoneData const bone = FSkinningBuffer::makeBone(m);

        float3 const expectedPos = (m * float4{ v, 1.0f }).xyz;
        float3 const actualPos = mulBoneVertex(bone, v);
        EXPECT_NEAR(expectedPos.x, actualPos.x, 1e-5f);
        EXPECT_NEAR(expectedPos.y, actualPos.y, 1e-5f);
        EXPECT_NEAR(expectedPos.z, actualPos.z, 1e-5f);

        float3 const expectedNormal = normalize(cof(m.upperLeft()) * n);
        float3 const actualNormal = mulBoneNormal(bone, n);
        EXPECT_NEAR(expectedNormal.x, actualNormal.x, 1e-5f);
        EXPECT_NEAR(expectedNormal.y, actualNormal.y, 1e-5f);
        EXPECT_NEAR(expectedNormal.z, actualNormal.z, 1e-5f);
    }
}

} // namespace filament

TEST(FilamentTest, TransformManagerSimple) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);
    Entity const root = em.create();
    tcm.create(root);

    auto const ti = tcm.getInstance(root);

    constexpr auto t = mat4f::translation(float3{ 1, 2, 3 });
    auto const prev = tcm.getWorldTransform(ti);
    tcm.setTransform(ti, t);
    auto const updated = tcm.getWorldTransform(ti);

    EXPECT_NE(prev, t);
    EXPECT_EQ(updated, t);
}

TEST(FilamentTest, TransformManager) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);
    tcm.setAccurateTranslationsEnabled(true);
    std::array<Entity, 3> entities;
    em.create(entities.size(), entities.data());

    // test component creation
    tcm.create(entities[0]);
    EXPECT_TRUE(tcm.hasComponent(entities[0]));
    TransformManager::Instance parent = tcm.getInstance(entities[0]);
    EXPECT_TRUE(bool(parent));

    // test component creation with parent
    tcm.create(entities[1], parent, mat4f{});
    EXPECT_TRUE(tcm.hasComponent(entities[1]));
    TransformManager::Instance child = tcm.getInstance(entities[1]);
    EXPECT_TRUE(bool(child));

    // test default values
    EXPECT_EQ(tcm.getTransform(parent), mat4f{ float4{ 1 }});
    EXPECT_EQ(tcm.getWorldTransform(parent), mat4f{ float4{ 1 }});
    EXPECT_EQ(tcm.getTransform(child), mat4f{ float4{ 1 }});
    EXPECT_EQ(tcm.getWorldTransform(child), mat4f{ float4{ 1 }});

    // test setting a transform
    tcm.setTransform(parent, mat4f{ float4{ 2 }});

    // test local and world transform propagation
    EXPECT_EQ(tcm.getTransform(parent), mat4f{ float4{ 2 }});
    EXPECT_EQ(tcm.getWorldTransform(parent), mat4f{ float4{ 2 }});
    EXPECT_EQ(tcm.getTransform(child), mat4f{ float4{ 1 }});
    EXPECT_EQ(tcm.getWorldTransform(child), mat4f{ float4{ 2 }});

    //
    // test out-of-order parent/child
    //

    tcm.create(entities[2]);
    EXPECT_TRUE(tcm.hasComponent(entities[2]));
    TransformManager::Instance newParent = tcm.getInstance(entities[2]);
    ASSERT_LT(child, newParent);

    // test reparenting
    tcm.setParent(child, newParent);

    // make sure child/parent are out of order (i.e.: setParent() doesn't invalidate instances)
    EXPECT_LT(tcm.getInstance(entities[1]), tcm.getInstance(entities[2]));

    constexpr auto t = mat4::translation(double3(1.0 / 3.0));
    tcm.setTransform(newParent, t);

    // check transform propagation

    // our "high precision" mode only preserves 48 bits of the double mantissa (out of 53).
    // This constant loses 5 bits out of 1/3
    constexpr mat4 PRECISION_KILLER_5BITS = mat4::translation(double3(16.0));
    EXPECT_EQ(tcm.getTransformAccurate(newParent)      + PRECISION_KILLER_5BITS, t + PRECISION_KILLER_5BITS);
    EXPECT_EQ(tcm.getWorldTransformAccurate(newParent) + PRECISION_KILLER_5BITS, t + PRECISION_KILLER_5BITS);
    EXPECT_EQ(tcm.getWorldTransformAccurate(child)     + PRECISION_KILLER_5BITS, t + PRECISION_KILLER_5BITS);
    EXPECT_EQ(tcm.getTransformAccurate(child), mat4{ 1.0 });

    // check children iterators
    size_t c = 0;
    auto first = tcm.getChildrenBegin(newParent);
    auto last = tcm.getChildrenEnd(newParent);
    while (first != last) {
        EXPECT_TRUE(first->isValid());
        TransformManager::Instance const& instanceRef = *first;
        (void)instanceRef;
        ++first;
        c++;
    }

    auto endIt = tcm.getChildrenEnd(parent);
    EXPECT_EQ(endIt++, tcm.getChildrenEnd(parent));
    EXPECT_EQ(endIt, tcm.getChildrenEnd(parent));
    EXPECT_EQ(tcm.getChildrenBegin(parent), tcm.getChildrenEnd(parent));
    EXPECT_EQ(c, tcm.getChildCount(newParent));

    // verify copy assignment
    {
        auto itCopy = tcm.getChildrenBegin(newParent);
        itCopy = tcm.getChildrenEnd(newParent);
        EXPECT_EQ(itCopy, tcm.getChildrenEnd(newParent));
    }

    // test range-based for loop
    size_t rangeCount = 0;
    for (auto ch : tcm.getChildrenRange(newParent)) {
        EXPECT_TRUE(ch.isValid());
        rangeCount++;
    }
    EXPECT_EQ(rangeCount, c);
}

#if !defined(NDEBUG) && defined(GTEST_HAS_DEATH_TEST)
TEST(FilamentTest, TransformManagerSetParentCycle) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    std::array<Entity, 3> entities;
    em.create(entities.size(), entities.data());

    tcm.create(entities[0]);
    TransformManager::Instance const root = tcm.getInstance(entities[0]);

    tcm.create(entities[1], root, mat4f{});
    TransformManager::Instance const child = tcm.getInstance(entities[1]);

    tcm.create(entities[2], child, mat4f{});
    TransformManager::Instance const grandchild = tcm.getInstance(entities[2]);

    // Re-parenting a node to itself or any of its descendants must fail an invariant assertion.
    EXPECT_DEATH(tcm.setParent(root, root), "failed assertion");
    EXPECT_DEATH(tcm.setParent(root, child), "failed assertion");
    EXPECT_DEATH(tcm.setParent(root, grandchild), "failed assertion");

    for (auto e : entities) {
        tcm.destroy(e);
        em.destroy(e);
    }
}
#endif

TEST(FilamentTest, TransformManagerChildrenIteration) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    std::array<Entity, 5> entities;
    em.create(entities.size(), entities.data());

    // Entity 0 will be our root/parent
    tcm.create(entities[0]);
    TransformManager::Instance const parent = tcm.getInstance(entities[0]);

    // 1. Test parent with no children
    {
        auto range = tcm.getChildrenRange(parent);
        EXPECT_TRUE(range.begin() == range.end());
        EXPECT_EQ(tcm.getChildCount(parent), 0u);

        size_t loopCount = 0;
        for (auto const child : range) {
            (void)child;
            loopCount++;
        }
        EXPECT_EQ(loopCount, 0u);
    }

    // 2. Add child 1
    tcm.create(entities[1], parent, mat4f{});
    TransformManager::Instance const child1 = tcm.getInstance(entities[1]);

    // Test parent with 1 child
    {
        auto range = tcm.getChildrenRange(parent);
        EXPECT_TRUE(range.begin() != range.end());
        EXPECT_EQ(tcm.getChildCount(parent), 1u);

        auto it = range.begin();
        EXPECT_EQ(*it, child1);
        EXPECT_TRUE(it->isValid());
        EXPECT_EQ(it->asValue(), child1.asValue());

        ++it;
        EXPECT_TRUE(it == range.end());
    }

    // 3. Add child 2 and 3
    tcm.create(entities[2], parent, mat4f{});
    tcm.create(entities[3], parent, mat4f{});
    TransformManager::Instance const child2 = tcm.getInstance(entities[2]);
    TransformManager::Instance const child3 = tcm.getInstance(entities[3]);

    // Test iterator mechanics and range traversal with multiple children
    {
        auto range = tcm.getChildrenRange(parent);
        EXPECT_EQ(tcm.getChildCount(parent), 3u);

        // Verify range-based iteration
        std::vector<TransformManager::Instance> elements;
        for (auto const child : range) {
            elements.push_back(child);
        }
        EXPECT_EQ(elements.size(), 3u);

        // Traverse order: child3 -> child2 -> child1
        EXPECT_EQ(elements[0], child3);
        EXPECT_EQ(elements[1], child2);
        EXPECT_EQ(elements[2], child1);

        // Verify Iterator Equality/Inequality operator
        auto it1 = range.begin();
        auto it2 = range.begin();
        EXPECT_TRUE(it1 == it2);
        EXPECT_FALSE(it1 != it2);

        ++it1;
        EXPECT_FALSE(it1 == it2);
        EXPECT_TRUE(it1 != it2);

        // Verify Postfix Increment operator
        auto itPostfix = it2++;
        EXPECT_EQ(itPostfix, range.begin());
        EXPECT_EQ(it2, it1);

        // Verify Copy Construction
        auto itCopy(it1);
        EXPECT_EQ(itCopy, it1);
        ++itCopy;
        EXPECT_NE(itCopy, it1);

        // Verify Copy Assignment
        itCopy = it1;
        EXPECT_EQ(itCopy, it1);
        ++itCopy;
        EXPECT_NE(itCopy, it1);
    }

    // Cleanup entities
    for (auto e : entities) {
        em.destroy(e);
    }
}

TEST(FilamentTest, RenderableManagerCallback) {
    FEngine* engine = downcast(Engine::create(Engine::Backend::NOOP));
    auto& rm = engine->getRenderableManager();
    EntityManager& em = EntityManager::get();
    Entity const e = em.create();

    int callbackCount = 0;
    auto callback = [&](Slice<const Entity> entities) {
        callbackCount += entities.size();
    };

    rm.registerChangeCallback(&rm, std::move(callback));

    // Test addComponent
    RenderableManager::Builder(1).boundingBox({{0,0,0},{1,1,1}}).build(*engine, e);
    rm.flushNotifications();
    EXPECT_GT(callbackCount, 0);

    callbackCount = 0;

    // Test modify
    auto const instance = rm.getInstance(e);
    rm.setLayerMask(instance, 0x2);
    rm.flushNotifications();
    EXPECT_EQ(callbackCount, 1);

    callbackCount = 0;

    // Test removeComponent
    rm.destroy(e, engine->getDriverApi());
    rm.flushNotifications();
    EXPECT_EQ(callbackCount, 1);

    rm.unregisterChangeCallback(&rm);
    em.destroy(e);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, LightManagerCallback) {
    FEngine* engine = downcast(Engine::create(Engine::Backend::NOOP));
    auto& lm = engine->getLightManager();
    EntityManager& em = EntityManager::get();
    Entity const e = em.create();

    int callbackCount = 0;
    auto callback = [&](Slice<const Entity> entities) {
        callbackCount += entities.size();
    };

    lm.registerChangeCallback(&lm, std::move(callback));

    // Test addComponent
    LightManager::Builder(LightManager::Type::POINT).build(*engine, e);
    lm.flushNotifications();
    EXPECT_GT(callbackCount, 0);

    callbackCount = 0;

    // Test modify
    auto const instance = lm.getInstance(e);
    lm.setIntensity(instance, 2000.0f, FLightManager::IntensityUnit::LUMEN_LUX);
    lm.flushNotifications();
    EXPECT_EQ(callbackCount, 1);

    callbackCount = 0;

    // Test removeComponent
    lm.destroy(e);
    lm.flushNotifications();
    EXPECT_EQ(callbackCount, 1);

    lm.unregisterChangeCallback(&lm);
    em.destroy(e);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, TransformManagerCallback) {
    FEngine* engine = downcast(Engine::create(Engine::Backend::NOOP));
    auto& tcm = engine->getTransformManager();
    EntityManager& em = EntityManager::get();
    Entity const e = em.create();

    int callbackCount = 0;
    auto callback = [&](Slice<const Entity> entities) {
        callbackCount += entities.size();
    };

    tcm.registerChangeCallback(&tcm, std::move(callback));

    // Test addComponent
    tcm.create(e);
    tcm.flushNotifications();
    EXPECT_GT(callbackCount, 0);

    callbackCount = 0;

    // Test modify
    auto const instance = tcm.getInstance(e);
    constexpr auto t = mat4f::translation(float3{ 1, 2, 3 });
    tcm.setTransform(instance, t);
    tcm.flushNotifications();
    EXPECT_EQ(callbackCount, 1);

    tcm.unregisterChangeCallback(&tcm);
    tcm.destroy(e);
    em.destroy(e);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, InstanceBufferUidAndRevision) {
    FEngine* engine = downcast(Engine::create(Engine::Backend::NOOP));

    std::array<mat4f, 2> const transforms = {
            mat4f::translation(float3{ 1.0f, 2.0f, 3.0f }),
            mat4f::translation(float3{ 4.0f, 5.0f, 6.0f }) };

    FInstanceBuffer* const a = downcast(InstanceBuffer::Builder(transforms.size())
            .localTransforms(transforms.data())
            .build(*engine));
    FInstanceBuffer* const b = downcast(InstanceBuffer::Builder(transforms.size())
            .build(*engine));

    // 1. uids are unique and never 0
    EXPECT_NE(a->getUid(), 0u);
    EXPECT_NE(b->getUid(), 0u);
    EXPECT_NE(a->getUid(), b->getUid());

    // 2. the uid of a destroyed InstanceBuffer is never reused
    uint64_t const uidB = b->getUid();
    engine->destroy(b);
    FInstanceBuffer* const c = downcast(InstanceBuffer::Builder(1).build(*engine));
    EXPECT_NE(c->getUid(), 0u);
    EXPECT_NE(c->getUid(), a->getUid());
    EXPECT_NE(c->getUid(), uidB);

    // 3. the revision only changes when the local transforms actually change
    uint64_t const revision = a->getRevision();
    a->setLocalTransforms(transforms.data(), transforms.size(), 0); // same transforms
    EXPECT_EQ(a->getRevision(), revision);
    a->setLocalTransforms(transforms.data(), 0, 0);                 // no transforms
    EXPECT_EQ(a->getRevision(), revision);

    mat4f const moved = mat4f::translation(float3{ 7.0f, 8.0f, 9.0f });
    a->setLocalTransforms(&moved, 1, 1);
    EXPECT_EQ(a->getRevision(), revision + 1);
    EXPECT_EQ(a->getLocalTransform(0), transforms[0]);
    EXPECT_EQ(a->getLocalTransform(1), moved);
    EXPECT_EQ(a->getLocalTransforms()[1], moved);

    a->setLocalTransforms(&moved, 1, 1);                            // same again
    EXPECT_EQ(a->getRevision(), revision + 1);

    // 4. the revision is per InstanceBuffer
    EXPECT_EQ(c->getRevision(), 0u);

    engine->destroy(a);
    engine->destroy(c);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, TransformManagerHierarchyAndMath) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    // Build a 3-level hierarchy:
    // root (0) -> childA (1), childB (2), childC (3)
    // childA (1) -> grandChildA1 (4), grandChildA2 (5)
    // childB (2) -> grandChildB1 (6)
    std::array<Entity, 7> entities;
    em.create(entities.size(), entities.data());

    // Asymmetric full 4x4 matrices so every lane and row/col combination is uniquely tested
    auto makeTestMat = [](float s) -> mat4f {
        return mat4f{
            float4{ 1.0f + s,  2.0f - s,  0.5f * s,  0.1f * s },
            float4{ -0.5f * s, 1.5f + s,  2.5f - s,  0.2f * s },
            float4{ 0.25f * s, -1.0f + s, 1.25f + s, 0.3f * s },
            float4{ 10.0f * s, 20.0f * s, 30.0f * s, 1.0f + 0.05f * s }
        };
    };

    mat4f const mRoot = makeTestMat(1.0f);
    mat4f const mChildA = makeTestMat(2.0f);
    mat4f const mChildB = makeTestMat(3.0f);
    mat4f const mChildC = makeTestMat(4.0f);
    mat4f const mGrandA1 = makeTestMat(5.0f);
    mat4f const mGrandA2 = makeTestMat(6.0f);
    mat4f const mGrandB1 = makeTestMat(7.0f);

    tcm.create(entities[0], {}, mRoot);
    auto const iRoot = tcm.getInstance(entities[0]);

    tcm.create(entities[1], iRoot, mChildA);
    tcm.create(entities[2], iRoot, mChildB);
    tcm.create(entities[3], iRoot, mChildC);
    auto const iChildA = tcm.getInstance(entities[1]);
    auto const iChildB = tcm.getInstance(entities[2]);
    auto const iChildC = tcm.getInstance(entities[3]);

    tcm.create(entities[4], iChildA, mGrandA1);
    tcm.create(entities[5], iChildA, mGrandA2);
    tcm.create(entities[6], iChildB, mGrandB1);
    auto const iGrandA1 = tcm.getInstance(entities[4]);
    auto const iGrandA2 = tcm.getInstance(entities[5]);
    auto const iGrandB1 = tcm.getInstance(entities[6]);

    auto expectMatNear = [](mat4f const& a, mat4f const& b, float eps = 1e-4f) {
        for (size_t c = 0; c < 4; ++c) {
            for (size_t r = 0; r < 4; ++r) {
                float const tol = std::max(eps, std::abs(b[c][r]) * 2e-6f);
                EXPECT_NEAR(a[c][r], b[c][r], tol) << "col=" << c << " row=" << r;
            }
        }
    };

    // 1. Verify initial world transforms across all levels
    expectMatNear(tcm.getWorldTransform(iRoot), mRoot);
    expectMatNear(tcm.getWorldTransform(iChildA), mRoot * mChildA);
    expectMatNear(tcm.getWorldTransform(iChildB), mRoot * mChildB);
    expectMatNear(tcm.getWorldTransform(iChildC), mRoot * mChildC);
    expectMatNear(tcm.getWorldTransform(iGrandA1), (mRoot * mChildA) * mGrandA1);
    expectMatNear(tcm.getWorldTransform(iGrandA2), (mRoot * mChildA) * mGrandA2);
    expectMatNear(tcm.getWorldTransform(iGrandB1), (mRoot * mChildB) * mGrandB1);

    // 2. Track change notifications when updating root (all 7 nodes must be notified)
    std::vector<Entity> notified;
    tcm.registerChangeCallback(&tcm, [&](Slice<const Entity> changed) {
        notified.insert(notified.end(), changed.begin(), changed.end());
    });

    mat4f const mRoot2 = makeTestMat(1.5f);
    tcm.setTransform(iRoot, mRoot2);
    tcm.flushNotifications();
    EXPECT_EQ(notified.size(), 7u);

    expectMatNear(tcm.getWorldTransform(iRoot), mRoot2);
    expectMatNear(tcm.getWorldTransform(iChildA), mRoot2 * mChildA);
    expectMatNear(tcm.getWorldTransform(iChildB), mRoot2 * mChildB);
    expectMatNear(tcm.getWorldTransform(iChildC), mRoot2 * mChildC);
    expectMatNear(tcm.getWorldTransform(iGrandA1), (mRoot2 * mChildA) * mGrandA1);
    expectMatNear(tcm.getWorldTransform(iGrandA2), (mRoot2 * mChildA) * mGrandA2);
    expectMatNear(tcm.getWorldTransform(iGrandB1), (mRoot2 * mChildB) * mGrandB1);

    // 3. Update an intermediate node (childA) -> notifies childA, grandChildA1, grandChildA2 (3 nodes)
    notified.clear();
    mat4f const mChildA2 = makeTestMat(2.5f);
    tcm.setTransform(iChildA, mChildA2);
    tcm.flushNotifications();
    EXPECT_EQ(notified.size(), 3u);
    expectMatNear(tcm.getWorldTransform(iChildA), mRoot2 * mChildA2);
    expectMatNear(tcm.getWorldTransform(iGrandA1), (mRoot2 * mChildA2) * mGrandA1);
    expectMatNear(tcm.getWorldTransform(iGrandA2), (mRoot2 * mChildA2) * mGrandA2);
    expectMatNear(tcm.getWorldTransform(iGrandB1), (mRoot2 * mChildB) * mGrandB1);

    // 4. Update a parented leaf node (grandChildB1) -> notifies 1 node
    notified.clear();
    mat4f const mGrandB1_2 = makeTestMat(7.5f);
    tcm.setTransform(iGrandB1, mGrandB1_2);
    tcm.flushNotifications();
    EXPECT_EQ(notified.size(), 1u);
    expectMatNear(tcm.getWorldTransform(iGrandB1), (mRoot2 * mChildB) * mGrandB1_2);

    // 5. Reparent childA to become a root node (parent == 0)
    tcm.setParent(iChildA, {});
    expectMatNear(tcm.getWorldTransform(iChildA), mChildA2);
    expectMatNear(tcm.getWorldTransform(iGrandA1), mChildA2 * mGrandA1);
    expectMatNear(tcm.getWorldTransform(iGrandA2), mChildA2 * mGrandA2);

    // 6. Accurate translations mode on both root and child
    tcm.setAccurateTranslationsEnabled(true);
    mat4 const dRoot = mat4::translation(double3{ 100000.125, -200000.25, 300000.5 });
    mat4 const dChild = mat4::translation(double3{ 0.0001220703125, -0.000244140625, 0.00048828125 });
    tcm.setParent(iChildA, iRoot);
    tcm.setTransform(iRoot, dRoot);
    tcm.setTransform(iChildA, dChild);
    mat4 const expectedWorldAccurate = dRoot * dChild;
    mat4 const actualWorldAccurate = tcm.getWorldTransformAccurate(iChildA);
    for (size_t c = 0; c < 4; ++c) {
        for (size_t r = 0; r < 4; ++r) {
            EXPECT_NEAR(actualWorldAccurate[c][r], expectedWorldAccurate[c][r], 1e-6);
        }
    }

    // 7. Exercise non-recursive transformChildren stack overflow fallback (>128 sibling subtrees)
    constexpr size_t BRANCH_COUNT = 140;
    std::vector<Entity> wideEntities(BRANCH_COUNT * 2);
    em.create(wideEntities.size(), wideEntities.data());
    mat4f const stepMat = mat4f::translation(float3{ 1.0f, 2.0f, 3.0f });
    for (size_t i = 0; i < BRANCH_COUNT; ++i) {
        tcm.create(wideEntities[i], iRoot, stepMat);
        auto const iBranch = tcm.getInstance(wideEntities[i]);
        tcm.create(wideEntities[BRANCH_COUNT + i], iBranch, stepMat);
    }

    for (bool const accurate : { false, true }) {
        tcm.setAccurateTranslationsEnabled(accurate);
        tcm.flushNotifications();
        notified.clear();
        float const scale = accurate ? 2.0f : 1.0f;
        mat4f const rootTranslate = mat4f::translation(float3{ 10.0f * scale, 20.0f * scale, 30.0f * scale });
        tcm.setTransform(iRoot, rootTranslate);
        tcm.flushNotifications();
        EXPECT_EQ(notified.size(), 7u + BRANCH_COUNT * 2);
        mat4f const expectedLeaf = rootTranslate * stepMat * stepMat;
        for (size_t i = 0; i < BRANCH_COUNT; ++i) {
            auto const iLeaf = tcm.getInstance(wideEntities[BRANCH_COUNT + i]);
            expectMatNear(tcm.getWorldTransform(iLeaf), expectedLeaf);
        }
    }

    tcm.unregisterChangeCallback(&tcm);
    notified.clear();
    utils::PagedArenaBitset dirtyBitset;
    tcm.registerBitset(&dirtyBitset);
    for (bool const accurate : { false, true }) {
        tcm.setAccurateTranslationsEnabled(accurate);
        tcm.flushNotifications();
        dirtyBitset.clear();
        float const scale = accurate ? 2.0f : 1.0f;
        mat4f const rootTranslate = mat4f::translation(float3{ -5.0f * scale, 15.0f * scale, -25.0f * scale });
        tcm.setTransform(iRoot, rootTranslate);
        tcm.flushNotifications();
        EXPECT_TRUE(notified.empty());
        EXPECT_EQ(dirtyBitset.size(), 7u + BRANCH_COUNT * 2);
        mat4f const expectedLeaf = rootTranslate * stepMat * stepMat;
        for (size_t i = 0; i < BRANCH_COUNT; ++i) {
            auto const iLeaf = tcm.getInstance(wideEntities[BRANCH_COUNT + i]);
            expectMatNear(tcm.getWorldTransform(iLeaf), expectedLeaf);
        }
    }
    tcm.unregisterBitset(&dirtyBitset);

    for (auto e : wideEntities) {
        tcm.destroy(e);
        em.destroy(e);
    }
    for (auto e : entities) {
        tcm.destroy(e);
        em.destroy(e);
    }
}

TEST(FilamentTest, TransformManagerLazyAndConcurrent) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    std::array<Entity, 4> entities;
    em.create(entities.size(), entities.data());

    mat4f const m0 = mat4f::translation(float3{ 1.0f, 2.0f, 3.0f });
    mat4f const m1 = mat4f::translation(float3{ 4.0f, 5.0f, 6.0f });
    mat4f const m2 = mat4f::translation(float3{ 7.0f, 8.0f, 9.0f });
    mat4f const m3 = mat4f::translation(float3{ 10.0f, 11.0f, 12.0f });

    // Chain: e0 (root) -> e1 -> e2 -> e3
    tcm.create(entities[0], {}, m0);
    auto const i0 = tcm.getInstance(entities[0]);
    tcm.create(entities[1], i0, m1);
    auto const i1 = tcm.getInstance(entities[1]);
    tcm.create(entities[2], i1, m2);
    auto const i2 = tcm.getInstance(entities[2]);
    tcm.create(entities[3], i2, m3);
    auto const i3 = tcm.getInstance(entities[3]);
    tcm.flushNotifications();

    utils::PagedArenaBitset dirtyBitset;
    tcm.registerBitset(&dirtyBitset);
    std::atomic<size_t> callbackNotifications{ 0 };
    tcm.registerChangeCallback(&tcm, [&](Slice<const Entity> changed) {
        callbackNotifications.fetch_add(changed.size(), std::memory_order_relaxed);
    });

    // 1. Identical setTransform early exit: 0 notifications and 0 bitset bits
    dirtyBitset.clear();
    callbackNotifications.store(0, std::memory_order_relaxed);
    tcm.setTransform(i0, m0);
    tcm.setTransform(i1, m1);
    tcm.setTransform(i2, m2);
    tcm.setTransform(i3, m3);
    tcm.flushNotifications();
    EXPECT_EQ(dirtyBitset.size(), 0u);
    EXPECT_EQ(callbackNotifications.load(std::memory_order_relaxed), 0u);

    // 2. Repeated updates (T, R, S) and non-contiguous bottom-up + top-down updates:
    // Update leaf i3 first, then root i0 three times (leaving i1, i2 untouched directly).
    mat4f const i3New = mat4f::translation(float3{ -1.0f, -2.0f, -3.0f });
    mat4f const i0Step1 = mat4f::translation(float3{ 10.0f, 0.0f, 0.0f });
    mat4f const i0Step2 = mat4f::translation(float3{ 10.0f, 20.0f, 0.0f });
    mat4f const i0Final = mat4f::translation(float3{ 10.0f, 20.0f, 30.0f });

    tcm.setTransform(i3, i3New);
    tcm.setTransform(i0, i0Step1);
    tcm.setTransform(i0, i0Step2);
    tcm.setTransform(i0, i0Final);
    tcm.flushNotifications();

    // All 4 nodes in the chain must be notified exactly once
    EXPECT_EQ(dirtyBitset.size(), 4u);
    EXPECT_EQ(callbackNotifications.load(std::memory_order_relaxed), 4u);
    EXPECT_EQ(tcm.getWorldTransform(i3), i0Final * m1 * m2 * i3New);

    // 3. Multithreaded concurrent const reads (getWorldTransform / getWorldTransformAccurate)
    // immediately after setTransform without a prior main-thread flush
    tcm.setAccurateTranslationsEnabled(true);
    mat4 const d0 = mat4::translation(double3{ 100000.5, -200000.25, 300000.125 });
    mat4 const d3 = mat4::translation(double3{ 0.5, 1.25, -2.125 });
    tcm.setTransform(i0, d0);
    tcm.setTransform(i3, d3);

    mat4 const expectedAccurate = d0 * mat4(m1) * mat4(m2) * d3;
    constexpr size_t THREAD_COUNT = 4;
    std::vector<std::thread> readers;
    readers.reserve(THREAD_COUNT);
    for (size_t t = 0; t < THREAD_COUNT; ++t) {
        readers.emplace_back([&]() {
            for (int iter = 0; iter < 100; ++iter) {
                mat4 const actual = tcm.getWorldTransformAccurate(i3);
                for (size_t c = 0; c < 4; ++c) {
                    for (size_t r = 0; r < 4; ++r) {
                        EXPECT_NEAR(actual[c][r], expectedAccurate[c][r], 1e-5);
                    }
                }
            }
        });
    }
    for (auto& th : readers) {
        th.join();
    }

    // 4. Verify setTransform(mat4f) clears localTranslationLo even when accurate mode is off
    // and even when the mat4f high part matches the previously set mat4 high part.
    tcm.setAccurateTranslationsEnabled(false);
    mat4 const dLarge = mat4::translation(double3{ 100000.123456789, -200000.987654321, 300000.555555555 });
    tcm.setTransform(i0, dLarge);
    mat4f const fLarge = mat4f(dLarge);
    // High part matches manager[i0].local, but localTranslationLo is non-zero; setTransform(mat4f) must not early-return!
    tcm.setTransform(i0, fLarge);
    EXPECT_EQ(tcm.getTransformAccurate(i0), mat4(fLarge));
    tcm.setAccurateTranslationsEnabled(true);
    EXPECT_EQ(tcm.getWorldTransformAccurate(i0), mat4(fLarge));

    // 5. Verify ChangeCallback re-entrancy when > MAX_DIRTY_COUNT (16) entities are committed:
    // Calling getWorldTransform() inside the callback (which fires mid-batch at 16 entities)
    // must not self-deadlock on mCommitLock and must observe updated world transforms for all
    // entities in the hierarchy, including those beyond the 16th entity.
    tcm.setAccurateTranslationsEnabled(false);
    constexpr size_t kChainLen = 24;
    Entity chain[kChainLen];
    em.create(kChainLen, chain);
    for (size_t k = 0; k < kChainLen; ++k) {
        auto parent = (k == 0) ? TransformManager::Instance{} : tcm.getInstance(chain[k - 1]);
        tcm.create(chain[k], parent, mat4f::translation(float3{ 1.0f, 0.0f, 0.0f }));
    }
    auto const tailInstance = tcm.getInstance(chain[kChainLen - 1]);
    size_t reentrantCallbacks = 0;
    tcm.registerChangeCallback(&chain, [&](Slice<const Entity> changed) {
        reentrantCallbacks += changed.size();
        for (Entity e : changed) {
            auto ci = tcm.getInstance(e);
            EXPECT_TRUE(ci.isValid());
            // Re-entrant read of the notified entity and the very last leaf in the 24-node chain
            (void)tcm.getWorldTransform(ci);
        }
        // Even on the first 16-entity flush, the 24th node's world transform must already be updated
        EXPECT_EQ(tcm.getWorldTransform(tailInstance),
                mat4f::translation(float3{ float(kChainLen + 1), 0.0f, 0.0f }));
        // Re-entrant flushNotifications() must not infinitely recurse
        tcm.flushNotifications();
    });
    // Dirty the root of the 24-node chain (+2 instead of +1) and trigger commit via getWorldTransform
    tcm.setTransform(tcm.getInstance(chain[0]), mat4f::translation(float3{ 2.0f, 0.0f, 0.0f }));
    EXPECT_EQ(tcm.getWorldTransform(tailInstance),
            mat4f::translation(float3{ float(kChainLen + 1), 0.0f, 0.0f }));
    tcm.flushNotifications();
    EXPECT_GE(reentrantCallbacks, kChainLen);
    tcm.unregisterChangeCallback(&chain);
    for (size_t k = 0; k < kChainLen; ++k) {
        tcm.destroy(chain[k]);
        em.destroy(chain[k]);
    }

    tcm.unregisterChangeCallback(&tcm);
    tcm.unregisterBitset(&dirtyBitset);
    for (auto e : entities) {
        tcm.destroy(e);
        em.destroy(e);
    }
}

TEST(FilamentTest, TransformManagerCreateOverloadsAndRecreation) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);
    tcm.setAccurateTranslationsEnabled(true);

    Entity const root = em.create();
    Entity const childDefault = em.create();
    Entity const childFloat = em.create();
    Entity const childDouble = em.create();

    // 1. Default create(Entity) initializes identity local transform and zero lo translation
    tcm.create(root);
    auto const rootInst = tcm.getInstance(root);
    ASSERT_TRUE(rootInst.isValid());
    EXPECT_EQ(tcm.getTransform(rootInst), mat4f{});
    EXPECT_EQ(tcm.getTransformAccurate(rootInst), mat4{});
    EXPECT_EQ(tcm.getWorldTransform(rootInst), mat4f{});
    EXPECT_EQ(tcm.getWorldTransformAccurate(rootInst), mat4{});

    // 2. Re-creating an entity with an existing component replaces it cleanly and updates transform.
    // Use translations with sub-float32-ULP residuals so localTranslationLo is non-zero.
    mat4 const rootAccurate = mat4::translation(
            double3{ 100000.1251220703125, -200000.250244140625, 300000.50048828125 });
    tcm.create(root, {}, rootAccurate);
    auto const newRootInst = tcm.getInstance(root);
    ASSERT_TRUE(newRootInst.isValid());
    for (size_t c = 0; c < 4; ++c) {
        for (size_t r = 0; r < 4; ++r) {
            EXPECT_NEAR(tcm.getTransformAccurate(newRootInst)[c][r], rootAccurate[c][r], 1e-6);
            EXPECT_NEAR(tcm.getWorldTransformAccurate(newRootInst)[c][r], rootAccurate[c][r], 1e-6);
        }
    }

    // 3. Create child with default overload, mat4f overload, and mat4 accurate overload
    tcm.create(childDefault);
    tcm.setParent(tcm.getInstance(childDefault), newRootInst);

    mat4f const floatLocal = mat4f::translation(float3{ 1.5f, -2.5f, 3.5f });
    tcm.create(childFloat, newRootInst, floatLocal);

    mat4 const doubleLocal = mat4::translation(
            double3{ 10000.37506103515625, -20000.6251220703125, 30000.875244140625 });
    tcm.create(childDouble, newRootInst, doubleLocal);

    mat4 const expectedFloatWorld = rootAccurate * mat4(floatLocal);
    mat4 const expectedDoubleWorld = rootAccurate * doubleLocal;
    for (size_t c = 0; c < 4; ++c) {
        for (size_t r = 0; r < 4; ++r) {
            EXPECT_NEAR(tcm.getTransformAccurate(tcm.getInstance(childDouble))[c][r],
                    doubleLocal[c][r], 1e-6);
            EXPECT_NEAR(tcm.getWorldTransformAccurate(tcm.getInstance(childDefault))[c][r],
                    rootAccurate[c][r], 1e-6);
            EXPECT_NEAR(tcm.getWorldTransformAccurate(tcm.getInstance(childFloat))[c][r],
                    expectedFloatWorld[c][r], 1e-6);
            EXPECT_NEAR(tcm.getWorldTransformAccurate(tcm.getInstance(childDouble))[c][r],
                    expectedDoubleWorld[c][r], 1e-6);
        }
    }

    Entity const all[] = { childDouble, childFloat, childDefault, root };
    tcm.destroyComponents(all, 4);
    em.destroy(4, all);
}

TEST(FilamentTest, ComponentManagersSingleProbeCreateAndDestroy) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    EntityManager& em = engine->getEntityManager();
    auto& tcm = engine->getTransformManager();
    auto& lcm = engine->getLightManager();

    Entity const e1 = em.create();
    Entity const e2 = em.create();
    Entity const eMissing = em.create();

    // 1. LightManager create, re-create on existing entity, and destroy
    LightManager::Builder(LightManager::Type::POINT)
            .intensityCandela(1000.0f)
            .build(*engine, e1);
    EXPECT_TRUE(lcm.hasComponent(e1));
    EXPECT_EQ(lcm.getType(lcm.getInstance(e1)), LightManager::Type::POINT);
    EXPECT_FLOAT_EQ(lcm.getIntensity(lcm.getInstance(e1)), 1000.0f);

    // Re-creating a light on e1 replaces the existing component
    LightManager::Builder(LightManager::Type::SUN)
            .intensity(2500.0f)
            .build(*engine, e1);
    EXPECT_TRUE(lcm.hasComponent(e1));
    EXPECT_EQ(lcm.getType(lcm.getInstance(e1)), LightManager::Type::SUN);
    EXPECT_FLOAT_EQ(lcm.getIntensity(lcm.getInstance(e1)), 2500.0f);

    // Destroying a missing entity is a safe no-op
    lcm.destroy(eMissing);
    lcm.destroy(e1);
    EXPECT_FALSE(lcm.hasComponent(e1));

    // 2. CameraManager create (auto-creates Transform), re-create, and destroy
    Camera* cam1 = engine->createCamera(e1);
    ASSERT_NE(cam1, nullptr);
    EXPECT_TRUE(tcm.hasComponent(e1));

    // Re-creating camera on e1 destroys old camera and creates a new one
    Camera* cam1Replaced = engine->createCamera(e1);
    ASSERT_NE(cam1Replaced, nullptr);
    EXPECT_EQ(engine->getCameraComponent(e1), cam1Replaced);

    // Camera on an entity that already owns a Transform does not destroy the Transform on camera destroy
    tcm.create(e2);
    Camera* cam2 = engine->createCamera(e2);
    ASSERT_NE(cam2, nullptr);
    engine->destroyCameraComponent(e2);
    EXPECT_EQ(engine->getCameraComponent(e2), nullptr);
    EXPECT_TRUE(tcm.hasComponent(e2));

    engine->destroyCameraComponent(e1);
    EXPECT_EQ(engine->getCameraComponent(e1), nullptr);
    EXPECT_FALSE(tcm.hasComponent(e1));

    tcm.destroy(e2);
    Entity const all[] = { e1, e2, eMissing };
    em.destroy(3, all);
    Engine::destroy(&engine);
}

TEST(FilamentTest, TransformManagerDefragment) {
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    // Build a fragmented hierarchy of 64 entities:
    // Create leaves first, then intermediate nodes, then roots, and wire parents via setParent
    // in reverse/scrambled order so parents initially reside at higher Instance indices than
    // their children and siblings are scattered non-contiguously across the SoA.
    constexpr size_t kNodeCount = 64;
    std::vector<Entity> entities(kNodeCount);
    em.create(kNodeCount, entities.data());

    // Create components in reverse order (index 63 down to 0)
    for (size_t idx = kNodeCount; idx > 0; --idx) {
        size_t const i = idx - 1;
        tcm.create(entities[i], {}, mat4f::translation(float3{ float(i + 1), float(i * 2), -float(i) }));
    }

    // Wire a 4-ary tree rooted at entities[0], entities[1], entities[2], entities[3]:
    // For i >= 4, parent is entities[(i - 4) / 4].
    for (size_t i = 4; i < kNodeCount; ++i) {
        Entity const parentEntity = entities[(i - 4) / 4];
        tcm.setParent(tcm.getInstance(entities[i]), tcm.getInstance(parentEntity));
    }

    // Also destroy a couple of leaf entities to create holes/swap-removals before defragmenting
    tcm.destroy(entities[kNodeCount - 1]);
    em.destroy(entities[kNodeCount - 1]);
    tcm.destroy(entities[kNodeCount - 2]);
    em.destroy(entities[kNodeCount - 2]);
    entities.resize(kNodeCount - 2);

    // Snapshot expected local, world, and parent relationships before defragmentation
    std::vector<mat4f> expectedLocal(entities.size());
    std::vector<mat4f> expectedWorld(entities.size());
    std::vector<Entity> expectedParent(entities.size());
    for (size_t i = 0; i < entities.size(); ++i) {
        auto const ci = tcm.getInstance(entities[i]);
        expectedLocal[i] = tcm.getTransform(ci);
        expectedWorld[i] = tcm.getWorldTransform(ci);
        expectedParent[i] = tcm.getParent(ci);
    }

    // Perform incremental amortized defragmentation with a small swap budget (e.g. 3 swaps per step)
    // and verify hierarchy & transform invariants after every single incremental step.
    for (size_t step = 0; step < 64; ++step) {
        // Also dirty a root transform mid-defragmentation to verify ensureWorldTransformsUpToDate()
        // inside defragment() keeps dirty instances consistent across swaps.
        if (step == 5) {
            auto const root0 = tcm.getInstance(entities[0]);
            mat4f const newRoot0 = mat4f::translation(float3{ 100.0f, 200.0f, 300.0f });
            tcm.setTransform(root0, newRoot0);
            expectedLocal[0] = newRoot0;
            for (size_t i = 0; i < entities.size(); ++i) {
                expectedWorld[i] = tcm.getWorldTransform(tcm.getInstance(entities[i]));
            }
            // Dirty again without reading before defragment() runs!
            mat4f const newRoot0B = mat4f::translation(float3{ 10.0f, 20.0f, 30.0f });
            tcm.setTransform(root0, newRoot0B);
            expectedLocal[0] = newRoot0B;
        }

        tcm.defragment(3);

        if (step == 5) {
            // Re-snapshot expectedWorld now that root0 changed to newRoot0B
            for (size_t i = 0; i < entities.size(); ++i) {
                expectedWorld[i] = tcm.getWorldTransform(tcm.getInstance(entities[i]));
            }
        }

        for (size_t i = 0; i < entities.size(); ++i) {
            auto const ci = tcm.getInstance(entities[i]);
            ASSERT_TRUE(ci.isValid());
            EXPECT_EQ(tcm.getParent(ci), expectedParent[i]);
            EXPECT_EQ(tcm.getTransform(ci), expectedLocal[i]);
            mat4f const actualWorld = tcm.getWorldTransform(ci);
            for (size_t c = 0; c < 4; ++c) {
                for (size_t r = 0; r < 4; ++r) {
                    EXPECT_NEAR(actualWorld[c][r], expectedWorld[i][c][r], 1e-4f);
                }
            }
        }
    }

    // Finish any remaining defragmentation via gc()
    for (size_t step = 0; step < 16; ++step) {
        tcm.gc();
    }

    // Verify strict BFS topological invariants after defragmentation completes:
    // 1. Every root node (parent == 0) precedes every child node, and for every child node,
    //    Instance(parent) < Instance(child).
    // 2. For every parent node, its children occupy strictly contiguous ascending Instance slots
    //    (nextChildInstance == prevChildInstance + 1).
    for (size_t i = 0; i < entities.size(); ++i) {
        auto const ci = tcm.getInstance(entities[i]);
        Entity const p = tcm.getParent(ci);
        if (!p.isNull()) {
            auto const pi = tcm.getInstance(p);
            EXPECT_LT(uint32_t(pi), uint32_t(ci));
        }

        uint32_t prevChildIdx = 0;
        for (auto it = tcm.getChildrenBegin(ci), end = tcm.getChildrenEnd(ci); it != end; ++it) {
            auto const childCi = *it;
            EXPECT_GT(uint32_t(childCi), uint32_t(ci));
            if (prevChildIdx != 0) {
                EXPECT_EQ(uint32_t(childCi), prevChildIdx + 1u);
            }
            prevChildIdx = uint32_t(childCi);
        }
    }

    // Verify that the !mTopologyDirty contiguous level-slice fast path in transformChildren()
    // computes exact world transforms for both root updates and internal subtree updates.
    tcm.setTransform(tcm.getInstance(entities[2]), mat4f::translation(float3{ -50.0f, 75.0f, -125.0f }));
    tcm.setTransform(tcm.getInstance(entities[5]), mat4f::translation(float3{ 12.0f, -34.0f, 56.0f }));
    for (size_t i = 0; i < entities.size(); ++i) {
        auto const ci = tcm.getInstance(entities[i]);
        mat4f expected = tcm.getTransform(ci);
        Entity p = tcm.getParent(ci);
        while (!p.isNull()) {
            expected = tcm.getTransform(tcm.getInstance(p)) * expected;
            p = tcm.getParent(tcm.getInstance(p));
        }
        mat4f const actual = tcm.getWorldTransform(ci);
        for (size_t c = 0; c < 4; ++c) {
            for (size_t r = 0; r < 4; ++r) {
                EXPECT_NEAR(actual[c][r], expected[c][r], 1e-4f);
            }
        }
    }

    // Now modify only a deep parent (reparent entities[40] under entities[12] and create a new child
    // under entities[13]): smart cursor invalidation should rewind only to parent 12 instead of 0,
    // so a single small defragment(16) call suffices to restore full BFS order across the entire tree.
    tcm.setParent(tcm.getInstance(entities[40]), tcm.getInstance(entities[12]));
    Entity const extraLeaf = em.create();
    tcm.create(extraLeaf, tcm.getInstance(entities[13]), mat4f::translation(float3{ 7.0f, 8.0f, 9.0f }));
    entities.push_back(extraLeaf);

    tcm.defragment(16);

    for (size_t i = 0; i < entities.size(); ++i) {
        auto const ci = tcm.getInstance(entities[i]);
        Entity const p = tcm.getParent(ci);
        if (!p.isNull()) {
            auto const pi = tcm.getInstance(p);
            EXPECT_LT(uint32_t(pi), uint32_t(ci));
        }
        uint32_t prevChildIdx = 0;
        for (auto it = tcm.getChildrenBegin(ci), end = tcm.getChildrenEnd(ci); it != end; ++it) {
            auto const childCi = *it;
            EXPECT_GT(uint32_t(childCi), uint32_t(ci));
            if (prevChildIdx != 0) {
                EXPECT_EQ(uint32_t(childCi), prevChildIdx + 1u);
            }
            prevChildIdx = uint32_t(childCi);
        }
    }

    // Now destroy a non-root leaf (entities[42]): smart cursor invalidation rewinds only to
    // min(oldParent, movedParent) (~slot 35) instead of 0, skipping the first ~35 nodes and
    // shifting only the remaining ~26 tail nodes left by 1 slot.
    tcm.destroy(entities[42]);
    em.destroy(entities[42]);
    entities.erase(entities.begin() + 42);

    tcm.defragment(28);

    for (size_t i = 0; i < entities.size(); ++i) {
        auto const ci = tcm.getInstance(entities[i]);
        Entity const p = tcm.getParent(ci);
        if (!p.isNull()) {
            auto const pi = tcm.getInstance(p);
            EXPECT_LT(uint32_t(pi), uint32_t(ci));
        }
        uint32_t prevChildIdx = 0;
        for (auto it = tcm.getChildrenBegin(ci), end = tcm.getChildrenEnd(ci); it != end; ++it) {
            auto const childCi = *it;
            EXPECT_GT(uint32_t(childCi), uint32_t(ci));
            if (prevChildIdx != 0) {
                EXPECT_EQ(uint32_t(childCi), prevChildIdx + 1u);
            }
            prevChildIdx = uint32_t(childCi);
        }
    }

    for (Entity e : entities) {
        tcm.destroy(e);
        em.destroy(e);
    }
}

TEST(FilamentTest, TransformManagerOrphans) {
    // Children orphaned by destroy() become roots: their world transform must become their local
    // transform, and their descendants must follow.
    EntityManager& em = EntityManager::get();
    FTransformManager tcm(em);

    mat4f const parentLocal = mat4f::translation(float3{ 10, 0, 0 });
    mat4f const childLocal = mat4f::translation(float3{ 0, 5, 0 });
    mat4f const grandChildLocal = mat4f::translation(float3{ 0, 0, 3 });

    auto world = [&tcm](Entity const e) {
        return tcm.getWorldTransform(tcm.getInstance(e));
    };

    auto cleanup = [&tcm, &em](std::vector<Entity> const& entities) {
        tcm.destroyComponents(entities.data(), entities.size());
        for (Entity const e : entities) {
            em.destroy(e);
        }
    };

    // Single destroy.
    {
        Entity const p = em.create();
        Entity const c = em.create();
        Entity const g = em.create();
        tcm.create(p, {}, parentLocal);
        tcm.create(c, tcm.getInstance(p), childLocal);
        tcm.create(g, tcm.getInstance(c), grandChildLocal);
        EXPECT_EQ(world(g), parentLocal * childLocal * grandChildLocal);

        tcm.destroy(p);
        EXPECT_TRUE(tcm.getParent(tcm.getInstance(c)).isNull());
        EXPECT_EQ(world(c), childLocal);
        EXPECT_EQ(world(g), childLocal * grandChildLocal);

        tcm.destroy(c);
        EXPECT_EQ(world(g), grandChildLocal);
        cleanup({ p, c, g });
    }

    // Batch destroy where components move after the orphan is recorded: destroying p moves c
    // (the last component) into p's slot, then destroying x moves y into x's slot.
    {
        Entity const p = em.create();
        Entity const x = em.create();
        Entity const y = em.create();
        Entity const c = em.create();
        tcm.create(p, {}, parentLocal);
        tcm.create(x);
        tcm.create(y);
        tcm.create(c, tcm.getInstance(p), childLocal);
        EXPECT_EQ(world(c), parentLocal * childLocal);

        Entity const batch[] = { p, x };
        tcm.destroyComponents(batch, 2);
        EXPECT_TRUE(tcm.getParent(tcm.getInstance(c)).isNull());
        EXPECT_EQ(world(c), childLocal);
        EXPECT_EQ(world(y), mat4f{});
        cleanup({ p, x, y, c });
    }

    // Batch destroy where an orphan is itself destroyed later in the same batch.
    {
        Entity const p = em.create();
        Entity const c = em.create();
        Entity const g = em.create();
        tcm.create(p, {}, parentLocal);
        tcm.create(c, tcm.getInstance(p), childLocal);
        tcm.create(g, tcm.getInstance(c), grandChildLocal);
        EXPECT_EQ(world(g), parentLocal * childLocal * grandChildLocal);

        Entity const batch[] = { p, c };
        tcm.destroyComponents(batch, 2);
        EXPECT_FALSE(tcm.hasComponent(c));
        EXPECT_EQ(world(g), grandChildLocal);
        cleanup({ p, c, g });
    }
}

TEST(FilamentTest, TransformManagerRandomizedHierarchy) {
    // Applies seeded random sequences of hierarchy edits, transform updates, and
    // partial defragmentations, and checks after every operation that each world transform
    // matches the product of the local transforms up the parent chain. Periodically, it runs
    // defragmentation to completion, checks the BFS layout, and exercises the defragmented fast
    // path. Odd seeds use accurate translations.
    EntityManager& em = EntityManager::get();
    constexpr uint32_t kSeedCount = 20;
    constexpr size_t kOpCount = 200;
    constexpr size_t kMaxNodes = 64;

    for (uint32_t seed = 0; seed < kSeedCount; ++seed) {
        SCOPED_TRACE(testing::Message() << "seed=" << seed);
        std::mt19937 rng(seed);
        bool const accurate = (seed & 1u) != 0;

        FTransformManager tcm(em);
        tcm.setAccurateTranslationsEnabled(accurate);
        std::vector<Entity> nodes;

        auto uniform = [&rng](size_t const n) {
            return std::uniform_int_distribution<size_t>(0, n - 1)(rng);
        };
        auto chance = [&rng](double const p) {
            return std::bernoulli_distribution(p)(rng);
        };

        // Accurate seeds use large translations and no rotation: the double-precision reference
        // is then exact, and world transforms computed in single precision would fail the check.
        // Other seeds use rotations and small translations.
        auto randomLocal = [&]() -> mat4 {
            if (accurate) {
                std::uniform_real_distribution<double> t(-2e5, 2e5);
                return mat4::translation(double3{ t(rng), t(rng), t(rng) });
            }
            std::uniform_real_distribution<double> t(-10.0, 10.0);
            std::uniform_real_distribution<float> a(-3.14f, 3.14f);
            float3 axis{ float(t(rng)), float(t(rng)), float(t(rng)) };
            if (length(axis) < 1e-3f) {
                axis = float3{ 0, 1, 0 };
            }
            mat4 m{ mat4f::rotation(a(rng), normalize(axis)) };
            m[3] = double4{ t(rng), t(rng), t(rng), 1.0 };
            return m;
        };

        auto setLocal = [&](Entity const e, mat4 const& m) {
            auto const ci = tcm.getInstance(e);
            if (chance(0.5)) {
                tcm.setTransform(ci, m);
            } else {
                tcm.setTransform(ci, mat4f(m));
            }
        };

        // Returns whether `a` is `n` or one of its ancestors.
        auto isAncestorOrSelf = [&tcm](Entity const a, Entity const n) {
            for (Entity e = n; !e.isNull(); e = tcm.getParent(tcm.getInstance(e))) {
                if (e == a) {
                    return true;
                }
            }
            return false;
        };

        auto checkWorldTransforms = [&]() {
            for (Entity const e : nodes) {
                auto const ci = tcm.getInstance(e);
                ASSERT_TRUE(ci.isValid());
                mat4 expected = tcm.getTransformAccurate(ci);
                for (Entity p = tcm.getParent(ci); !p.isNull(); p = tcm.getParent(tcm.getInstance(p))) {
                    expected = tcm.getTransformAccurate(tcm.getInstance(p)) * expected;
                }
                mat4 const actual = accurate ?
                        tcm.getWorldTransformAccurate(ci) : mat4(tcm.getWorldTransform(ci));
                for (size_t c = 0; c < 4; ++c) {
                    for (size_t r = 0; r < 4; ++r) {
                        double const tolerance =
                                accurate ? 1e-3 : 1e-4 * (1.0 + std::abs(expected[c][r]));
                        ASSERT_NEAR(actual[c][r], expected[c][r], tolerance)
                                << "column=" << c << " row=" << r;
                    }
                }
            }
        };

        // Once defragmentation completes: roots occupy the first slots, every child comes after
        // its parent, and siblings are contiguous.
        auto checkBfsLayout = [&]() {
            uint32_t rootCount = 0;
            for (Entity const e : nodes) {
                rootCount += tcm.getParent(tcm.getInstance(e)).isNull() ? 1u : 0u;
            }
            for (Entity const e : nodes) {
                auto const ci = tcm.getInstance(e);
                Entity const p = tcm.getParent(ci);
                if (p.isNull()) {
                    ASSERT_LE(uint32_t(ci), rootCount);
                } else {
                    ASSERT_LT(uint32_t(tcm.getInstance(p)), uint32_t(ci));
                }
                uint32_t prevChild = 0;
                for (auto const child : tcm.getChildrenRange(ci)) {
                    if (prevChild) {
                        ASSERT_EQ(uint32_t(child), prevChild + 1u);
                    }
                    prevChild = uint32_t(child);
                }
            }
        };

        for (size_t op = 0; op < kOpCount; ++op) {
            size_t const kind = uniform(100);
            if (nodes.empty() || (kind < 25 && nodes.size() < kMaxNodes)) {
                Entity const e = em.create();
                TransformManager::Instance parent{};
                if (!nodes.empty() && chance(0.7)) {
                    parent = tcm.getInstance(nodes[uniform(nodes.size())]);
                }
                mat4 const local = randomLocal();
                if (chance(0.5)) {
                    tcm.create(e, parent, local);
                } else {
                    tcm.create(e, parent, mat4f(local));
                }
                nodes.push_back(e);
            } else if (kind < 40) {
                Entity const n = nodes[uniform(nodes.size())];
                Entity const p = chance(0.2) ? Entity{} : nodes[uniform(nodes.size())];
                if (p.isNull()) {
                    tcm.setParent(tcm.getInstance(n), {});
                } else if (!isAncestorOrSelf(n, p)) {
                    tcm.setParent(tcm.getInstance(n), tcm.getInstance(p));
                }
            } else if (kind < 50) {
                // Destroy 1 to 3 nodes in a single batch; their children are orphaned.
                size_t const count = std::min(nodes.size(), 1 + uniform(3));
                std::vector<Entity> batch;
                for (size_t k = 0; k < count; ++k) {
                    size_t const index = uniform(nodes.size());
                    batch.push_back(nodes[index]);
                    nodes.erase(nodes.begin() + std::ptrdiff_t(index));
                }
                tcm.destroyComponents(batch.data(), batch.size());
                for (Entity const e : batch) {
                    em.destroy(e);
                }
            } else if (kind < 80) {
                setLocal(nodes[uniform(nodes.size())], randomLocal());
            } else if (kind < 90) {
                tcm.defragment(1 + uniform(8));
            } else {
                tcm.gc();
            }

            checkWorldTransforms();
            if (HasFatalFailure()) {
                return;
            }

            if ((op + 1) % 50 == 0) {
                for (size_t k = 0; k < 16; ++k) {
                    tcm.defragment(64);
                }
                checkBfsLayout();
                if (HasFatalFailure()) {
                    return;
                }
                // Transform updates alone keep the defragmented layout, so these exercise the
                // contiguous level-slice fast path in transformChildren().
                for (size_t k = 0; k < 4 && !nodes.empty(); ++k) {
                    setLocal(nodes[uniform(nodes.size())], randomLocal());
                    checkWorldTransforms();
                    if (HasFatalFailure()) {
                        return;
                    }
                }
            }
        }

        tcm.destroyComponents(nodes.data(), nodes.size());
        for (Entity const e : nodes) {
            em.destroy(e);
        }
    }
}

TEST(FilamentTest, UniformInterfaceBlock) {

    BufferInterfaceBlock::Builder b;

    b.name("TestUniformInterfaceBlock");
    b.add({
            { "a_float_0",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_1",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_2",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_3",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_vec4_0",   0, BufferInterfaceBlock::Type::FLOAT4 },
            { "a_float_4",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_5",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_6",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_vec3_0",   0, BufferInterfaceBlock::Type::FLOAT3 },
            { "a_float_7",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_float[3]", 3, BufferInterfaceBlock::Type::FLOAT },
            { "a_float_8",  0, BufferInterfaceBlock::Type::FLOAT },
            { "a_mat3_0",   0, BufferInterfaceBlock::Type::MAT3 },
            { "a_mat4_0",   0, BufferInterfaceBlock::Type::MAT4 },
            { "a_mat3[3]",  3, BufferInterfaceBlock::Type::MAT3 }
        });


    BufferInterfaceBlock ib(b.build());
    auto const& info = ib.getFieldInfoList();

    // test that 4 floats are packed together
    EXPECT_EQ(0, info[0].offset);
    EXPECT_EQ(1, info[1].offset);
    EXPECT_EQ(2, info[2].offset);
    EXPECT_EQ(3, info[3].offset);

    // test the double4 is where it should be
    EXPECT_EQ(4, info[4].offset);

    // check 3 following floats are packed right after the double4
    EXPECT_EQ(8, info[5].offset);
    EXPECT_EQ(9, info[6].offset);
    EXPECT_EQ(10, info[7].offset);

    // check that the following double3 is aligned to the next double4 boundary
    EXPECT_EQ(12, info[8].offset);

    // check that the following float is just behind the double3
    EXPECT_EQ(15, info[9].offset);

    // check that arrays are aligned on double4 and have a stride of double4
    EXPECT_EQ(16, info[10].offset);
    EXPECT_EQ(4, info[10].stride);
    EXPECT_EQ(3, info[10].size);

    // check the base offset of the member following the array is rounded up to the next multiple of the base alignment.
    EXPECT_EQ(28, info[11].offset);

    // check mat3 alignment is double4
    EXPECT_EQ(32, info[12].offset);
    EXPECT_EQ(12, info[12].stride);

    // check following mat4 is 3*double4 away
    EXPECT_EQ(44, info[13].offset);
    EXPECT_EQ(16, info[13].stride);

    // arrays of matrices
    EXPECT_EQ(60, info[14].offset);
    EXPECT_EQ(12, info[14].stride);
    EXPECT_EQ(3, info[14].size);
}

TEST(FilamentTest, UniformBuffer) {

    struct ubo {
                    float   f0;
                    float   f1;
                    float   f2;
                    float   f3;
        alignas(16) float4 v0;
                    float   f4;
                    float   f5;
                    float   f6;
        alignas(16) float3 v1;     // double3 are aligned to 4 floats
                    float   f7;
                    struct {
                        alignas(16) float v;    // arrays entries are always aligned to 4 floats
                    } u[3];
                    float   f8;
        alignas(16) float4 m0[3];  // mat3 are like vec4f[3]
        alignas(16) mat4f   m1;
    };

    auto CHECK = [](ubo const* data) {
        EXPECT_EQ(1.0f, data->f0);
        EXPECT_EQ(3.0f, data->f1);
        EXPECT_EQ(5.0f, data->f2);
        EXPECT_EQ(7.0f, data->f3);
        EXPECT_EQ((float4{ -1.1f, -1.2f, 3.14f, sqrtf(2)}), data->v0);
        EXPECT_EQ(11.0f, data->f4);
        EXPECT_EQ(13.0f, data->f5);
        EXPECT_EQ(17.0f, data->f6);
        EXPECT_EQ((float3{ 1, 2, 3}), data->v1);
        EXPECT_EQ(19.0f, data->f7);
        EXPECT_EQ(-3.0f, data->u[0].v);
        EXPECT_EQ(-5.0f, data->u[1].v);
        EXPECT_EQ(-7.0f, data->u[2].v);
        EXPECT_EQ(23.0f, data->f8);
        EXPECT_EQ((float3{ 10, 20, 30 }), data->m0[0].xyz);
        EXPECT_EQ((float3{ 40, 50, 60 }), data->m0[1].xyz);
        EXPECT_EQ((float3{ 70, 80, 90 }), data->m0[2].xyz);
        EXPECT_EQ((mat4f{100, 200, 300, 0, 400, 500, 600, 0, 700, 800, 900, 0, 0, 0, 0, 1}), data->m1);
    };

    auto CHECK2 = [](auto const& info) {
        EXPECT_EQ(offsetof(ubo, f0)/4, info[0].offset);
        EXPECT_EQ(offsetof(ubo, f1)/4, info[1].offset);
        EXPECT_EQ(offsetof(ubo, f2)/4, info[2].offset);
        EXPECT_EQ(offsetof(ubo, f3)/4, info[3].offset);
        EXPECT_EQ(offsetof(ubo, v0)/4, info[4].offset);
        EXPECT_EQ(offsetof(ubo, f4)/4, info[5].offset);
        EXPECT_EQ(offsetof(ubo, f5)/4, info[6].offset);
        EXPECT_EQ(offsetof(ubo, f6)/4, info[7].offset);
        EXPECT_EQ(offsetof(ubo, v1)/4, info[8].offset);
        EXPECT_EQ(offsetof(ubo, f7)/4, info[9].offset);
        EXPECT_EQ(offsetof(ubo,  u)/4, info[10].offset);
        EXPECT_EQ(offsetof(ubo, f8)/4, info[11].offset);
        EXPECT_EQ(offsetof(ubo, m0)/4, info[12].offset);
        EXPECT_EQ(offsetof(ubo, m1)/4, info[13].offset);
    };

    BufferInterfaceBlock::Builder b;
    b.name("TestUniformBuffer");
    b.add({
        { "a_float_0", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_1", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_2", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_3", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_vec4_0",  0, BufferInterfaceBlock::Type::FLOAT4 },
        { "a_float_4", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_5", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_6", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_vec3_0",  0, BufferInterfaceBlock::Type::FLOAT3 },
        { "a_float_7", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_float[3]",3, BufferInterfaceBlock::Type::FLOAT },
        { "a_float_8", 0, BufferInterfaceBlock::Type::FLOAT },
        { "a_mat3_0",  0, BufferInterfaceBlock::Type::MAT3 },
        { "a_mat4_0",  0, BufferInterfaceBlock::Type::MAT4 },
    });
    BufferInterfaceBlock const ib(b.build());

    CHECK2(ib.getFieldInfoList());

    EXPECT_EQ(sizeof(ubo), ib.getSize());

    UniformBuffer buffer(sizeof(ubo));
    ubo const* data = static_cast<ubo const*>(buffer.getBuffer());

    buffer.setUniform(offsetof(ubo, f0), 1.0f);
    buffer.setUniform(offsetof(ubo, f1), 3.0f);
    buffer.setUniform(offsetof(ubo, f2), 5.0f);
    buffer.setUniform(offsetof(ubo, f3), 7.0f);
    buffer.setUniform(offsetof(ubo, v0), float4{ -1.1f, -1.2f, 3.14f, sqrtf(2) });
    buffer.setUniform(offsetof(ubo, f4), 11.0f);
    buffer.setUniform(offsetof(ubo, f5), 13.0f);
    buffer.setUniform(offsetof(ubo, f6), 17.0f);
    buffer.setUniform(offsetof(ubo, v1), float3{ 1, 2, 3 });
    buffer.setUniform(offsetof(ubo, f7), 19.0f);
    buffer.setUniform(offsetof(ubo, u[0].v), -3.0f);
    buffer.setUniform(offsetof(ubo, u[1].v), -5.0f);
    buffer.setUniform(offsetof(ubo, u[2].v), -7.0f);
    buffer.setUniform(offsetof(ubo, f8), 23.0f);
    buffer.setUniform(offsetof(ubo, m0), mat3f{10,20,30, 40,50,60, 70,80,90 });
    buffer.setUniform(offsetof(ubo, m1), mat4f{100,200,300,0, 400,500,600,0, 700,800,900,0, 0,0,0,1 });

    CHECK(data);
    EXPECT_EQ((mat3f{ 10, 20, 30, 40, 50, 60, 70, 80, 90 }),
            buffer.getUniform<mat3f>(offsetof(ubo, m0)));

    UniformBuffer copy(sizeof(ubo));
    copy.setUniforms(buffer);
    CHECK(static_cast<ubo const*>(buffer.getBuffer()));
    CHECK(static_cast<ubo const*>(copy.getBuffer()));

    UniformBuffer moved(std::move(copy));
    CHECK(static_cast<ubo const*>(moved.getBuffer()));

    UniformBuffer copyAssigned(sizeof(ubo));
    copyAssigned.setUniforms(buffer);
    CHECK(static_cast<ubo const*>(copyAssigned.getBuffer()));

    UniformBuffer moveAssigned(16);
    moveAssigned = std::move(copyAssigned);
    CHECK(static_cast<ubo const*>(moveAssigned.getBuffer()));
}

TEST(FilamentTest, UniformBufferSize1) {
    BufferInterfaceBlock::Builder b;
    b.name("UniformBufferSize1");
    b.add({
            { "f4a", 0, BufferInterfaceBlock::Type::FLOAT4 }, // offset = 0
            { "f4b", 0, BufferInterfaceBlock::Type::FLOAT4 }, // offset = 16
            { "f1a", 0, BufferInterfaceBlock::Type::FLOAT },  // offset = 32
            { "f1b", 0, BufferInterfaceBlock::Type::FLOAT },  // offset = 36
    });
    BufferInterfaceBlock uib(b.build());
    EXPECT_EQ(48u, uib.getSize());
    UniformBuffer buffer(uib.getSize());
    buffer.clean();
    EXPECT_FALSE(buffer.isDirty());

    float4 f4(1.0f, 2.0f, 3.0f, 4.0f);
    ssize_t f4_offset = uib.getFieldOffset("f4a", 0);
    EXPECT_EQ(0, f4_offset);
    buffer.setUniformArray(f4_offset, &f4, 1);

    float f1(5.0f);
    ssize_t f1_offset = uib.getFieldOffset("f1b", 0);
    EXPECT_EQ(36, f1_offset);
    buffer.setUniformArray(f1_offset, &f1, 1);

    EXPECT_TRUE(buffer.isDirty());
    EXPECT_EQ(f4, buffer.getUniform<float4>(f4_offset));
    EXPECT_EQ(f1, buffer.getUniform<float>(f1_offset));

    buffer.clean();
    EXPECT_FALSE(buffer.isDirty());
    buffer.invalidate();
    EXPECT_TRUE(buffer.isDirty());
}

TEST(FilamentTest, UniformBufferSize2) {
    BufferInterfaceBlock::Builder b;
    b.name("UniformBufferSize2");
    b.add({
            { "f4a", 0, BufferInterfaceBlock::Type::FLOAT4 }, // offset = 0
            { "f4b", 0, BufferInterfaceBlock::Type::FLOAT4 }, // offset = 16
            { "f1a", 0, BufferInterfaceBlock::Type::FLOAT },  // offset = 32
            { "f2a", 0, BufferInterfaceBlock::Type::FLOAT2 }, // offset = 40 (8-byte aligned)
    });
    BufferInterfaceBlock uib(b.build());
    EXPECT_EQ(48u, uib.getSize());
    UniformBuffer buffer(uib.getSize());
    buffer.clean();
    EXPECT_FALSE(buffer.isDirty());

    float4 f4(1.0f, 2.0f, 3.0f, 4.0f);
    ssize_t f4_offset = uib.getFieldOffset("f4a", 0);
    EXPECT_EQ(0, f4_offset);
    buffer.setUniformArray(f4_offset, &f4, 1);

    float2 f2(5.0f, 6.0f);
    ssize_t f2_offset = uib.getFieldOffset("f2a", 0);
    EXPECT_EQ(40, f2_offset);
    buffer.setUniformArray(f2_offset, &f2, 1);

    EXPECT_TRUE(buffer.isDirty());
    EXPECT_EQ(f4, buffer.getUniform<float4>(f4_offset));
    EXPECT_EQ(f2, buffer.getUniform<float2>(f2_offset));

    buffer.clean();
    EXPECT_FALSE(buffer.isDirty());
    buffer.invalidate();
    EXPECT_TRUE(buffer.isDirty());
}

TEST(FilamentTest, BufferInterfaceBlockRejectsOffsetWrap) {
    // 3-field wrap layout: 4000 MAT4s (64000 words) + 1 FLOAT + 100 MAT4s (wraps uint16_t to 68).
    auto buildWrappedUib = []() {
        BufferInterfaceBlock::Builder b;
        b.name("WrappedUib");
        b.add({
                { "pad", 4000, BufferInterfaceBlock::Type::MAT4 },
                { "_maskThreshold", 0, BufferInterfaceBlock::Type::FLOAT },
                { "wrap", 100, BufferInterfaceBlock::Type::MAT4 },
        });
        b.build();
    };
    // Single-field 32-bit multiplication wrap (16 * 0x10000000 == 0 mod 2^32).
    auto buildMulOverflowUib = []() {
        BufferInterfaceBlock::Builder b;
        b.name("MulOverflowUib");
        b.add({
                { "huge", 0x10000000u, BufferInterfaceBlock::Type::MAT4 },
        });
        b.build();
    };
#if GTEST_HAS_EXCEPTIONS
    EXPECT_THROW(buildWrappedUib(), utils::PostconditionPanic);
    EXPECT_THROW(buildMulOverflowUib(), utils::PostconditionPanic);
#else
    EXPECT_DEATH(buildWrappedUib(), "exceeds maximum supported size");
    EXPECT_DEATH(buildMulOverflowUib(), "exceeds maximum supported size");
#endif

    BufferInterfaceBlock::Builder wrappedBuilder;
    wrappedBuilder.name("WrappedUib");
    wrappedBuilder.add({
            { "pad", 4000, BufferInterfaceBlock::Type::MAT4 },
            { "_maskThreshold", 0, BufferInterfaceBlock::Type::FLOAT },
            { "wrap", 100, BufferInterfaceBlock::Type::MAT4 },
    });
    BufferInterfaceBlock out;
    BufferInterfaceBlock::Builder validBuilder;
    validBuilder.name("ValidUib");
    validBuilder.add({{ "x", 0, BufferInterfaceBlock::Type::FLOAT }});
    EXPECT_TRUE(validBuilder.tryBuild(&out));
    EXPECT_EQ(out.getName(), "ValidUib");
    EXPECT_TRUE(out.hasField("x"));
    EXPECT_EQ(out.getFieldOffset("x", 0), 0);

    EXPECT_FALSE(wrappedBuilder.tryBuild(&out));
    EXPECT_EQ(out.getName(), "ValidUib");
    EXPECT_TRUE(out.hasField("x"));
    EXPECT_EQ(out.getFieldOffset("x", 0), 0);

    // Pre-field alignment padding pushes offset from 65533 to 65536 (> UINT16_MAX).
    BufferInterfaceBlock::Builder paddingOverflowBuilder;
    paddingOverflowBuilder.name("PaddingOverflowUib");
    paddingOverflowBuilder.add({
            { "a", 16383, BufferInterfaceBlock::Type::FLOAT4 },
            { "b", 0, BufferInterfaceBlock::Type::FLOAT },
            { "c", 0, BufferInterfaceBlock::Type::FLOAT4 },
    });
    EXPECT_FALSE(paddingOverflowBuilder.tryBuild(&out));

    // Variable-size array not last, variable-size array on UNIFORM, and std430 on UNIFORM.
    {
        BufferInterfaceBlock::Builder b;
        b.target(BufferInterfaceBlock::Target::SSBO)
                .addVariableSizedArray({ "v", 0, BufferInterfaceBlock::Type::FLOAT })
                .add({{ "after", 0, BufferInterfaceBlock::Type::FLOAT }});
        EXPECT_FALSE(b.tryBuild(&out));
    }
    {
        BufferInterfaceBlock::Builder b;
        b.addVariableSizedArray({ "v", 0, BufferInterfaceBlock::Type::FLOAT });
        EXPECT_FALSE(b.tryBuild(&out));
    }
    {
        BufferInterfaceBlock::Builder b;
        b.alignment(BufferInterfaceBlock::Alignment::std430)
                .add({{ "x", 0, BufferInterfaceBlock::Type::FLOAT }});
        EXPECT_FALSE(b.tryBuild(&out));
    }
    EXPECT_EQ(out.getName(), "ValidUib");
}

TEST(FilamentTest, ChunkUniformInterfaceBlockUnflattenValidation) {
    auto makeUibChunk = [](uint64_t numFields, uint64_t fieldSize, uint8_t fieldType,
                                uint8_t fieldPrecision) {
        std::vector<uint8_t> bytes;
        auto appendBytes = [&](const void* p, size_t n) {
            auto const* b = static_cast<uint8_t const*>(p);
            bytes.insert(bytes.end(), b, b + n);
        };
        const char blockName[] = "TestBlock";
        appendBytes(blockName, sizeof(blockName));
        appendBytes(&numFields, sizeof(numFields));
        for (uint64_t i = 0; i < numFields; ++i) {
            const char fieldName[] = "f";
            appendBytes(fieldName, sizeof(fieldName));
            appendBytes(&fieldSize, sizeof(fieldSize));
            appendBytes(&fieldType, sizeof(fieldType));
            appendBytes(&fieldPrecision, sizeof(fieldPrecision));
            uint8_t assocSampler = 0;
            appendBytes(&assocSampler, sizeof(assocSampler));
        }
        return bytes;
    };

    BufferInterfaceBlock uib;
    // Valid chunk succeeds.
    {
        auto buf = makeUibChunk(1, 0, uint8_t(BufferInterfaceBlock::Type::FLOAT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_TRUE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // fieldSize up to UINT16_MAX / 4 fits; one more is rejected.
    {
        auto buf = makeUibChunk(1, UINT16_MAX / 4, uint8_t(BufferInterfaceBlock::Type::FLOAT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_TRUE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    {
        auto buf = makeUibChunk(1, UINT16_MAX / 4 + 1, uint8_t(BufferInterfaceBlock::Type::FLOAT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // numFields up to UINT16_MAX fits; one more is rejected.
    {
        auto buf = makeUibChunk(UINT16_MAX, 0, uint8_t(BufferInterfaceBlock::Type::FLOAT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_TRUE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    {
        auto buf = makeUibChunk(UINT16_MAX + 1, 0, uint8_t(BufferInterfaceBlock::Type::FLOAT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // Invalid fieldType (Type::STRUCT or out-of-range) is rejected.
    {
        auto buf = makeUibChunk(1, 0, uint8_t(BufferInterfaceBlock::Type::STRUCT),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    {
        auto buf = makeUibChunk(1, 0, 0xFF,
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // Invalid fieldPrecision is rejected.
    {
        auto buf = makeUibChunk(1, 0, uint8_t(BufferInterfaceBlock::Type::FLOAT), 0xFF);
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // MAT4[4095] fits in uint16_t words, MAT4[4096] overflows.
    {
        auto buf = makeUibChunk(1, 4095, uint8_t(BufferInterfaceBlock::Type::MAT4),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_TRUE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    {
        auto buf = makeUibChunk(1, 4096, uint8_t(BufferInterfaceBlock::Type::MAT4),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // MAT3[5462] overflows uint16_t words despite passing the per-field cap.
    {
        auto buf = makeUibChunk(1, 5462, uint8_t(BufferInterfaceBlock::Type::MAT3),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
    // Multiple fields whose individual sizes fit still fail when combined size overflows.
    {
        auto buf = makeUibChunk(2, 10000, uint8_t(BufferInterfaceBlock::Type::FLOAT4),
                uint8_t(BufferInterfaceBlock::Precision::DEFAULT));
        filaflat::Unflattener unflattener(buf.data(), buf.data() + buf.size());
        EXPECT_FALSE(ChunkUniformInterfaceBlock::unflatten(unflattener, &uib));
    }
}

TEST(FilamentTest, BoxCulling) {
    Frustum frustum(mat4f::frustum(-1, 1, -1, 1, 1, 100));

    // a cube centered in 0 of size 1
    Box box = { 0, 0.5f };

    // box fully inside
    EXPECT_TRUE( frustum.intersects(box.translateTo({ 0,  0, -10})) );

    // box clipped by the near or far plane
    EXPECT_TRUE( frustum.intersects(box.translateTo({ 0,  0,   -1})) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({ 0,  0, -100})) );

    // box clipped by one or several planes of the frustum for any z, but still visible
    EXPECT_TRUE( frustum.intersects(box.translateTo({ -10,   0, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({  10,   0, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({   0, -10, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({   0,  10, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({ -10, -10, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({  10,  10, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({  10, -10, -10 })) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({ -10,  10, -10 })) );

    // box outside frustum planes
    EXPECT_FALSE( frustum.intersects(box.translateTo({ 0,     0,    0})) );
    EXPECT_FALSE( frustum.intersects(box.translateTo({ 0,     0, -101})) );
    EXPECT_FALSE( frustum.intersects(box.translateTo({-1.51,  0, -0.5})) );

    // slightly inside the frustum
    EXPECT_TRUE( frustum.intersects(box.translateTo({-1.49,  0, -0.5})) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({-100,   0, -100})) );

    // expected false classification (the box is not visible, but its classified as visible)
    EXPECT_TRUE( frustum.intersects(box.translateTo({-100.51, 0, -100})) );
    EXPECT_TRUE( frustum.intersects(box.translateTo({-100.99, 0, -100})) );
    EXPECT_FALSE(frustum.intersects(box.translateTo({-101.01, 0, -100})) ); // good again

    // A box that entirely contain the frustum
    EXPECT_TRUE( frustum.intersects( { 0, 200 }) );
}

TEST(FilamentTest, SphereCulling) {
    Frustum frustum(mat4f::frustum(-1, 1, -1, 1, 1, 100));

    // a sphere centered in 0 of size 1
    float4 sphere = { 0, 0, 0, 0.5f };

    // sphere fully inside
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 0, 0, -10, 0}) );

    // sphere clipped by the near or far plane
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 0, 0, -1, 0}) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 0, 0, -100, 0}) );

    // sphere clipped by one or several planes of the frustum for any z, but still visible
    EXPECT_TRUE( frustum.intersects(sphere + float4{ -10, 0, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 10, 0, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 0, -10, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 0, 10, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ -10, -10, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 10, 10, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ 10, -10, -10, 0 }) );
    EXPECT_TRUE( frustum.intersects(sphere + float4{ -10, 10, -10, 0 }) );

    // sphere outside frustum planes
    EXPECT_FALSE( frustum.intersects(sphere + float4{ 0, 0, 0, 0}) );
    EXPECT_FALSE( frustum.intersects(sphere + float4{ 0, 0, -101, 0}) );
    EXPECT_FALSE( frustum.intersects(sphere + float4{ -1.51, 0, -0.5, 0}) );

    // slightly inside the frustum
    EXPECT_TRUE( frustum.intersects(sphere + float4{ -100, 0, -100, 0}) );

    // A sphere that entirely contains the frustum
    EXPECT_TRUE(frustum.intersects(float4{ 0, 0, 0, 200 }));
}

static void makeTwelvePlanes(Frustum const& frustum, float3 slabMin, float3 slabMax,
        float4 planes[12]) {
    frustum.getNormalizedPlanes(planes);
    planes[6]  = { -1,  0,  0,  slabMin.x };
    planes[7]  = {  1,  0,  0, -slabMax.x };
    planes[8]  = {  0, -1,  0,  slabMin.y };
    planes[9]  = {  0,  1,  0, -slabMax.y };
    planes[10] = {  0,  0, -1,  slabMin.z };
    planes[11] = {  0,  0,  1, -slabMax.z };
}

static bool referenceVisible12(float4 const* planes, float3 const c, float3 const e) {
    for (size_t j = 0; j < 12; j++) {
        bool allCornersOutside = true;
        for (int corner = 0; corner < 8; corner++) {
            float3 const p = {
                    c.x + ((corner & 1) ? e.x : -e.x),
                    c.y + ((corner & 2) ? e.y : -e.y),
                    c.z + ((corner & 4) ? e.z : -e.z) };
            if (planes[j].x * p.x + planes[j].y * p.y + planes[j].z * p.z + planes[j].w < 0.0f) {
                allCornersOutside = false;
                break;
            }
        }
        if (allCornersOutside) {
            return false;
        }
    }
    return true;
}

static float referenceMargin12(float4 const* planes, float3 const c, float3 const e) {
    float smallest = std::numeric_limits<float>::max();
    for (size_t j = 0; j < 12; j++) {
        float const d = planes[j].x * c.x + planes[j].y * c.y + planes[j].z * c.z + planes[j].w -
                        (std::abs(planes[j].x) * e.x + std::abs(planes[j].y) * e.y +
                                std::abs(planes[j].z) * e.z);
        smallest = std::min(smallest, std::abs(d));
    }
    return smallest;
}

TEST(FilamentTest, BoxCulling12Planes) {
    Frustum const frustum(mat4f::frustum(-1, 1, -1, 1, 1, 100));

    // The slab clips the frustum to -5 < x < 5, -5 < y < 5, -50 < z < -2.
    float4 planes[12];
    makeTwelvePlanes(frustum, { -5, -5, -50 }, { 5, 5, -2 }, planes);

    // Culler reads and writes round(count) elements; COUNT already is a multiple of MODULO.
    constexpr size_t COUNT = 8;
    ASSERT_EQ(Culler::round(COUNT), COUNT);

    float cx[COUNT] = {}, cy[COUNT] = {}, cz[COUNT] = {};
    float ex[COUNT] = {}, ey[COUNT] = {}, ez[COUNT] = {};
    Culler::result_type results[COUNT] = {};

    auto const setBox = [&](size_t const i, float3 const c, float3 const e) {
        cx[i] = c.x; cy[i] = c.y; cz[i] = c.z;
        ex[i] = e.x; ey[i] = e.y; ez[i] = e.z;
    };

    // 0: well inside both the frustum and the slab
    setBox(0, { 0, 0, -10 }, { 0.5f, 0.5f, 0.5f });
    // 1: inside the frustum but beyond the slab's far plane
    setBox(1, { 0, 0, -80 }, { 0.5f, 0.5f, 0.5f });
    // 2: inside the frustum but in front of the slab's near plane
    setBox(2, { 0, 0, -1.5f }, { 0.1f, 0.1f, 0.1f });
    // 3: inside the slab's z range but pushed out sideways past the slab's +x plane
    setBox(3, { 8, 0, -10 }, { 0.5f, 0.5f, 0.5f });
    // 4: straddles the slab's +x plane, so still visible
    setBox(4, { 5, 0, -10 }, { 1.0f, 1.0f, 1.0f });
    // 5: behind the camera, rejected by the frustum rather than the slab
    setBox(5, { 0, 0, 10 }, { 0.5f, 0.5f, 0.5f });
    // 6: large enough to enclose the whole clipped volume
    setBox(6, { 0, 0, -10 }, { 500, 500, 500 });
    // 7: outside the frustum's left plane for its depth
    setBox(7, { -40, 0, -10 }, { 0.5f, 0.5f, 0.5f });

    Culler::Test::intersects(results, planes, cx, cy, cz, ex, ey, ez, COUNT);

    EXPECT_TRUE(results[0] & 1u)  << "box fully inside the clipped volume";
    EXPECT_FALSE(results[1] & 1u) << "box beyond the slab far plane";
    EXPECT_FALSE(results[2] & 1u) << "box in front of the slab near plane";
    EXPECT_FALSE(results[3] & 1u) << "box past the slab +x plane";
    EXPECT_TRUE(results[4] & 1u)  << "box straddling the slab +x plane";
    EXPECT_FALSE(results[5] & 1u) << "box behind the camera";
    EXPECT_TRUE(results[6] & 1u)  << "box enclosing the clipped volume";
    EXPECT_FALSE(results[7] & 1u) << "box outside the frustum left plane";

    // Every result must agree with the independent corner-based reference.
    for (size_t i = 0; i < COUNT; i++) {
        EXPECT_EQ(bool(results[i] & 1u),
                referenceVisible12(planes, { cx[i], cy[i], cz[i] }, { ex[i], ey[i], ez[i] }))
                << "box " << i;
    }
}

TEST(FilamentTest, BoxCulling12PlanesMatchesReference) {
    Frustum const frustum(mat4f::frustum(-1, 1, -1, 1, 1, 100));
    float4 planes[12];
    makeTwelvePlanes(frustum, { -20, -20, -60 }, { 20, 20, -3 }, planes);

    // Not a multiple of MODULO: the kernel rounds up, so the buffers must hold ROUNDED elements.
    constexpr size_t COUNT = 1021;
    size_t const ROUNDED = Culler::round(COUNT);
    ASSERT_GT(ROUNDED, COUNT);

    std::vector<float> cx(ROUNDED), cy(ROUNDED), cz(ROUNDED);
    std::vector<float> ex(ROUNDED), ey(ROUNDED), ez(ROUNDED);
    std::vector<Culler::result_type> results(ROUNDED, 0);

    std::default_random_engine gen(42); // NOLINT
    std::uniform_real_distribution<float> position(-40.0f, 40.0f);
    std::uniform_real_distribution<float> depth(-80.0f, 5.0f);
    std::uniform_real_distribution<float> size(0.05f, 12.0f);
    for (size_t i = 0; i < ROUNDED; i++) {
        cx[i] = position(gen); cy[i] = position(gen); cz[i] = depth(gen);
        ex[i] = size(gen);     ey[i] = size(gen);     ez[i] = size(gen);
    }

    Culler::Test::intersects(results.data(), planes, cx.data(), cy.data(), cz.data(), ex.data(),
            ey.data(), ez.data(), COUNT);

    // Boxes within a few ULP of a plane can legitimately classify differently; skip them, but
    // assert they stay rare enough to not mask a regression.
    constexpr float EPSILON = 1e-3f;
    size_t skipped = 0;
    size_t visible = 0;
    for (size_t i = 0; i < COUNT; i++) {
        float3 const c = { cx[i], cy[i], cz[i] };
        float3 const e = { ex[i], ey[i], ez[i] };
        if (referenceMargin12(planes, c, e) < EPSILON) {
            skipped++;
            continue;
        }
        ASSERT_EQ(bool(results[i] & 1u), referenceVisible12(planes, c, e))
                << "box " << i << " at (" << c.x << ", " << c.y << ", " << c.z << ")";
        visible += bool(results[i] & 1u);
    }

    EXPECT_LT(skipped, COUNT / 100) << "too many boxes skipped as near-boundary";
    // Guards against a degenerate data set that would make the comparison above vacuous.
    EXPECT_GT(visible, 0u);
    EXPECT_LT(visible, COUNT - skipped);
}

TEST(FilamentTest, BoxCulling12PlanesBitHandling) {
    Frustum const frustum(mat4f::frustum(-1, 1, -1, 1, 1, 100));
    float4 planes[12];
    makeTwelvePlanes(frustum, { -5, -5, -50 }, { 5, 5, -2 }, planes);

    constexpr size_t COUNT = 16;
    float cx[COUNT] = {}, cy[COUNT] = {}, cz[COUNT] = {};
    float ex[COUNT] = {}, ey[COUNT] = {}, ez[COUNT] = {};

    // Alternate visible and culled boxes so both branches of the bit update are exercised.
    for (size_t i = 0; i < COUNT; i++) {
        cz[i] = (i & 1u) ? -10.0f : -80.0f;
        ex[i] = ey[i] = ez[i] = 0.5f;
    }

    for (size_t bit = 0; bit < 8; bit++) {
        // Seed with the complement of the bit under test, so a kernel that never writes the bit,
        // or writes it inverted, cannot pass.
        Culler::result_type const mask = Culler::result_type(1u << bit);
        Culler::result_type const other = Culler::result_type(~mask);
        std::vector<Culler::result_type> results(COUNT, other);

        Culler::intersects(results.data(), planes, cx, cy, cz, ex, ey, ez, COUNT, bit);

        for (size_t i = 0; i < COUNT; i++) {
            bool const expected =
                    referenceVisible12(planes, { cx[i], cy[i], cz[i] }, { ex[i], ey[i], ez[i] });
            EXPECT_EQ(bool(results[i] & mask), expected)
                    << "bit " << bit << ", box " << i;
            // Every other bit must survive untouched.
            EXPECT_EQ(results[i] & ~mask, other & ~mask)
                    << "bit " << bit << " leaked into other bits at box " << i;
        }
    }
}

// ------------------------------------------------------------------------------------------------
// Shadow caster volume: ShadowMapManager::findSilhouette()
// ------------------------------------------------------------------------------------------------

TEST(FilamentTest, ShadowCasterVolume) {
    // The volume must contain the camera frustum swept towards the light, otherwise a caster that
    // shadows the visible area could be culled, and must exclude what lies downstream of the
    // frustum, otherwise it doesn't cull anything. Degenerate light directions, parallel to a
    // frustum edge or plane, are included because the plane classification is ambiguous there.
    auto const view = [](float3 const eye, float3 const center, float3 const up) {
        return inverse(mat4f::lookAt(eye, center, up));
    };
    struct {
        char const* name;
        mat4f pv;
    } const cameras[] = {
            { "perspective 60deg 16:9",
                    mat4f::perspective(60.0f, 16.0f / 9.0f, 0.1f, 100.0f) *
                    view({ 1, 2, 3 }, { 10, 0, -5 }, { 0, 1, 0 }) },
            { "perspective 20deg rolled",
                    mat4f::perspective(20.0f, 1.0f, 1.0f, 500.0f) *
                    view({ -4, 10, 2 }, { 0, 0, 0 }, { 0.3f, 1, 0 }) },
            { "perspective 110deg 1:2",
                    mat4f::perspective(110.0f, 0.5f, 0.05f, 50.0f) *
                    view({ 0, 1, 0 }, { 0, 1, -1 }, { 0, 1, 0 }) },
            { "orthographic",
                    mat4f::ortho(-10.0f, 10.0f, -5.0f, 5.0f, 0.5f, 50.0f) *
                    view({ 3, 7, -2 }, { 0, 0, -20 }, { 0, 1, 0 }) },
    };

    std::default_random_engine gen(7); // NOLINT
    std::uniform_real_distribution<double> weight(0.0, 1.0);

    for (auto const& camera : cameras) {
        // Corners in the same order as ShadowMapManager: 0-3 on the far plane, 4-7 on the near
        // plane, bit 0 selects +x and bit 1 selects +y in clip space.
        mat4 const clipToWorld = inverse(mat4(camera.pv));
        std::array<double3, 8> corners;
        double3 centroid{};
        for (size_t i = 0; i < 8; i++) {
            double4 const p = clipToWorld * double4{
                    (i & 1u) ? 1.0 : -1.0, (i & 2u) ? 1.0 : -1.0, (i & 4u) ? -1.0 : 1.0, 1.0 };
            corners[i] = p.xyz / p.w;
            centroid += corners[i] / 8.0;
        }
        double diameter = 0.0;
        for (double3 const& a : corners) {
            for (double3 const& b : corners) {
                diameter = std::max(diameter, length(b - a));
            }
        }

        // Directions spread over the sphere, plus the degenerate ones.
        std::vector<double3> directions;
        constexpr size_t SPHERE_DIRECTION_COUNT = 256;
        for (size_t i = 0; i < SPHERE_DIRECTION_COUNT; i++) {
            double const y = 1.0 - 2.0 * (double(i) + 0.5) / double(SPHERE_DIRECTION_COUNT);
            double const r = std::sqrt(1.0 - y * y);
            double const phi = double(i) * d::PI * (3.0 - std::sqrt(5.0));
            directions.push_back({ std::cos(phi) * r, y, std::sin(phi) * r });
        }
        for (size_t a = 0; a < 8; a++) {
            for (size_t const b : { a ^ 1u, a ^ 2u, a ^ 4u }) {
                directions.push_back(normalize(corners[b] - corners[a])); // along each edge
            }
        }
        float4 frustumPlanes[6];
        Frustum(camera.pv).getNormalizedPlanes(frustumPlanes);
        for (float4 const& plane : frustumPlanes) {
            for (size_t a = 0; a < 8; a++) {
                double3 const t = cross(double3(plane.xyz), corners[a ^ 1u] - corners[a]);
                if (length(t) > 0.0) {
                    directions.push_back(normalize(t)); // within each frustum plane
                }
            }
        }

        for (size_t i = 0; i < directions.size(); i++) {
            double3 const lightDir = directions[i];
            auto const planes = ShadowMapManager::findSilhouette(camera.pv, float3(lightDir), 0.0f);
            auto const distance = [](float4 const& plane, double3 const& p) {
                return dot(double3(plane.xyz), p) + double(plane.w);
            };

            for (float4 const& plane : planes) {
                ASSERT_TRUE(std::isfinite(plane.x) && std::isfinite(plane.y) &&
                            std::isfinite(plane.z) && !std::isnan(plane.w))
                        << camera.name << ", direction " << i;
            }

            // Random points of the frustum, swept towards the light, must be inside every plane.
            for (size_t s = 0; s < 64; s++) {
                double3 p{};
                double total = 0.0;
                for (double3 const& c : corners) {
                    double const w = weight(gen);
                    p += c * w;
                    total += w;
                }
                p /= total;
                for (double const t : { 0.0, 1.0, 10.0, 100.0, 1000.0 }) {
                    double3 const q = p - lightDir * t;
                    for (float4 const& plane : planes) {
                        ASSERT_LE(distance(plane, q), 1e-4 * (1.0 + length(q)))
                                << camera.name << ", direction " << i << ", sweep " << t;
                    }
                }
            }

            // A point far downstream of the frustum can't shadow it and must be culled.
            double3 const downstream = centroid + lightDir * (10.0 * diameter);
            EXPECT_TRUE(std::any_of(planes.begin(), planes.end(), [&](float4 const& plane) {
                return distance(plane, downstream) > 0.0;
            })) << camera.name << ", direction " << i;
        }
    }
}

TEST(FilamentTest, ColorConversion) {
    // Linear to Gamma
    // 0.0 stays 0.0
    EXPECT_PRED2(vec3eq, (sRGBColor{0.0f, 0.0f, 0.0f}), Color::toSRGB<FAST>(LinearColor{0.0f}));
    // 1.0 stays 1.0
    EXPECT_PRED2(vec3eq, (sRGBColor{1.0f, 0.0f, 0.0f}), Color::toSRGB<FAST>({1.0f, 0.0f, 0.0f}));

    // 0.0 stays 0.0
    EXPECT_PRED2(vec3eq, (sRGBColor{0.0f, 0.0f, 0.0f}),
            Color::toSRGB<ACCURATE>(LinearColor{0.0f}));
    // 1.0 stays 1.0
    EXPECT_PRED2(vec3eq, (sRGBColor{1.0f, 0.0f, 0.0f}),
            Color::toSRGB<ACCURATE>({1.0f, 0.0f, 0.0f}));

    EXPECT_LT((sRGBColor{0.5f, 0.0f, 0.0f}.x), Color::toSRGB<FAST>({0.5f, 0.0f, 0.0f}).x);

    EXPECT_LT((sRGBColor{0.5f, 0.0f, 0.0f}.x), Color::toSRGB<ACCURATE>({0.5f, 0.0f, 0.0f}).x);

    // sRGB(0.5): 1.055 * 0.5^(1/2.4) - 0.055 = 0.735356983
    EXPECT_NEAR(0.735357f, Color::toSRGB<ACCURATE>({0.5f, 0.0f, 0.0f}).x, 1e-5f);
    EXPECT_NEAR(0.735357f, Color::toSRGB<FAST>({0.5f, 0.0f, 0.0f}).x, 1e-2f);
    // Linear regime (x <= 0.0031308): 12.92 * 0.001 = 0.01292
    EXPECT_NEAR(0.01292f, Color::toSRGB<ACCURATE>({0.001f, 0.0f, 0.0f}).x, 1e-6f);

    EXPECT_PRED1(isGray, Color::toSRGB<FAST>(LinearColor{0.5f}));
    EXPECT_PRED1(isGray, Color::toSRGB<ACCURATE>(LinearColor{0.5f}));

    // Gamma to Linear
    // 0.0 stays 0.0
    EXPECT_PRED2(vec3eq, (LinearColor{0.0f, 0.0f, 0.0f}), Color::toLinear<FAST>(sRGBColor{0.0f}));
    // 1.0 stays 1.0
    EXPECT_PRED2(vec3eq, (LinearColor{1.0f, 0.0f, 0.0f}), Color::toLinear<FAST>({1.0f, 0.0f, 0.0f}));

    // 0.0 stays 0.0
    EXPECT_PRED2(vec3eq, (LinearColor{0.0f, 0.0f, 0.0f}), Color::toLinear<ACCURATE>(sRGBColor{0.0f}));
    // 1.0 stays 1.0
    EXPECT_PRED2(vec3eq, (LinearColor{1.0f, 0.0f, 0.0f}), Color::toLinear<ACCURATE>({1.0f, 0.0f, 0.0f}));


    EXPECT_GT((LinearColor{0.5f, 0.0f, 0.0f}.x), Color::toLinear<FAST>({0.5f, 0.0f, 0.0f}).x);

    EXPECT_GT((LinearColor{0.5f, 0.0f, 0.0f}.x), Color::toLinear<ACCURATE>({0.5f, 0.0f, 0.0f}).x);

    // Linear(0.5): ((0.5 + 0.055) / 1.055)^2.4 = 0.21404114
    EXPECT_NEAR(0.2140411f, Color::toLinear<ACCURATE>({0.5f, 0.0f, 0.0f}).x, 1e-5f);
    EXPECT_NEAR(0.2140411f, Color::toLinear<FAST>({0.5f, 0.0f, 0.0f}).x, 1e-2f);
    // Linear regime (x <= 0.04045): 0.01292 / 12.92 = 0.001
    EXPECT_NEAR(0.001f, Color::toLinear<ACCURATE>({0.01292f, 0.0f, 0.0f}).x, 1e-6f);

    // Round-trip accuracy
    LinearColor const orig{ 0.1f, 0.5f, 0.8f };
    LinearColor const roundTrip = Color::toLinear<ACCURATE>(Color::toSRGB<ACCURATE>(orig));
    EXPECT_NEAR(orig.r, roundTrip.r, 1e-6f);
    EXPECT_NEAR(orig.g, roundTrip.g, 1e-6f);
    EXPECT_NEAR(orig.b, roundTrip.b, 1e-6f);

    EXPECT_PRED1(isGray, Color::toLinear<FAST>(sRGBColor{0.5f}));
    EXPECT_PRED1(isGray, Color::toLinear<ACCURATE>(sRGBColor{0.5f}));
}


TEST(FilamentTest, FroxelData) {
    using namespace filament;

    FEngine* engine = downcast(Engine::Builder().backend(Engine::Backend::NOOP).build());

    LinearAllocatorArena arena("FRenderer: per-frame allocator", 3 * 1024 * 1024);

    // view-port size is chosen so that we fit exactly a integer # of froxels horizontally
    // (unfortunately there is no way to guarantee it as it depends on the max # of froxel
    // used by the engine). We do this to infer the value of the left and right most planes
    // to check if they're computed correctly.
    Viewport vp(0, 0, 1280, 640);
    mat4f p = mat4f::perspective(90, 1.0f, 0.1, 100, mat4f::Fov::HORIZONTAL);

    Froxelizer froxelData(*engine);
    froxelData.setOptions(5, 100);
    froxelData.prepare(engine->getDriverApi(), arena, vp, p, 0.1, 100, {1,1,0,0});

    Froxel f = froxelData.getFroxelAt(0,0,0);

    // 45-deg plane, with normal pointing outward to the left
    EXPECT_FLOAT_EQ(-F_SQRT2/2, f.planes[Froxel::LEFT].x);
    EXPECT_FLOAT_EQ(         0, f.planes[Froxel::LEFT].y);
    EXPECT_FLOAT_EQ( F_SQRT2/2, f.planes[Froxel::LEFT].z);

    // the right side of froxel 1 is near 45-deg plane pointing outward to the right
    EXPECT_TRUE(f.planes[Froxel::RIGHT].x > 0);
    EXPECT_FLOAT_EQ(0, f.planes[Froxel::RIGHT].y);
    EXPECT_TRUE(f.planes[Froxel::RIGHT].z < 0);

    // right side of last horizontal froxel is 45-deg plane pointing outward to the right
    Froxel g = froxelData.getFroxelAt(froxelData.getFroxelCountX()-1,0,0);
    EXPECT_FLOAT_EQ(F_SQRT2/2, g.planes[Froxel::RIGHT].x);
    EXPECT_FLOAT_EQ(        0, g.planes[Froxel::RIGHT].y);
    EXPECT_FLOAT_EQ(F_SQRT2/2, g.planes[Froxel::RIGHT].z);

    // first froxel near plane facing us
    EXPECT_FLOAT_EQ(        0, f.planes[Froxel::NEAR].x);
    EXPECT_FLOAT_EQ(        0, f.planes[Froxel::NEAR].y);
    EXPECT_FLOAT_EQ(        1, f.planes[Froxel::NEAR].z);

    // first froxel far plane away from us
    EXPECT_FLOAT_EQ(        0, f.planes[Froxel::FAR].x);
    EXPECT_FLOAT_EQ(        0, f.planes[Froxel::FAR].y);
    EXPECT_FLOAT_EQ(       -1, f.planes[Froxel::FAR].z);

    // first froxel near plane distance always 0
    EXPECT_FLOAT_EQ(        0, f.planes[Froxel::NEAR].w);

    // first froxel far plane distance always zLightNear
    EXPECT_FLOAT_EQ(        5,-f.planes[Froxel::FAR].w);

    Froxel l = froxelData.getFroxelAt(0, 0, froxelData.getFroxelCountZ()-1);

    // farthest froxel far plane distance always zLightFar
    EXPECT_FLOAT_EQ(        100,-l.planes[Froxel::FAR].w);

    // create a dummy point light that can be referenced in LightSoa
    auto& lcm = engine->getLightManager();
    Entity e = engine->getEntityManager().create();
    LightManager::Builder(LightManager::Type::POINT).build(*engine, e);
    LightManager::Instance li = lcm.getInstance(e);
    float2 const spotParams = float2{lcm.getCosOuterSquared(li), lcm.getSinInverse(li)};

    FScene::LightSoa lights;
    lights.push_back();   // first one is always skipped
    lights.push_back(e, float4{ 0, 0, -5, 1 }, 0.0f, 0.0f, -5.0f, 1.0f, float3{}, float3{}, double2{}, spotParams, Culler::result_type(1), float2{}, FScene::ShadowInfo{});

    {
        froxelData.froxelizeLights(*engine, {}, lights);
        auto const& froxelBuffer = froxelData.getFroxelBufferUser();
        // light straddles the "light near" plane
        size_t pointCount = 0;
        for (const auto& entry : froxelBuffer) {
            EXPECT_LE(entry.count(), 1);
            pointCount += entry.count();
        }
        EXPECT_GT(pointCount, 0);
    }

    {
        // light doesn't cross any froxel near or far plane
        lights.elementAt<FScene::POSITION_RADIUS>(1) = float4{ 0, 0, -3, 1 };
        lights.elementAt<FScene::POSITION_X>(1) = 0;
        lights.elementAt<FScene::POSITION_Y>(1) = 0;
        lights.elementAt<FScene::POSITION_Z>(1) = -3;
        lights.elementAt<FScene::RADIUS>(1) = 1;

        auto pos = lights.elementAt<FScene::POSITION_RADIUS>(1);
        EXPECT_TRUE(pos == float4( 0, 0, -3, 1 ));

        froxelData.froxelizeLights(*engine, {}, lights);
        auto const& froxelBuffer = froxelData.getFroxelBufferUser();
        auto const& recordBuffer = froxelData.getRecordBufferUser();
        size_t pointCount = 0;
        for (const auto& entry : froxelBuffer) {
            EXPECT_LE(entry.count(), 1);
            pointCount += entry.count();
        }
        EXPECT_GT(pointCount, 0);
    }

    froxelData.terminate(engine->getDriverApi());

    Engine::destroy((Engine **)&engine);
}

TEST(FilamentTest, GoogleLineDirective) {
    {
        char s[512] = "#line 10 \"foobar\"";
        EXPECT_FALSE(filament::backend::requestsGoogleLineDirectivesExtension({ &s[0], strlen(s) }));
    }
    {
        char s[512] =
            "#extension GL_GOOGLE_cpp_style_line_directive : enable\n"
            "#line 10 \"foobar\"";
        EXPECT_TRUE(filament::backend::requestsGoogleLineDirectivesExtension({ &s[0], strlen(s) }));
    }
    {
        char s[512] =
            "#extension GL_GOOGLE_cpp_style_line_directive : enable\n"
            "#line 10 \"foobar\"";
        backend::removeGoogleLineDirectives(&s[0], strlen(s));
        EXPECT_STREQ(s,
            "#extension GL_GOOGLE_cpp_style_line_directive : enable\n"
            "#line 10         ");
    }
    {
        char s[512] =
            "#extension GL_GOOGLE_cpp_style_line_directive : enable\n"
            "#line 10 \"foobar\"\n"
            "#line 100 \"foobar\" abc\n"
            "//\n"
            "#line 20\n"
            "#line 20 \"foo\n"
            "// valid quote: \"\n"
            "#line 100 \"baz\"\n"
            "#line";
        backend::removeGoogleLineDirectives(&s[0], strlen(s));
        EXPECT_STREQ(s,
            "#extension GL_GOOGLE_cpp_style_line_directive : enable\n"
            "#line 10         \n"
            "#line 100             \n"
            "//\n"
            "#line 20\n"
            "#line 20     \n"
            "// valid quote: \"\n"
            "#line 100      \n"
            "#line");
    }
}

TEST(FilamentTest, GridSnapping) {
    FEngine* engine = downcast(Engine::create(backend::Backend::NOOP));
    FView* view = downcast(engine->createView());
    FScene* scene = downcast(engine->createScene());
    Entity const cameraEntity = engine->getEntityManager().create();
    FCamera* camera = downcast(engine->createCamera(cameraEntity));

    view->setScene(scene);
    view->setCamera(camera);

    engine->features.view.enable_grid_based_world_origin = true;
    engine->debug.view.camera_at_origin = true;
    view->setGridSize(10.0);

    // Test case 1: Camera at (0,0,0)
    camera->setModelMatrix(mat4::translation(double3{0.0, 0.0, 0.0}));
    CameraInfo ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, 0.0f, 1e-5f);

    // Test case 2: Camera at (9.9,0,0) - should not snap yet if hysteresis is 50%
    // Grid size is 10, threshold is 10.
    camera->setModelMatrix(mat4::translation(double3{9.9, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, 0.0f, 1e-5f);

    // Test case 3: Camera at (10.1,0,0) - should snap to 10
    camera->setModelMatrix(mat4::translation(double3{10.1, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    // If it snapped to 10, the translation applied to world should be -10
    EXPECT_NEAR(ci.worldTransform[3].x, -10.0f, 1e-5f);

    // Test case 4: Move back to (1.0,0,0) - should stay at 10 due to hysteresis
    // Diff to origin (10) is 9.0 < 10.
    camera->setModelMatrix(mat4::translation(double3{1.0, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, -10.0f, 1e-5f);

    // Test case 5: Move to (-0.1,0,0) - should snap back to 0
    // Diff to origin (10) is 10.1 > 10.
    camera->setModelMatrix(mat4::translation(double3{-0.1, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, 0.0f, 1e-5f);

    // Test case 6: Automatic grid size (Perspective)
    view->setGridSize(0.0); // Enable auto
    static_cast<Camera*>(camera)->setProjection(90.0, 1.0, 0.1, 100.0, Camera::Fov::VERTICAL); // Set far plane to 100

    // FOV 90, aspect 1.0 -> baseScale = 2.0. Width at far plane = 200.
    // Auto grid size should be 2.0 * 100 * 0.1 = 20.
    camera->setModelMatrix(mat4::translation(double3{0.0, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, 0.0f, 1e-5f);

    camera->setModelMatrix(mat4::translation(double3{20.1, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, -20.0f, 1e-5f); // Should snap to 20

    // Test case 7: Ortho automatic grid size
    view->setGridSize(0.0); // Enable auto
    static_cast<Camera*>(camera)->setProjection(Camera::Projection::ORTHO, -10.0, 10.0, -10.0, 10.0, -100.0, 100.0);
    // Width is 20. Auto grid size should be 20 * 0.1 = 2.
    // Move to -0.1 to trigger snap from previous origin (20) with threshold 20
    camera->setModelMatrix(mat4::translation(double3{-0.1, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, 0.0f, 1e-5f); // Should snap to 0

    camera->setModelMatrix(mat4::translation(double3{2.1, 0.0, 0.0}));
    ci = view->computeCameraInfo(*engine);
    EXPECT_NEAR(ci.worldTransform[3].x, -2.0f, 1e-5f); // Should snap to 2

    engine->destroy(scene);
    engine->destroy(view);
    engine->destroyCameraComponent(cameraEntity);
    engine->getEntityManager().destroy(cameraEntity);
    Engine::destroy((Engine **)&engine);
}

#if defined(__ARM_NEON)
TEST(FilamentTest, ColorGradingNeonValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutData {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat format,
                       backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutData*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutData neonLut, scalarLut;

    // 1. Generate Vectorized LUT (fastMath = true)
    ColorGrading const* cgNeon = ColorGrading::Builder()
            .fastMath(true)
            .exportLut(exporter, &neonLut)
            .build(*engine);

    // 2. Generate Scalar LUT (fastMath = false)
    ColorGrading const* cgScalar = ColorGrading::Builder()
            .fastMath(false)
            .exportLut(exporter, &scalarLut)
            .build(*engine);

    // 3. Verify Metadata and Pixels
    ASSERT_GT(neonLut.width, 0u);
    ASSERT_FALSE(neonLut.pixels.empty());
    ASSERT_EQ(neonLut.width, scalarLut.width);
    ASSERT_EQ(neonLut.pixels.size(), scalarLut.pixels.size());

    for (size_t i = 0; i < neonLut.pixels.size(); i++) {
        uint32_t const cn = neonLut.pixels[i];
        uint32_t const cs = scalarLut.pixels[i];

        // Unpack 10-bit channels and verify with ±5 tolerance
        EXPECT_NEAR(int(cn & 0x3FF), int(cs & 0x3FF), 5);
        EXPECT_NEAR(int((cn >> 10) & 0x3FF), int((cs >> 10) & 0x3FF), 5);
        EXPECT_NEAR(int((cn >> 20) & 0x3FF), int((cs >> 20) & 0x3FF), 5);
    }


    engine->destroy(cgNeon);
    engine->destroy(cgScalar);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, ColorGradingMediumNeonValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutData {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat format,
                       backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutData*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutData neonLut, scalarLut;

    // 1. Generate Vectorized Medium LUT (fastMath = true, hasAdjustments = true)
    ColorGrading const* cgNeon = ColorGrading::Builder()
            .fastMath(true)
            .contrast(1.2f)
            .saturation(1.1f)
            .vibrance(1.15f)
            .exposure(0.1f)
            .shadowsMidtonesHighlights(
                    {0.95f, 1.0f, 1.05f, 0.0f},
                    {1.0f, 1.05f, 1.0f, 0.0f},
                    {1.05f, 1.0f, 0.95f, 0.0f},
                    {0.0f, 0.33f, 0.55f, 1.0f})
            .exportLut(exporter, &neonLut)
            .build(*engine);

    // 2. Generate Scalar Medium LUT (fastMath = false, hasAdjustments = true)
    ColorGrading const* cgScalar = ColorGrading::Builder()
            .fastMath(false)
            .contrast(1.2f)
            .saturation(1.1f)
            .vibrance(1.15f)
            .exposure(0.1f)
            .shadowsMidtonesHighlights(
                    {0.95f, 1.0f, 1.05f, 0.0f},
                    {1.0f, 1.05f, 1.0f, 0.0f},
                    {1.05f, 1.0f, 0.95f, 0.0f},
                    {0.0f, 0.33f, 0.55f, 1.0f})
            .exportLut(exporter, &scalarLut)
            .build(*engine);

    // 3. Verify Metadata and Pixels
    ASSERT_GT(neonLut.width, 0u);
    ASSERT_FALSE(neonLut.pixels.empty());
    ASSERT_EQ(neonLut.width, scalarLut.width);
    ASSERT_EQ(neonLut.pixels.size(), scalarLut.pixels.size());

    for (size_t i = 0; i < neonLut.pixels.size(); i++) {
        uint32_t const cn = neonLut.pixels[i];
        uint32_t const cs = scalarLut.pixels[i];

        // Unpack 10-bit channels and verify with ±125 tolerance for chained Remez vs exact math
        EXPECT_NEAR(int(cn & 0x3FF), int(cs & 0x3FF), 125);
        EXPECT_NEAR(int((cn >> 10) & 0x3FF), int((cs >> 10) & 0x3FF), 125);
        EXPECT_NEAR(int((cn >> 20) & 0x3FF), int((cs >> 20) & 0x3FF), 125);
    }


    engine->destroy(cgNeon);
    engine->destroy(cgScalar);
    Engine::destroy((Engine**)&engine);
}


TEST(FilamentTest, ColorGradingNeonLinearValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutData {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat format,
                       backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutData*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutData neonLut, scalarLut;

    // 1. Generate Vectorized Linear LUT (fastMath = true)
    ColorGrading const* cgNeon = ColorGrading::Builder()
            .fastMath(true)
            .outputColorSpace(Rec709-Linear-D65)
            .exportLut(exporter, &neonLut)
            .build(*engine);

    // 2. Generate Scalar Linear LUT (fastMath = false)
    ColorGrading const* cgScalar = ColorGrading::Builder()
            .fastMath(false)
            .outputColorSpace(Rec709-Linear-D65)
            .exportLut(exporter, &scalarLut)
            .build(*engine);

    // 3. Verify Metadata and Pixels
    ASSERT_GT(neonLut.width, 0u);
    ASSERT_FALSE(neonLut.pixels.empty());
    ASSERT_EQ(neonLut.width, scalarLut.width);
    ASSERT_EQ(neonLut.pixels.size(), scalarLut.pixels.size());

    for (size_t i = 0; i < neonLut.pixels.size(); i++) {
        uint32_t const cn = neonLut.pixels[i];
        uint32_t const cs = scalarLut.pixels[i];

        // Unpack 10-bit channels and verify with ±5 tolerance
        EXPECT_NEAR(int(cn & 0x3FF), int(cs & 0x3FF), 5);
        EXPECT_NEAR(int((cn >> 10) & 0x3FF), int((cs >> 10) & 0x3FF), 5);
        EXPECT_NEAR(int((cn >> 20) & 0x3FF), int((cs >> 20) & 0x3FF), 5);
    }

    engine->destroy(cgNeon);
    engine->destroy(cgScalar);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, ColorGradingMediumNeonLinearValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutData {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat format,
                       backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutData*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutData neonLut, scalarLut;

    // 1. Generate Vectorized Medium Linear LUT (fastMath = true, hasAdjustments = true)
    ColorGrading const* cgNeon = ColorGrading::Builder()
            .fastMath(true)
            .outputColorSpace(Rec709-Linear-D65)
            .contrast(1.2f)
            .saturation(1.1f)
            .vibrance(1.15f)
            .exposure(0.1f)
            .shadowsMidtonesHighlights(
                    {0.95f, 1.0f, 1.05f, 0.0f},
                    {1.0f, 1.05f, 1.0f, 0.0f},
                    {1.05f, 1.0f, 0.95f, 0.0f},
                    {0.0f, 0.33f, 0.55f, 1.0f})
            .exportLut(exporter, &neonLut)
            .build(*engine);

    // 2. Generate Scalar Medium Linear LUT (fastMath = false, hasAdjustments = true)
    ColorGrading const* cgScalar = ColorGrading::Builder()
            .fastMath(false)
            .outputColorSpace(Rec709-Linear-D65)
            .contrast(1.2f)
            .saturation(1.1f)
            .vibrance(1.15f)
            .exposure(0.1f)
            .shadowsMidtonesHighlights(
                    {0.95f, 1.0f, 1.05f, 0.0f},
                    {1.0f, 1.05f, 1.0f, 0.0f},
                    {1.05f, 1.0f, 0.95f, 0.0f},
                    {0.0f, 0.33f, 0.55f, 1.0f})
            .exportLut(exporter, &scalarLut)
            .build(*engine);

    // 3. Verify Metadata and Pixels
    ASSERT_GT(neonLut.width, 0u);
    ASSERT_FALSE(neonLut.pixels.empty());
    ASSERT_EQ(neonLut.width, scalarLut.width);
    ASSERT_EQ(neonLut.pixels.size(), scalarLut.pixels.size());

    for (size_t i = 0; i < neonLut.pixels.size(); i++) {
        uint32_t const cn = neonLut.pixels[i];
        uint32_t const cs = scalarLut.pixels[i];

        // Unpack 10-bit channels and verify with ±125 tolerance for chained Remez vs exact math
        EXPECT_NEAR(int(cn & 0x3FF), int(cs & 0x3FF), 125);
        EXPECT_NEAR(int((cn >> 10) & 0x3FF), int((cs >> 10) & 0x3FF), 125);
        EXPECT_NEAR(int((cn >> 20) & 0x3FF), int((cs >> 20) & 0x3FF), 125);
    }

    engine->destroy(cgNeon);
    engine->destroy(cgScalar);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, ColorGradingAdvancedNeonValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutData {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat format,
                       backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutData*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutData neonLut, scalarLut;

    // 1. Generate Vectorized Advanced LUT (fastMath = true, nightAdaptation, luminanceScaling, gamutMapping)
    ColorGrading const* cgNeon = ColorGrading::Builder()
            .fastMath(true)
            .contrast(1.2f)
            .saturation(1.1f)
            .nightAdaptation(0.5f)
            .luminanceScaling(true)
            .gamutMapping(true)
            .exportLut(exporter, &neonLut)
            .build(*engine);

    // 2. Generate Scalar Advanced LUT (fastMath = false, nightAdaptation, luminanceScaling, gamutMapping)
    ColorGrading const* cgScalar = ColorGrading::Builder()
            .fastMath(false)
            .contrast(1.2f)
            .saturation(1.1f)
            .nightAdaptation(0.5f)
            .luminanceScaling(true)
            .gamutMapping(true)
            .exportLut(exporter, &scalarLut)
            .build(*engine);

    // 3. Verify Metadata and Pixels
    ASSERT_GT(neonLut.width, 0u);
    ASSERT_FALSE(neonLut.pixels.empty());
    ASSERT_EQ(neonLut.width, scalarLut.width);
    ASSERT_EQ(neonLut.pixels.size(), scalarLut.pixels.size());

    for (size_t i = 0; i < neonLut.pixels.size(); i++) {
        uint32_t const cn = neonLut.pixels[i];
        uint32_t const cs = scalarLut.pixels[i];

        EXPECT_NEAR(int(cn & 0x3FF), int(cs & 0x3FF), 225);
        EXPECT_NEAR(int((cn >> 10) & 0x3FF), int((cs >> 10) & 0x3FF), 225);
        EXPECT_NEAR(int((cn >> 20) & 0x3FF), int((cs >> 20) & 0x3FF), 225);
    }

    engine->destroy(cgNeon);
    engine->destroy(cgScalar);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, ColorGradingHalfNeonValidation) {
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.color_grading.use_optimized_default_builder", true)
            .build();
    ASSERT_NE(engine, nullptr);

    struct LutDataHalf {
        std::vector<half> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    struct LutDataInt {
        std::vector<uint32_t> pixels;
        uint32_t width = 0, height = 0, depth = 0;
    };

    auto exporterHalf = [](void const* data, size_t const size, backend::PixelDataFormat format,
                           backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutDataHalf*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(half));
        memcpy(target->pixels.data(), data, size);
    };

    auto exporterInt = [](void const* data, size_t const size, backend::PixelDataFormat format,
                          backend::PixelDataType type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* target = static_cast<LutDataInt*>(user);
        target->width = w; target->height = h; target->depth = d;
        target->pixels.resize(size / sizeof(uint32_t));
        memcpy(target->pixels.data(), data, size);
    };

    LutDataHalf neonHalfLut, scalarHalfLut;
    LutDataInt neonIntLut, scalarIntLut;

    // 1. Generate Vectorized Medium LUT in FLOAT/FP16 format (fastMath = true)
    ColorGrading* cgNeonHalf = ColorGrading::Builder()
            .fastMath(true)
            .format(ColorGrading::LutFormat::FLOAT)
            .contrast(1.2f)
            .saturation(1.1f)
            .exportLut(exporterHalf, &neonHalfLut)
            .build(*engine);

    // 2. Generate Vectorized Medium LUT in INTEGER format (fastMath = true)
    ColorGrading* cgNeonInt = ColorGrading::Builder()
            .fastMath(true)
            .format(ColorGrading::LutFormat::INTEGER)
            .contrast(1.2f)
            .saturation(1.1f)
            .exportLut(exporterInt, &neonIntLut)
            .build(*engine);

    // 3. Generate Scalar Medium LUT in FLOAT/FP16 format (fastMath = false)
    ColorGrading* cgScalarHalf = ColorGrading::Builder()
            .fastMath(false)
            .format(ColorGrading::LutFormat::FLOAT)
            .contrast(1.2f)
            .saturation(1.1f)
            .exportLut(exporterHalf, &scalarHalfLut)
            .build(*engine);

    // 4. Generate Scalar Medium LUT in INTEGER format (fastMath = false)
    ColorGrading* cgScalarInt = ColorGrading::Builder()
            .fastMath(false)
            .format(ColorGrading::LutFormat::INTEGER)
            .contrast(1.2f)
            .saturation(1.1f)
            .exportLut(exporterInt, &scalarIntLut)
            .build(*engine);

    ASSERT_GT(neonHalfLut.width, 0u);
    ASSERT_FALSE(neonHalfLut.pixels.empty());
    ASSERT_EQ(neonHalfLut.width, scalarHalfLut.width);
    ASSERT_EQ(neonHalfLut.pixels.size(), scalarHalfLut.pixels.size());
    ASSERT_EQ(neonHalfLut.pixels.size() / 4, neonIntLut.pixels.size());
    ASSERT_EQ(neonIntLut.pixels.size(), scalarIntLut.pixels.size());

    float maxErrHalfOverall = 0.0f;
    float maxErrIntOverall = 0.0f;
    float maxErrScalarIntOverall = 0.0f;
    double sumErrHalf = 0.0;
    double sumErrInt = 0.0;
    double sumErrScalarInt = 0.0;

    float maxErrHalfNearZero = 0.0f;
    float maxErrIntNearZero = 0.0f;
    float maxErrScalarIntNearZero = 0.0f;
    double sumErrHalfNearZero = 0.0;
    double sumErrIntNearZero = 0.0;
    double sumErrScalarIntNearZero = 0.0;
    size_t countNearZero = 0;

    for (size_t i = 0, p = 0; i < neonHalfLut.pixels.size(); i += 4, ++p) {
        uint32_t const packedInt = neonIntLut.pixels[p];
        float const rInt = float(packedInt & 0x3FF) * (1.0f / 1023.0f);
        float const gInt = float((packedInt >> 10) & 0x3FF) * (1.0f / 1023.0f);
        float const bInt = float((packedInt >> 20) & 0x3FF) * (1.0f / 1023.0f);
        float const rgbInt[3] = {rInt, gInt, bInt};

        uint32_t const packedScalarInt = scalarIntLut.pixels[p];
        float const rScalarInt = float(packedScalarInt & 0x3FF) * (1.0f / 1023.0f);
        float const gScalarInt = float((packedScalarInt >> 10) & 0x3FF) * (1.0f / 1023.0f);
        float const bScalarInt = float((packedScalarInt >> 20) & 0x3FF) * (1.0f / 1023.0f);
        float const rgbScalarInt[3] = {rScalarInt, gScalarInt, bScalarInt};

        for (size_t c = 0; c < 3; ++c) { // RGB channels
            float const fn = float(neonHalfLut.pixels[i + c]);
            float const fi = rgbInt[c];
            float const fsi = rgbScalarInt[c];
            float const fs = float(scalarHalfLut.pixels[i + c]);

            float const errHalf = std::abs(fn - fs);
            float const errInt = std::abs(fi - fs);
            float const errScalarInt = std::abs(fsi - fs);

            maxErrHalfOverall = std::max(maxErrHalfOverall, errHalf);
            maxErrIntOverall = std::max(maxErrIntOverall, errInt);
            maxErrScalarIntOverall = std::max(maxErrScalarIntOverall, errScalarInt);
            sumErrHalf += errHalf;
            sumErrInt += errInt;
            sumErrScalarInt += errScalarInt;

            // Evaluate shadow detail near zero
            if (fs < 0.05f) {
                maxErrHalfNearZero = std::max(maxErrHalfNearZero, errHalf);
                maxErrIntNearZero = std::max(maxErrIntNearZero, errInt);
                maxErrScalarIntNearZero = std::max(maxErrScalarIntNearZero, errScalarInt);
                sumErrHalfNearZero += errHalf;
                sumErrIntNearZero += errInt;
                sumErrScalarIntNearZero += errScalarInt;
                countNearZero++;
            }
        }
    }

    std::cout << "\n====================================================================\n";
    std::cout << "      EXHAUSTIVE ACCURACY BENCHMARK: NEON 10-BIT INT vs SCALAR FP16 \n";
    std::cout << "====================================================================\n";
    std::cout << "Total Channels Evaluated: " << (neonHalfLut.pixels.size() / 4) * 3 << "\n\n";

    std::cout << "--- OVERALL DYNAMIC RANGE [0.0, 1.0] ---\n";
    std::cout << "SCALAR Fallback (FP16) - Max Err: " << maxErrHalfOverall << ", Avg Err: " << (sumErrHalf / double((neonHalfLut.pixels.size() / 4) * 3)) << "\n";
    std::cout << "SCALAR 10-Bit (INTEGER)- Max Err: " << maxErrScalarIntOverall << ", Avg Err: " << (sumErrScalarInt / double((neonHalfLut.pixels.size() / 4) * 3)) << "\n\n";
    std::cout << "NEON 10-Bit (INTEGER)  - Max Err: " << maxErrIntOverall << ", Avg Err: " << (sumErrInt / double((neonHalfLut.pixels.size() / 4) * 3)) << "\n";

    std::cout << "--- SHADOW DETAIL NEAR ZERO (< 0.05) (" << countNearZero << " samples) ---\n";
    std::cout << "SCALAR Fallback (FP16) - Max Err: " << maxErrHalfNearZero << ", Avg Err: " << (sumErrHalfNearZero / double(countNearZero)) << "\n";
    std::cout << "SCALAR 10-Bit (INTEGER)- Max Err: " << maxErrScalarIntNearZero << ", Avg Err: " << (sumErrScalarIntNearZero / double(countNearZero)) << "\n";
    std::cout << "NEON 10-Bit (INTEGER)  - Max Err: " << maxErrIntNearZero << ", Avg Err: " << (sumErrIntNearZero / double(countNearZero)) << "\n";
    std::cout << "====================================================================\n\n";

    EXPECT_EQ(maxErrHalfOverall, 0.0f); // Proves exact scalar fallback when FP16 is requested
    EXPECT_LT(maxErrIntOverall, 0.12f);

    engine->destroy(cgNeonHalf);
    engine->destroy(cgNeonInt);
    engine->destroy(cgScalarHalf);
    engine->destroy(cgScalarInt);
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, ToneMapperNeonValidation) {
    std::vector<ToneMapper*> toneMappers;
    toneMappers.push_back(new LinearToneMapper());
    toneMappers.push_back(new ACESToneMapper());
    toneMappers.push_back(new ACESLegacyToneMapper());
    toneMappers.push_back(new FilmicToneMapper());
    toneMappers.push_back(new PBRNeutralToneMapper());
    toneMappers.push_back(new GT7ToneMapper());
    toneMappers.push_back(new AgxToneMapper());
    toneMappers.push_back(new GenericToneMapper());
    toneMappers.push_back(new DisplayRangeToneMapper());

    // Exhaustively survey all 32K positive half-precision floating point values (0x0000 to 0x7BFF)
    // Segregating LDR [0.0, 1.0] and HDR (1.0, 65504.0] separately
    std::vector<float3> inputsLDR;
    std::vector<float3> inputsHDR;

    for (uint16_t bits = 0; bits < 0x7C00; ++bits) {
        float const v = static_cast<float>(filament::math::makeHalf(bits));
        if (v <= 1.0f) {
            inputsLDR.push_back(float3{v, v, v});
            inputsLDR.push_back(float3{v, v * 0.5f, v * 0.1f});
            inputsLDR.push_back(float3{v * 0.1f, v, v * 0.5f});
            inputsLDR.push_back(float3{v * 0.5f, v * 0.1f, v});
        } else {
            inputsHDR.push_back(float3{v, v, v});
            inputsHDR.push_back(float3{v, v * 0.5f, v * 0.1f});
            inputsHDR.push_back(float3{v * 0.1f, v, v * 0.5f});
            inputsHDR.push_back(float3{v * 0.5f, v * 0.1f, v});
        }
    }

    while (inputsLDR.size() % 4 != 0) {
        inputsLDR.push_back(float3{0.18f, 0.18f, 0.18f});
    }
    while (inputsHDR.size() % 4 != 0) {
        inputsHDR.push_back(float3{2.0f, 2.0f, 2.0f});
    }

    std::cout << "\n====================================================================\n";
    std::cout << "          TONEMAPPER NEON vs SCALAR ACCURACY VALIDATION             \n";
    std::cout << "====================================================================\n";
    std::cout << "LDR Samples per ToneMapper: " << inputsLDR.size() << "\n";
    std::cout << "HDR Samples per ToneMapper: " << inputsHDR.size() << "\n\n";

    constexpr char const* const names[] = {
        "LinearToneMapper", "ACESToneMapper", "ACESLegacyToneMapper", "FilmicToneMapper",
        "PBRNeutralToneMapper", "GT7ToneMapper", "AgxToneMapper", "GenericToneMapper", "DisplayRangeToneMapper"
    };

    auto evaluateInputs = [](ToneMapper const* tm, std::vector<float3> const& inputs, float& maxErr, double& sumErr) {
        maxErr = 0.0f;
        sumErr = 0.0;
        for (size_t i = 0; i < inputs.size(); i += 4) {
            float3 const s0 = (*tm)(inputs[i + 0]);
            float3 const s1 = (*tm)(inputs[i + 1]);
            float3 const s2 = (*tm)(inputs[i + 2]);
            float3 const s3 = (*tm)(inputs[i + 3]);

            float const in_r[4] = {inputs[i+0].r, inputs[i+1].r, inputs[i+2].r, inputs[i+3].r};
            float const in_g[4] = {inputs[i+0].g, inputs[i+1].g, inputs[i+2].g, inputs[i+3].g};
            float const in_b[4] = {inputs[i+0].b, inputs[i+1].b, inputs[i+2].b, inputs[i+3].b};

            float32x4_t vr = vld1q_f32(in_r);
            float32x4_t vg = vld1q_f32(in_g);
            float32x4_t vb = vld1q_f32(in_b);

            (*tm)(vr, vg, vb);

            float nr[4], ng[4], nb[4];
            vst1q_f32(nr, vr);
            vst1q_f32(ng, vg);
            vst1q_f32(nb, vb);

            float3 const n0{nr[0], ng[0], nb[0]};
            float3 const n1{nr[1], ng[1], nb[1]};
            float3 const n2{nr[2], ng[2], nb[2]};
            float3 const n3{nr[3], ng[3], nb[3]};

            float const err0 = std::max({std::abs(s0.r - n0.r), std::abs(s0.g - n0.g), std::abs(s0.b - n0.b)});
            float const err1 = std::max({std::abs(s1.r - n1.r), std::abs(s1.g - n1.g), std::abs(s1.b - n1.b)});
            float const err2 = std::max({std::abs(s2.r - n2.r), std::abs(s2.g - n2.g), std::abs(s2.b - n2.b)});
            float const err3 = std::max({std::abs(s3.r - n3.r), std::abs(s3.g - n3.g), std::abs(s3.b - n3.b)});

            maxErr = std::max({maxErr, err0, err1, err2, err3});
            sumErr += err0 + err1 + err2 + err3;
        }
    };

    for (size_t tmIdx = 0; tmIdx < toneMappers.size(); ++tmIdx) {
        ToneMapper const* tm = toneMappers[tmIdx];
        float maxErrLDR = 0.0f;
        double sumErrLDR = 0.0;
        evaluateInputs(tm, inputsLDR, maxErrLDR, sumErrLDR);

        float maxErrHDR = 0.0f;
        double sumErrHDR = 0.0;
        evaluateInputs(tm, inputsHDR, maxErrHDR, sumErrHDR);

        std::cout << names[tmIdx] << "\n"
                  << "  LDR [0.0, 1.0]     - Max Err: " << (maxErrLDR * 1023.0f) << " LSB (" << maxErrLDR << "), Avg Err: " << ((sumErrLDR / double(inputsLDR.size())) * 1023.0) << " LSB\n"
                  << "  HDR (1.0, 65504.0] - Max Err: " << (maxErrHDR * 1023.0f) << " LSB (" << maxErrHDR << "), Avg Err: " << ((sumErrHDR / double(inputsHDR.size())) * 1023.0) << " LSB\n";

        EXPECT_LT(maxErrLDR, 1e-3f);
        EXPECT_LT(maxErrHDR, 1e-3f);

        delete tm;
    }
    std::cout << "====================================================================\n\n";
}
#endif

TEST(FilamentTest, ColorGradingExportLutValidation) {
    Engine* engine = Engine::Builder()
        .backend(Engine::Backend::NOOP)
        .feature("engine.color_grading.use_1d_lut", true)
        .build();
    ASSERT_NE(engine, nullptr);


    struct LutMetadata {
        size_t size = 0;
        backend::PixelDataFormat format{};
        backend::PixelDataType type{};
        uint32_t width = 0, height = 0, depth = 0;
        bool called = false;
    };

    auto exporter = [](void const* data, size_t const size, backend::PixelDataFormat const format,
                       backend::PixelDataType const type, uint32_t const w, uint32_t const h, uint32_t const d, void* user) {
        auto* meta = static_cast<LutMetadata*>(user);
        meta->size = size;
        meta->format = format;
        meta->type = type;
        meta->width = w;
        meta->height = h;
        meta->depth = d;
        meta->called = true;
    };

    // 1. Test 1D LUT (LinearToneMapper is one-dimensional)
    LinearToneMapper linearMapper;
    LutMetadata meta1D;
    ColorGrading* cg1D = ColorGrading::Builder()
            .toneMapper(&linearMapper)
            .dimensions(32)
            .exportLut(exporter, &meta1D)
            .build(*engine);

    ASSERT_TRUE(meta1D.called);
    EXPECT_EQ(meta1D.width, 512);
    EXPECT_EQ(meta1D.height, 1);
    EXPECT_EQ(meta1D.depth, 1);
    EXPECT_EQ(meta1D.format, backend::PixelDataFormat::R);
    EXPECT_EQ(meta1D.type, backend::PixelDataType::HALF);
    EXPECT_EQ(meta1D.size, 512 * sizeof(uint16_t));

    // 2. Test 3D LUT Integer format
    LutMetadata meta3DInt;
    ColorGrading* cg3DInt = ColorGrading::Builder()
            .format(ColorGrading::LutFormat::INTEGER)
            .dimensions(32)
            .exportLut(exporter, &meta3DInt)
            .build(*engine);

    ASSERT_TRUE(meta3DInt.called);
    EXPECT_EQ(meta3DInt.width, 32);
    EXPECT_EQ(meta3DInt.height, 32);
    EXPECT_EQ(meta3DInt.depth, 32);
    EXPECT_EQ(meta3DInt.format, backend::PixelDataFormat::RGBA);
    EXPECT_EQ(meta3DInt.type, backend::PixelDataType::UINT_2_10_10_10_REV);
    EXPECT_EQ(meta3DInt.size, 32 * 32 * 32 * sizeof(uint32_t));

    // 3. Test 3D LUT Float format
    LutMetadata meta3DFloat;
    ColorGrading* cg3DFloat = ColorGrading::Builder()
            .format(ColorGrading::LutFormat::FLOAT)
            .dimensions(16)
            .exportLut(exporter, &meta3DFloat)
            .build(*engine);

    ASSERT_TRUE(meta3DFloat.called);
    EXPECT_EQ(meta3DFloat.width, 16);
    EXPECT_EQ(meta3DFloat.height, 16);
    EXPECT_EQ(meta3DFloat.depth, 16);
    EXPECT_EQ(meta3DFloat.format, backend::PixelDataFormat::RGBA);
    EXPECT_EQ(meta3DFloat.type, backend::PixelDataType::HALF);
    EXPECT_EQ(meta3DFloat.size, 16 * 16 * 16 * 4 * sizeof(uint16_t));

    engine->destroy(downcast(cg1D));
    engine->destroy(downcast(cg3DInt));
    engine->destroy(downcast(cg3DFloat));
    Engine* baseEngine = engine;
    Engine::destroy(&baseEngine);
}

TEST(FilamentTest, FrameHistoryStreamTest) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    Renderer* renderer = engine->createRenderer();
    SwapChain* swapChain = engine->createSwapChain(100, 100);

    FrameHistoryStream logger(renderer);

    for (int i = 0; i < 5; ++i) {
        if (renderer->beginFrame(swapChain, (i + 1) * 16666666)) {
            renderer->endFrame();
        }
        engine->flushAndWait();
        downcast(renderer)->waitForFrameHistory();
    }

    size_t count = 0;
    for (auto fi : logger.getNewFrames()) {
        if (fi) {
            EXPECT_GT(fi.getFrameId(), 0u);
            EXPECT_EQ(fi->frameId, fi.getFrameId());
            count++;
        } else {
            FAIL() << "Unexpected missing frame: " << fi.getMissingId();
        }
    }

    // Exactly 4 frames (1, 2, 3, 4) are ready during the last
    // updateUserHistory call inside beginFrame of the 5th frame.
    EXPECT_EQ(count, 4u);

    size_t count2 = 0;
    for (auto fi : logger.getNewFrames()) {
        (void)fi;
        count2++;
    }
    EXPECT_EQ(count2, 0u);

    renderer->skipFrame((6 + 1) * 16666666);
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();

    if (renderer->beginFrame(swapChain, (7 + 1) * 16666666)) {
        renderer->endFrame();
    }
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();

    renderer->skipFrame();
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();

    size_t validCount = 0;
    size_t missingCount = 0;
    for (auto fi : logger.getNewFrames()) {
        if (fi) {
            validCount++;
        } else {
            missingCount++;
        }
    }

    // Across the entire test, 6 valid frames were submitted (5 initially, 1 after skipping).
    size_t const totalValid = count + count2 + validCount;
    EXPECT_EQ(totalValid, 6u);
    EXPECT_EQ(missingCount, 1u);

    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);
}

TEST(FilamentTest, RendererSkipFrameHints) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    SwapChain* swapChain = engine->createSwapChain(nullptr);
    Renderer* renderer = engine->createRenderer();
    FrameHistoryStream history(renderer);

    auto submitRenderedFrame = [&](uint64_t vsyncTime) {
        renderer->setVsyncTime(vsyncTime);
        ASSERT_TRUE(renderer->beginFrame(swapChain));
        renderer->endFrame();
    };

    uint64_t constexpr kFrameDurationNs = 16666666ull;
    uint64_t vsync = kFrameDurationNs;

    // Default arguments (vsync = 0, hint = IDLE) and explicit vsync (hint = IDLE).
    submitRenderedFrame(vsync);
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();
    renderer->skipFrame();
    vsync += kFrameDurationNs;
    renderer->skipFrame(vsync);

    // SPURIOUS, DISPLAY_STUFFED, and RECLAIM_MEMORY hints.
    vsync += kFrameDurationNs;
    renderer->skipFrame(vsync, Renderer::SkipFrameHint::SPURIOUS);
    vsync += kFrameDurationNs;
    renderer->skipFrame(vsync, Renderer::SkipFrameHint::DISPLAY_STUFFED);
    vsync += kFrameDurationNs;
    renderer->skipFrame(vsync, Renderer::SkipFrameHint::RECLAIM_MEMORY);

    vsync += kFrameDurationNs;
    submitRenderedFrame(vsync);
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();

    // Advance one more frame so FrameInfoManager publishes the second rendered frame into user history.
    vsync += kFrameDurationNs;
    submitRenderedFrame(vsync);
    engine->flushAndWait();
    downcast(renderer)->waitForFrameHistory();

    size_t validCount = 0;
    size_t missingCount = 0;
    for (auto const& frame : history.getNewFrames()) {
        if (frame) {
            ++validCount;
        } else {
            ++missingCount;
        }
    }

    EXPECT_EQ(validCount, 2u);
    EXPECT_EQ(missingCount, 5u);

    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);
}

TEST(FilamentTest, RendererSkipFrameHintPolicy) {
    using Hint = Renderer::SkipFrameHint;
    using CachePolicy = TextureCache::CachePolicy;
    using Flags = backend::SkipFrameFlags;

    FRenderer::SkipFramePolicy const idle = FRenderer::getSkipFramePolicy(Hint::IDLE);
    EXPECT_EQ(idle.cachePolicy, CachePolicy::AGE);
    EXPECT_EQ(idle.skipFlags, Flags::NONE);

    FRenderer::SkipFramePolicy const spurious = FRenderer::getSkipFramePolicy(Hint::SPURIOUS);
    EXPECT_EQ(spurious.cachePolicy, CachePolicy::KEEP);
    EXPECT_EQ(spurious.skipFlags, Flags::KEEP_CACHES);

    FRenderer::SkipFramePolicy const stuffed =
            FRenderer::getSkipFramePolicy(Hint::DISPLAY_STUFFED);
    EXPECT_EQ(stuffed.cachePolicy, CachePolicy::KEEP);
    EXPECT_EQ(stuffed.skipFlags, Flags::KEEP_CACHES | Flags::DEFER_ASYNC_WORK);

    FRenderer::SkipFramePolicy const reclaim = FRenderer::getSkipFramePolicy(Hint::RECLAIM_MEMORY);
    EXPECT_EQ(reclaim.cachePolicy, CachePolicy::EVICT_ALL);
    EXPECT_EQ(reclaim.skipFlags, Flags::EVICT_CACHES);
}

TEST(FilamentTest, FlushAndWaitDispatchesCallbacksOfPendingCommands) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    BufferObject* bo = BufferObject::Builder().size(sizeof(uint32_t)).build(*engine);

    static constexpr uint32_t data = 0;
    bool released = false;
    bo->setBuffer(*engine, backend::BufferDescriptor(&data, sizeof(data),
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &released));

    // The setBuffer() command has not been flushed yet, so flushAndWait() has to run it.
    engine->flushAndWait();
    EXPECT_TRUE(released);

    engine->destroy(bo);
    Engine::destroy(&engine);
}

TEST(FilamentTest, BufferObjectVertexAndShaderStorageBindingTest) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    BufferObject* sharedBo = BufferObject::Builder()
            .size(64)
            .bindingType(BufferObject::BindingType::VERTEX |
                    BufferObject::BindingType::SHADER_STORAGE)
            .build(*engine);
    ASSERT_NE(sharedBo, nullptr);

    BufferObject* ssboOnly = BufferObject::Builder()
            .size(64)
            .bindingType(BufferObject::BindingType::SHADER_STORAGE)
            .build(*engine);
    ASSERT_NE(ssboOnly, nullptr);

    VertexBuffer* vb = VertexBuffer::Builder()
            .vertexCount(4)
            .bufferCount(1)
            .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT4, 0, 16)
            .enableBufferObjects(true)
            .build(*engine);
    ASSERT_NE(vb, nullptr);

    // VERTEX | SHADER_STORAGE can be attached to a VertexBuffer.
    vb->setBufferObjectAt(*engine, 0, sharedBo);

#if UTILS_HAS_EXCEPTIONS
    // SHADER_STORAGE without VERTEX must be rejected by VertexBuffer::setBufferObjectAt.
    EXPECT_THROW(vb->setBufferObjectAt(*engine, 0, ssboOnly), utils::PreConditionPanic);

    // NONE and UNIFORM combined with other flags must be rejected by BufferObject::Builder::build.
    EXPECT_THROW(BufferObject::Builder()
                         .size(64)
                         .bindingType(BufferObject::BindingType::NONE)
                         .build(*engine),
            utils::PreConditionPanic);
    EXPECT_THROW(BufferObject::Builder()
                         .size(64)
                         .bindingType(BufferObject::BindingType::UNIFORM |
                                 BufferObject::BindingType::VERTEX)
                         .build(*engine),
            utils::PreConditionPanic);
    EXPECT_THROW(BufferObject::Builder()
                         .size(64)
                         .bindingType(BufferObject::BindingType::UNIFORM |
                                 BufferObject::BindingType::SHADER_STORAGE)
                         .build(*engine),
            utils::PreConditionPanic);
#endif

    engine->destroy(vb);
    engine->destroy(ssboOnly);
    engine->destroy(sharedBo);
    Engine::destroy(&engine);
}

// Source compatibility: these constructors are public since 1.72.
static_assert(std::is_constructible_v<FrameHistoryStream::NewFramesRange,
        FixedCapacityVector<Renderer::FrameInfo>, uint32_t*>);
static_assert(std::is_constructible_v<FrameHistoryStream::NewFramesRange::Iterator,
        Renderer::FrameInfo const*, int, uint32_t*>);

// The NOOP backend never reports PENDING timings, so the tests below use synthetic histories.
// Like Renderer::getFrameInfoHistory(), newestFirst is ordered from newest to oldest.
static FixedCapacityVector<Renderer::FrameInfo> makeFrameHistory(
        std::initializer_list<uint32_t> const newestFirst,
        std::initializer_list<uint32_t> const pending = {}) {
    auto history = FixedCapacityVector<Renderer::FrameInfo>::with_capacity(newestFirst.size());
    for (uint32_t const frameId : newestFirst) {
        Renderer::FrameInfo info{};
        info.frameId = frameId;
        info.displayPresent = Renderer::FrameInfo::INVALID;
        info.presentDeadline = Renderer::FrameInfo::INVALID;
        info.expectedPresentLatency = Renderer::FrameInfo::INVALID;
        if (std::find(pending.begin(), pending.end(), frameId) != pending.end()) {
            info.displayPresent = Renderer::FrameInfo::PENDING;
        }
        history.push_back(info);
    }
    return history;
}

// Returns the IDs yielded by the range, in order, with the missing frame IDs negated.
static std::vector<int> collectFrameIds(FrameHistoryStream::NewFramesRange const& range) {
    std::vector<int> ids;
    for (auto const& result : range) {
        ids.push_back(result ? int(result.getFrameId()) : -int(result.getMissingId()));
    }
    return ids;
}

// Does what FrameHistoryStream::getNewFrames() does, with a synthetic history.
static std::vector<int> getNewFrameIds(uint32_t* const pLastProcessedFrameId,
        std::initializer_list<uint32_t> const newestFirst,
        std::initializer_list<uint32_t> const pending = {}) {
    return collectFrameIds(FrameHistoryStream::NewFramesRange(
            makeFrameHistory(newestFirst, pending), pLastProcessedFrameId));
}

TEST(FilamentTest, FrameHistoryStreamConsumesFramesWhenQueried) {
    uint32_t last = 2;
    FrameHistoryStream::NewFramesRange const range(makeFrameHistory({ 5, 4, 3, 2 }), &last);

    // frames 3 to 5 are consumed when the range is created, not as it's iterated...
    EXPECT_EQ(last, 5u);
    auto const first = range.begin();
    ASSERT_TRUE(first != range.end());
    EXPECT_TRUE(*first);
    EXPECT_EQ(first->getFrameId(), 3u);

    // ...so they aren't returned again, even though frames 4 and 5 weren't iterated
    EXPECT_EQ(getNewFrameIds(&last, { 6, 5, 4, 3, 2 }), std::vector<int>({ 6 }));
    EXPECT_EQ(last, 6u);
    EXPECT_TRUE(getNewFrameIds(&last, { 6, 5, 4, 3, 2 }).empty());
    EXPECT_TRUE(getNewFrameIds(&last, {}).empty());
    EXPECT_EQ(last, 6u);
}

TEST(FilamentTest, FrameHistoryStreamRangeCanBeIteratedTwice) {
    uint32_t last = 1;
    FrameHistoryStream::NewFramesRange const range(makeFrameHistory({ 5, 3, 2 }), &last);
    EXPECT_EQ(collectFrameIds(range), std::vector<int>({ 2, 3, -4, 5 }));
    EXPECT_EQ(collectFrameIds(range), std::vector<int>({ 2, 3, -4, 5 }));
    EXPECT_EQ(last, 5u);
}

TEST(FilamentTest, FrameHistoryStreamStopsAtPendingFrame) {
    uint32_t last = 1;
    // frame 4 is pending, so frames 4 and 5 are returned later
    EXPECT_EQ(getNewFrameIds(&last, { 5, 4, 3, 2 }, { 4 }), std::vector<int>({ 2, 3 }));
    EXPECT_EQ(last, 3u);
    EXPECT_EQ(getNewFrameIds(&last, { 6, 5, 4, 3 }, { 6 }), std::vector<int>({ 4, 5 }));
    EXPECT_EQ(last, 5u);
}

TEST(FilamentTest, FrameHistoryStreamDelaysMissingFramesBeforePendingFrame) {
    uint32_t last = 5;
    // frames 6 and 7 are missing and frame 8 is pending: the missing frames are returned with
    // frame 8, once it's ready
    EXPECT_TRUE(getNewFrameIds(&last, { 8, 5 }, { 8 }).empty());
    EXPECT_EQ(last, 5u);
    EXPECT_EQ(getNewFrameIds(&last, { 8, 5 }), std::vector<int>({ -6, -7, 8 }));
    EXPECT_EQ(last, 8u);
}

TEST(FilamentTest, FrameHistoryStreamReportsMissingFrames) {
    uint32_t last = 0;
    // no frames are missing before the first one
    EXPECT_EQ(getNewFrameIds(&last, { 3, 2 }), std::vector<int>({ 2, 3 }));
    EXPECT_EQ(last, 3u);
    EXPECT_EQ(getNewFrameIds(&last, { 7, 5, 4 }), std::vector<int>({ 4, 5, -6, 7 }));
    EXPECT_EQ(last, 7u);
    // a null pLastProcessedFrameId is treated as 0
    EXPECT_EQ(getNewFrameIds(nullptr, { 3, 2 }), std::vector<int>({ 2, 3 }));
}

TEST(FilamentTest, DebugRegistryConstQueriesWithCallback) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    DebugRegistry const& registry = engine->getDebugRegistry();

    // FEngine registers this property with a callback. The const queries below are noexcept
    // and must not trip the non-const getPropertyAddress() "callback is set" precondition.
    char const* const name = "d.shadowmap.debug_directional_shadowmap";
    EXPECT_TRUE(registry.hasProperty(name));
    EXPECT_NE(registry.getPropertyAddress(name), nullptr);
    EXPECT_NE(registry.getPropertyAddress<bool>(name), nullptr);

    bool const* p = nullptr;
    EXPECT_TRUE(registry.getPropertyAddress(name, &p));
    EXPECT_NE(p, nullptr);

    bool value = false;
    EXPECT_TRUE(registry.getProperty(name, &value));

    Engine::destroy(&engine);
}

// FEngine hands out its default material and default material instance as const only.
// getSkyboxMaterial() isn't const because it creates the skybox material on first use.
static_assert(std::is_same_v<decltype(std::declval<FEngine const&>().getDefaultMaterial()),
        FMaterial const*>);
static_assert(std::is_same_v<decltype(std::declval<FEngine const&>().getDefaultMaterialInstance()),
        FMaterialInstance const*>);

// Detects whether getSkyboxMaterial() can be called on a T
template<typename T, typename = void>
struct has_getSkyboxMaterial : std::false_type {};

template<typename T>
struct has_getSkyboxMaterial<T, std::void_t<decltype(std::declval<T&>().getSkyboxMaterial())>>
        : std::true_type {};

static_assert(has_getSkyboxMaterial<FEngine>::value);
static_assert(!has_getSkyboxMaterial<FEngine const>::value);

TEST(FilamentTest, DefaultMaterialInstance) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    FEngine const& fengine = downcast(*engine);

    // init() creates the default material's default instance
    FMaterialInstance const* const mi = fengine.getDefaultMaterialInstance();
    ASSERT_NE(mi, nullptr);
    EXPECT_EQ(mi->getMaterial(), fengine.getDefaultMaterial());
    EXPECT_TRUE(mi->isDefaultInstance());

    // renderables built without a material instance use it
    Entity const entity = engine->getEntityManager().create();
    RenderableManager::Builder(1).boundingBox({ { 0, 0, 0 }, { 1, 1, 1 } }).build(*engine, entity);
    RenderableManager const& rcm = engine->getRenderableManager();
    EXPECT_EQ(rcm.getMaterialInstanceAt(rcm.getInstance(entity), 0), mi);

    engine->destroy(entity);
    engine->getEntityManager().destroy(entity);
    Engine::destroy(&engine);
}

TEST(FilamentTest, CompressedFormatsHaveBlockInfo) {
    using backend::TextureFormat;
    for (auto f = uint16_t(TextureFormat::EAC_R11);
            f <= uint16_t(TextureFormat::SRGB_ALPHA_BPTC_UNORM); ++f) {
        TextureFormat const format = TextureFormat(f);
        ASSERT_TRUE(backend::isCompressedFormat(format)) << f;
        EXPECT_GT(backend::getBlockWidth(format), 0u) << f;
        EXPECT_GT(backend::getBlockHeight(format), 0u) << f;
        EXPECT_GT(backend::getFormatSize(format), 0u) << f;
    }
}

TEST(FilamentTest, Norm16TextureFormats) {
    using backend::PixelDataFormat;
    using backend::PixelDataType;
    using backend::TextureFormat;
    using backend::TextureType;

    struct Norm16FormatSpec {
        TextureFormat format;
        size_t expectedSize;
        size_t expectedComponents;
        PixelDataFormat expectedPixelFormat;
        PixelDataType expectedPixelType;
        bool expectedIsColor;
    };

    constexpr Norm16FormatSpec kSpecs[] = {
        { TextureFormat::R16,          2, 1, PixelDataFormat::R,    PixelDataType::USHORT, true  },
        { TextureFormat::R16_SNORM,    2, 1, PixelDataFormat::R,    PixelDataType::SHORT,  false },
        { TextureFormat::RG16,         4, 2, PixelDataFormat::RG,   PixelDataType::USHORT, true  },
        { TextureFormat::RG16_SNORM,   4, 2, PixelDataFormat::RG,   PixelDataType::SHORT,  false },
        { TextureFormat::RGB16,        6, 3, PixelDataFormat::RGB,  PixelDataType::USHORT, true  },
        { TextureFormat::RGB16_SNORM,  6, 3, PixelDataFormat::RGB,  PixelDataType::SHORT,  false },
        { TextureFormat::RGBA16,       8, 4, PixelDataFormat::RGBA, PixelDataType::USHORT, true  },
        { TextureFormat::RGBA16_SNORM, 8, 4, PixelDataFormat::RGBA, PixelDataType::SHORT,  false },
    };

    for (auto const& spec : kSpecs) {
        EXPECT_FALSE(backend::isCompressedFormat(spec.format));
        EXPECT_FALSE(backend::isUnsignedIntFormat(spec.format));
        EXPECT_FALSE(backend::isSignedIntFormat(spec.format));
        EXPECT_EQ(backend::isColorFormat(spec.format), spec.expectedIsColor);
        EXPECT_EQ(backend::getFormatSize(spec.format), spec.expectedSize);
        EXPECT_EQ(backend::getFormatComponentCount(spec.format), spec.expectedComponents);
        EXPECT_EQ(backend::getTextureType(spec.format), TextureType::FLOAT);
        EXPECT_TRUE(FTexture::validatePixelFormatAndType(
                spec.format, spec.expectedPixelFormat, spec.expectedPixelType));
        EXPECT_FALSE(FTexture::validatePixelFormatAndType(
                spec.format, PixelDataFormat::RGBA_INTEGER, spec.expectedPixelType));
        EXPECT_FALSE(FTexture::validatePixelFormatAndType(
                spec.format, spec.expectedPixelFormat, PixelDataType::UBYTE));
    }
}

TEST(FilamentTest, TextureSetImageCompressedSizeValidation) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    // 10x10 ETC2_RGB8 is 3x3 blocks of 8 bytes.
    constexpr size_t requiredSize = 3 * 3 * 8;
    std::vector<uint8_t> data(requiredSize + 1);
    auto makePbd = [&data](size_t size) {
        return Texture::PixelBufferDescriptor(data.data(), size,
                Texture::CompressedType::ETC2_RGB8, uint32_t(size), nullptr);
    };

    Texture* compressed = Texture::Builder()
            .width(10)
            .height(10)
            .format(Texture::InternalFormat::ETC2_RGB8)
            .build(*engine);
    compressed->setImage(*engine, 0, makePbd(requiredSize));
    compressed->setImage(*engine, 0, makePbd(requiredSize + 1));

    Texture* uncompressed = Texture::Builder()
            .width(10)
            .height(10)
            .format(Texture::InternalFormat::RGBA8)
            .build(*engine);

#if GTEST_HAS_EXCEPTIONS
    EXPECT_THROW(compressed->setImage(*engine, 0, makePbd(requiredSize - 1)),
            utils::PreconditionPanic);
    EXPECT_THROW(uncompressed->setImage(*engine, 0, makePbd(requiredSize)),
            utils::PreconditionPanic);
#else
    EXPECT_DEATH(compressed->setImage(*engine, 0, makePbd(requiredSize - 1)), "buffer overflow");
    EXPECT_DEATH(uncompressed->setImage(*engine, 0, makePbd(requiredSize)),
            "requires a compressed texture format");
#endif

    engine->destroy(compressed);
    engine->destroy(uncompressed);
    Engine::destroy(&engine);
}

TEST(FilamentTest, TextureSetImageUploadSizeLimit) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    // The precondition fires before the buffer is read, so a small buffer can claim a large size.
    constexpr size_t tooLarge = size_t(std::numeric_limits<int32_t>::max()) + 1;
    std::vector<uint8_t> data(16);
    auto makeCompressedPbd = [&data](size_t size) {
        return Texture::PixelBufferDescriptor(data.data(), size,
                Texture::CompressedType::ETC2_RGB8, 16, nullptr);
    };

    Texture* compressed = Texture::Builder()
            .width(4)
            .height(4)
            .format(Texture::InternalFormat::ETC2_RGB8)
            .build(*engine);

    // 16384x16384 RGBA32F is 4 GiB.
    Texture* large = Texture::Builder()
            .width(16384)
            .height(16384)
            .format(Texture::InternalFormat::RGBA32F)
            .build(*engine);

#if GTEST_HAS_EXCEPTIONS
    EXPECT_THROW(compressed->setImage(*engine, 0, makeCompressedPbd(tooLarge)),
            utils::PreconditionPanic);
    // An empty region still sends the upload, so the cap must apply there too.
    EXPECT_THROW(compressed->setImage(*engine, 0, 0, 0, 0, 0, 0, 1, makeCompressedPbd(tooLarge)),
            utils::PreconditionPanic);
    EXPECT_THROW(large->setImage(*engine, 0,
                         Texture::PixelBufferDescriptor(data.data(), size_t(16384) * 16384 * 16,
                                 Texture::Format::RGBA, Texture::Type::FLOAT, nullptr)),
            utils::PreconditionPanic);
#else
    EXPECT_DEATH(compressed->setImage(*engine, 0, makeCompressedPbd(tooLarge)),
            "exceeds the maximum");
    EXPECT_DEATH(compressed->setImage(*engine, 0, 0, 0, 0, 0, 0, 1, makeCompressedPbd(tooLarge)),
            "exceeds the maximum");
    EXPECT_DEATH(large->setImage(*engine, 0,
                         Texture::PixelBufferDescriptor(data.data(), size_t(16384) * 16384 * 16,
                                 Texture::Format::RGBA, Texture::Type::FLOAT, nullptr)),
            "exceeds the maximum");
#endif

    engine->destroy(compressed);
    engine->destroy(large);
    Engine::destroy(&engine);
}

TEST(FilamentTest, ECREpochBasedReclamationManagers) {
    Engine* engine = Engine::Builder().backend(Engine::Backend::NOOP).build();
    auto& em = engine->getEntityManager();
    auto& tcm = engine->getTransformManager();
    auto& lcm = engine->getLightManager();
    auto& rcm = engine->getRenderableManager();

    NameComponentManager ncm(em);

    Entity e1 = em.create();
    Entity e2 = em.create();

    // Add components
    tcm.create(e1, 0, mat4f());
    LightManager::Builder(LightManager::Type::POINT).build(*engine, e1);
    RenderableManager::Builder(1).boundingBox({{0,0,0},{1,1,1}}).build(*engine, e1);
    ncm.addComponent(e1);
    engine->createCamera(e1);

    tcm.create(e2, 0, mat4f());
    LightManager::Builder(LightManager::Type::POINT).build(*engine, e2);
    RenderableManager::Builder(1).boundingBox({{0,0,0},{1,1,1}}).build(*engine, e2);
    ncm.addComponent(e2);
    engine->createCamera(e2);

    EXPECT_TRUE(tcm.hasComponent(e1));
    EXPECT_TRUE(lcm.hasComponent(e1));
    EXPECT_TRUE(rcm.hasComponent(e1));
    EXPECT_TRUE(ncm.hasComponent(e1));
    EXPECT_NE(engine->getCameraComponent(e1), nullptr);

    EXPECT_TRUE(tcm.hasComponent(e2));
    EXPECT_TRUE(lcm.hasComponent(e2));
    EXPECT_TRUE(rcm.hasComponent(e2));
    EXPECT_TRUE(ncm.hasComponent(e2));
    EXPECT_NE(engine->getCameraComponent(e2), nullptr);

    em.advanceEpoch();

    em.destroy(e1);

    EXPECT_FALSE(em.isAlive(e1));
    EXPECT_TRUE(em.isAlive(e2));

    em.advanceEpoch();

    engine->gc();
    ncm.gc();

    EXPECT_FALSE(tcm.hasComponent(e1));
    EXPECT_FALSE(lcm.hasComponent(e1));
    EXPECT_FALSE(rcm.hasComponent(e1));
    EXPECT_FALSE(ncm.hasComponent(e1));
    EXPECT_EQ(engine->getCameraComponent(e1), nullptr);

    EXPECT_TRUE(tcm.hasComponent(e2));
    EXPECT_TRUE(lcm.hasComponent(e2));
    EXPECT_TRUE(rcm.hasComponent(e2));
    EXPECT_TRUE(ncm.hasComponent(e2));
    EXPECT_NE(engine->getCameraComponent(e2), nullptr);

    em.destroy(e2);
    engine->gc();
    ncm.gc();

    Engine::destroy(&engine);
}

TEST(FilamentTest, EngineGcInStandaloneViewLoop) {
    Engine* engine = Engine::Builder().backend(Engine::Backend::NOOP).build();
    EntityManager& em = engine->getEntityManager();
    TransformManager& tcm = engine->getTransformManager();
    LightManager& lcm = engine->getLightManager();
    RenderableManager& rcm = engine->getRenderableManager();

    Renderer* renderer = engine->createRenderer();
    Scene* scene = engine->createScene();
    View* view = engine->createView();
    Entity const cameraEntity = em.create();
    Camera* camera = engine->createCamera(cameraEntity);
    Texture* colorTexture = Texture::Builder()
            .width(64)
            .height(64)
            .format(Texture::InternalFormat::RGBA8)
            .usage(Texture::Usage::COLOR_ATTACHMENT)
            .build(*engine);
    RenderTarget* renderTarget = RenderTarget::Builder()
            .texture(RenderTarget::AttachmentPoint::COLOR, colorTexture)
            .build(*engine);

    view->setScene(scene);
    view->setCamera(camera);
    view->setRenderTarget(renderTarget);
    view->setViewport({ 0, 0, 64, 64 });

    // Drain any pre-existing free-list entries so newly created entities bump-allocate fresh
    // generation-0 indices (meaning mFreeList.size() < MIN_FREE_INDICES).
    engine->gc();
    engine->gc();
    std::vector<Entity> drained;
    while (true) {
        Entity const e = em.create();
        drained.push_back(e);
        if (e.getId() == EntityManager::getIndex(e)) {
            break;
        }
    }

    constexpr size_t kComponentCount = 64;
    constexpr size_t kExtraCount = 2200;
    std::vector<Entity> componentEntities(kComponentCount);
    std::vector<Entity> extraEntities(kExtraCount);
    em.create(kComponentCount, componentEntities.data());
    em.create(kExtraCount, extraEntities.data());

    std::unordered_set<uint32_t> destroyedIndices;
    for (Entity const e : componentEntities) {
        tcm.create(e);
        LightManager::Builder(LightManager::Type::POINT).build(*engine, e);
        RenderableManager::Builder(1)
                .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
                .build(*engine, e);
        scene->addEntity(e);
        destroyedIndices.insert(EntityManager::getIndex(e));
    }
    for (Entity const e : extraEntities) {
        destroyedIndices.insert(EntityManager::getIndex(e));
    }

    renderer->renderStandaloneView(view);

    // Destroy entities without explicitly removing components, simulating a standalone-view loop.
    em.destroy(componentEntities.size(), componentEntities.data());
    em.destroy(extraEntities.size(), extraEntities.data());

    uint64_t const epochBeforeStandalone = em.getLatestEpochID();
    renderer->renderStandaloneView(view);

    // renderStandaloneView() alone does not invoke Engine::gc() or advance EBR epochs.
    EXPECT_EQ(epochBeforeStandalone, em.getLatestEpochID());
    EXPECT_TRUE(tcm.hasComponent(componentEntities[0]));
    EXPECT_TRUE(lcm.hasComponent(componentEntities[0]));
    EXPECT_TRUE(rcm.hasComponent(componentEntities[0]));

    // Calling Engine::gc() in the standalone loop advances epochs, collects amortized dead
    // components across managers, and allows EBR to recycle destroyed entity indices.
    for (int i = 0; i < 4; ++i) {
        renderer->renderStandaloneView(view);
        engine->gc();
    }

    EXPECT_GT(em.getLatestEpochID(), epochBeforeStandalone);
    for (Entity const e : componentEntities) {
        EXPECT_FALSE(tcm.hasComponent(e));
        EXPECT_FALSE(lcm.hasComponent(e));
        EXPECT_FALSE(rcm.hasComponent(e));
        EXPECT_FALSE(scene->hasEntity(e));
    }

    // Verify that destroyed 17-bit indices are recycled with a new generation.
    std::vector<Entity> recycledProbes;
    bool recycled = false;
    for (size_t i = 0; i < 1200; ++i) {
        Entity const probe = em.create();
        recycledProbes.push_back(probe);
        if (destroyedIndices.count(EntityManager::getIndex(probe)) > 0) {
            EXPECT_NE(probe.getId(), EntityManager::getIndex(probe));
            recycled = true;
            break;
        }
    }
    EXPECT_TRUE(recycled);

    em.destroy(recycledProbes.size(), recycledProbes.data());
    em.destroy(drained.size(), drained.data());
    engine->destroy(renderTarget);
    engine->destroy(colorTexture);
    engine->destroy(view);
    engine->destroy(scene);
    engine->destroyCameraComponent(cameraEntity);
    em.destroy(cameraEntity);
    engine->destroy(renderer);
    engine->gc();
    engine->gc();
    Engine::destroy(&engine);
}



TEST(FilamentTest, MultipleDirectionalLights) {
    Engine::Config config{};
    config.enableMultipleDirectionalLights = true;
    FEngine* engine = downcast(Engine::Builder()
            .backend(backend::Backend::NOOP)
            .config(&config)
            .build());
    FScene* scene = downcast(engine->createScene());
    auto& em = engine->getEntityManager();
    FLightManager& lcm = engine->getLightManager();

    // create more directional lights than can be supported, with decreasing intensity,
    // in a random-ish direction each
    constexpr size_t EXTRA_COUNT = CONFIG_MAX_EXTRA_DIRECTIONAL_LIGHTS;
    constexpr size_t LIGHT_COUNT = FScene::DIRECTIONAL_LIGHTS_COUNT + EXTRA_COUNT + 2;
    Entity entities[LIGHT_COUNT];
    float3 directions[LIGHT_COUNT];
    for (size_t i = 0; i < LIGHT_COUNT; i++) {
        entities[i] = em.create();
        directions[i] = normalize(float3{ float(i + 1), 1.0f, -0.5f });
        LightManager::Builder(LightManager::Type::DIRECTIONAL)
                .intensity(1000.0f * float(LIGHT_COUNT - i))
                .direction(directions[i])
                .build(*engine, entities[i]);
        static_cast<Scene*>(scene)->addEntity(entities[i]);
    }

    FView* view = downcast(engine->createView());
    view->setScene(scene);

    LinearAllocatorArena arena("MultipleDirectionalLights test arena", 3 * 1024 * 1024);
    FScene::SceneCacheData& cache = *view->getSceneCache();
    scene->prepare(engine->getJobSystem(), arena, mat4{}, false, cache);

    // the most intense directional light is the dominant one, at index 0 of the LightSoa
    auto const& lightData = cache.lightData;
    EXPECT_TRUE(lightData.elementAt<FScene::LIGHT_ENTITY>(0) == entities[0]);

    // the next EXTRA_COUNT lights, by decreasing intensity, are the extra directional
    // lights; the remaining ones are ignored
    ASSERT_EQ(EXTRA_COUNT, cache.extraDirectionalLightCount);
    for (size_t i = 0; i < EXTRA_COUNT; i++) {
        size_t const entity = FScene::DIRECTIONAL_LIGHTS_COUNT + i;
        EXPECT_TRUE(cache.extraDirectionalLightInstances[i] ==
                lcm.getInstance(entities[entity]));
        float3 const d = cache.extraDirectionalLightDirections[i];
        EXPECT_NEAR(directions[entity].x, d.x, 1e-6f);
        EXPECT_NEAR(directions[entity].y, d.y, 1e-6f);
        EXPECT_NEAR(directions[entity].z, d.z, 1e-6f);
    }

    // with a single directional light there are no extras
    for (size_t i = 1; i < LIGHT_COUNT; i++) {
        static_cast<Scene*>(scene)->remove(entities[i]);
    }
    scene->prepare(engine->getJobSystem(), arena, mat4{}, false, cache);
    EXPECT_TRUE(lightData.elementAt<FScene::LIGHT_ENTITY>(0) == entities[0]);
    EXPECT_EQ(0u, cache.extraDirectionalLightCount);

    engine->destroy(view);
    engine->destroy(scene);
    for (auto& e : entities) {
        engine->destroy(e);
        em.destroy(e);
    }
    Engine::destroy((Engine**)&engine);
}

TEST(FilamentTest, SceneCacheUboRowsAreZeroed) {
    FScene::SceneCacheData cache;
    size_t const capacity = 16;
    size_t const bufferSize = FScene::RenderableSoa::getNeededSize(capacity);

    // Leave a dirty block of the same size on the heap, so the allocation below likely reuses it.
    void* const dirty = utils::aligned_alloc(bufferSize,
            std::max(alignof(std::max_align_t), alignof(PerRenderableData)));
    ASSERT_NE(dirty, nullptr);
    memset(dirty, 0xAB, bufferSize);
    utils::aligned_free(dirty);

    cache.resize(1, 1);
    ASSERT_EQ(capacity, cache.renderableData.capacity());

    auto const* const p = reinterpret_cast<uint8_t const*>(
            cache.renderableData.data<FScene::UBO>());
    size_t const size = capacity * sizeof(PerRenderableData);
    EXPECT_TRUE(std::all_of(p, p + size, [](uint8_t const b) { return b == 0; }));
}

namespace {

class SceneCacheTest : public testing::Test {
protected:
    void SetUp() override {
        engine = Engine::create(Engine::Backend::NOOP);
    }

    void TearDown() override {
        cleanupTrackedResources();
        Engine::destroy(&engine);
    }

    void recreateEngine(Engine::Config const& config) {
        cleanupTrackedResources();
        Engine::destroy(&engine);
        engine = Engine::Builder()
                .backend(Engine::Backend::NOOP)
                .config(&config)
                .build();
    }

    Scene* createScene() {
        Scene* const s = engine->createScene();
        mScenes.push_back(s);
        return s;
    }

    View* createView() {
        View* const v = engine->createView();
        mViews.push_back(v);
        return v;
    }

    SkinningBuffer* createSkinningBuffer(uint32_t boneCount) {
        SkinningBuffer* const sb = SkinningBuffer::Builder().boneCount(boneCount).build(*engine);
        mSkinningBuffers.push_back(sb);
        return sb;
    }

    Entity createEntity() {
        Entity const e = engine->getEntityManager().create();
        mEntities.push_back(e);
        return e;
    }

    Entity createRenderable(bool withTransform = true) {
        Entity const e = createEntity();
        if (withTransform) {
            engine->getTransformManager().create(e);
        }
        RenderableManager::Builder(1)
                .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
                .build(*engine, e);
        return e;
    }

    Entity createPointLight(bool withTransform = true, float3 const& position = { 0, 0, 0 }) {
        Entity const e = createEntity();
        if (withTransform) {
            engine->getTransformManager().create(e);
        }
        LightManager::Builder(LightManager::Type::POINT)
                .position(position)
                .intensity(1000.0f)
                .falloff(10.0f)
                .build(*engine, e);
        return e;
    }

    Entity createDirectionalLight(bool withTransform = true,
            LightManager::Type type = LightManager::Type::DIRECTIONAL,
            float intensity = 1000.0f) {
        Entity const e = createEntity();
        if (withTransform) {
            engine->getTransformManager().create(e);
        }
        LightManager::Builder(type)
                .intensity(intensity)
                .direction({ 0, -1, 0 })
                .build(*engine, e);
        return e;
    }

    void prepare(Scene* scene, View* view, mat4 const& worldTransform) {
        downcast(scene)->prepare(downcast(engine)->getJobSystem(), arena, worldTransform,
                false, *downcast(view)->getSceneCache());
    }

    // Attaches a camera to `view`, at z = +5 looking at the origin, so that a unit box at the
    // origin is visible and anything at z > 5 is behind the camera.
    void createCamera(View* view) {
        Entity const e = createEntity();
        Camera* const camera = engine->createCamera(e);
        camera->setProjection(45.0, 1.0, 0.1, 100.0);
        camera->lookAt({ 0, 0, 5 }, { 0, 0, 0 }, { 0, 1, 0 });
        view->setCamera(camera);
        view->setViewport({ 0, 0, 64, 64 });
    }

    // Gives primitive `index` of `builder` its own (never uploaded) vertex and index buffers.
    // The NOOP backend never reads them; what matters is that every build() allocates a fresh
    // FRenderPrimitive array.
    void setGeometry(RenderableManager::Builder& builder, size_t const index) {
        VertexBuffer* const vb = VertexBuffer::Builder()
                .vertexCount(3)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        mVertexBuffers.push_back(vb);
        IndexBuffer* const ib = IndexBuffer::Builder()
                .indexCount(3)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(*engine);
        mIndexBuffers.push_back(ib);
        builder.geometry(index, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 3);
    }

    // Renders one frame of `view` through the whole pipeline (FView::prepare(), culling,
    // RenderPass command generation) with the NOOP backend. Returns false if the frame was skipped.
    bool renderFrame(View* view) {
        if (!mRenderer) {
            mRenderer = engine->createRenderer();
            mSwapChain = engine->createSwapChain(64, 64);
        }
        mVsyncNanos += 16'666'667;
        if (!mRenderer->beginFrame(mSwapChain, mVsyncNanos)) {
            return false;
        }
        mRenderer->render(view);
        mRenderer->endFrame();
        engine->flushAndWait();
        return true;
    }

    // Row of `e` in the View's per-frame RenderableSoa (which FView::prepare() partitions),
    // or 0xFFFFFFFF if it is not there.
    static uint32_t findFrameRow(View* view, Entity const e) {
        auto const& soa = downcast(view)->getRenderableData();
        for (uint32_t i = 0, c = soa.size(); i < c; i++) {
            if (soa.elementAt<FScene::RENDERABLE_ENTITY>(i) == e) {
                return i;
            }
        }
        return 0xFFFFFFFFu;
    }

    static bool hasRenderableRow(View* view, Entity e) {
        return downcast(view)->getSceneCache()->renderableCache.getIndex(e) != 0xFFFFFFFFu;
    }

    static bool hasLightRow(View* view, Entity e) {
        return downcast(view)->getSceneCache()->lightCache.getIndex(e) != 0xFFFFFFFFu;
    }

    static bool hasDirectionalLight(View* view, Entity e) {
        return downcast(view)->getSceneCache()->directionalLights[EntityManager::getIndex(e)];
    }

    void cleanupTrackedResources() {
        if (!engine) {
            return;
        }
        for (View* v : mViews) {
            engine->destroy(v);
        }
        mViews.clear();
        for (Scene* s : mScenes) {
            engine->destroy(s);
        }
        mScenes.clear();
        for (SkinningBuffer* sb : mSkinningBuffers) {
            engine->destroy(sb);
        }
        mSkinningBuffers.clear();
        auto& em = engine->getEntityManager();
        for (Entity const e : mEntities) {
            engine->destroy(e);
            if (em.isAlive(e)) {
                em.destroy(e);
            }
        }
        mEntities.clear();
        // after the renderables that reference them
        for (VertexBuffer* vb : mVertexBuffers) {
            engine->destroy(vb);
        }
        mVertexBuffers.clear();
        for (IndexBuffer* ib : mIndexBuffers) {
            engine->destroy(ib);
        }
        mIndexBuffers.clear();
        if (mRenderer) {
            engine->destroy(mSwapChain);
            engine->destroy(mRenderer);
            mSwapChain = nullptr;
            mRenderer = nullptr;
        }
    }

    // Not identity, so the first prepare() of a fresh cache is a full rebuild (see B2(c)).
    mat4 const T = mat4::translation(double3{ 0, 0, -1 });

    Engine* engine = nullptr;
    LinearAllocatorArena arena{ "SceneCacheTest", 1024 * 1024 };
    std::vector<View*> mViews;
    std::vector<Scene*> mScenes;
    std::vector<SkinningBuffer*> mSkinningBuffers;
    std::vector<Entity> mEntities;
    std::vector<VertexBuffer*> mVertexBuffers;
    std::vector<IndexBuffer*> mIndexBuffers;
    Renderer* mRenderer = nullptr;
    SwapChain* mSwapChain = nullptr;
    uint64_t mVsyncNanos = 0;
};

} // namespace

TEST_F(SceneCacheTest, DestroyedEntityIsEvictedFromAllViews) {
    Scene* scene = createScene();
    View* x = createView();
    View* y = createView();
    x->setScene(scene);
    y->setScene(scene);

    // 1. Prepare X then Y; destroy entities via EntityManager::destroy() while still in Scene.
    Entity const r1 = createRenderable();
    Entity const p1 = createPointLight();
    Entity const d1 = createDirectionalLight();
    scene->addEntity(r1);
    scene->addEntity(p1);
    scene->addEntity(d1);

    prepare(scene, x, T);
    prepare(scene, y, T);
    ASSERT_TRUE(hasRenderableRow(x, r1));
    ASSERT_TRUE(hasRenderableRow(y, r1));
    ASSERT_TRUE(hasLightRow(x, p1));
    ASSERT_TRUE(hasLightRow(y, p1));
    ASSERT_TRUE(hasDirectionalLight(x, d1));
    ASSERT_TRUE(hasDirectionalLight(y, d1));

    engine->getEntityManager().destroy(r1);
    engine->getEntityManager().destroy(p1);
    engine->getEntityManager().destroy(d1);

    prepare(scene, x, T);
    prepare(scene, y, T);
    EXPECT_FALSE(hasRenderableRow(x, r1));
    EXPECT_FALSE(hasRenderableRow(y, r1));
    EXPECT_FALSE(hasLightRow(x, p1));
    EXPECT_FALSE(hasLightRow(y, p1));
    EXPECT_FALSE(hasDirectionalLight(x, d1));
    EXPECT_FALSE(hasDirectionalLight(y, d1));

    engine->destroy(r1);
    engine->destroy(p1);
    engine->destroy(d1);

    // 2. Prepare Y before X, and call engine->destroy(e) before em.destroy(e).
    Entity const r2 = createRenderable();
    scene->addEntity(r2);
    prepare(scene, x, T);
    prepare(scene, y, T);
    ASSERT_TRUE(hasRenderableRow(x, r2));
    ASSERT_TRUE(hasRenderableRow(y, r2));

    engine->destroy(r2);
    engine->getEntityManager().destroy(r2);

    prepare(scene, y, T);
    prepare(scene, x, T);
    EXPECT_FALSE(hasRenderableRow(y, r2));
    EXPECT_FALSE(hasRenderableRow(x, r2));
}

// Removing an entity from the Scene and destroying another one in the same frame, with their
// ids on two different PagedArenaBitset pages, used to evict two unrelated renderables that were
// still in the Scene. PagedArenaBitset::merge() trusted the stale directory entries that
// FScene's per-frame clear() of its pending-destroyed sets leaves behind.
TEST_F(SceneCacheTest, RemoveAndDestroyOnDifferentPagesKeepsOtherEntities) {
    constexpr uint32_t PAGE = 1u << PagedArenaBitset::FILAMENT_PAGE_SHIFT;
    EntityManager& em = engine->getEntityManager();

    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);

    // Entity ids depend on what earlier tests did, so create enough entities to span a few
    // pages, then look for ids that sit at the same offset on two consecutive pages.
    std::vector<Entity> pool(3 * PAGE);
    em.create(pool.size(), pool.data());
    mEntities.insert(mEntities.end(), pool.begin(), pool.end());
    std::vector<uint32_t> indices;
    indices.reserve(pool.size());
    for (Entity const e : pool) {
        indices.push_back(EntityManager::getIndex(e));
    }
    std::sort(indices.begin(), indices.end());
    std::vector<uint32_t> lows; // indices whose counterpart one page up also exists
    for (uint32_t const idx : indices) {
        if (std::binary_search(indices.begin(), indices.end(), idx + PAGE)) {
            if (!lows.empty() && lows.front() / PAGE != idx / PAGE) {
                if (lows.size() >= 4) {
                    break;
                }
                lows.clear();
            }
            lows.push_back(idx);
        }
    }
    ASSERT_GE(lows.size(), 4u);

    // X and D are on page p; E = X + PAGE, Y = D + PAGE, U1 and U2 are on page p + 1.
    Entity const X = em.getEntity(lows[0]);
    Entity const D = em.getEntity(lows[1]);
    Entity const E = em.getEntity(lows[0] + PAGE);
    Entity const Y = em.getEntity(lows[1] + PAGE);
    Entity const U1 = em.getEntity(lows[2] + PAGE);
    Entity const U2 = em.getEntity(lows[3] + PAGE);

    for (Entity const e : { X, E, D, Y }) {
        engine->getTransformManager().create(e);
        RenderableManager::Builder(1)
                .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
                .build(*engine, e);
        scene->addEntity(e);
    }
    prepare(scene, view, T);
    ASSERT_TRUE(hasRenderableRow(view, X));
    ASSERT_TRUE(hasRenderableRow(view, Y));

    // Destroy an unrelated entity on page p + 1 in each of two frames. FScene double-buffers
    // its pending-destroyed set, so both buffers end up cleared with a stale entry for p + 1.
    em.destroy(U1);
    prepare(scene, view, T);
    em.destroy(U2);
    prepare(scene, view, T);

    // In one frame, remove E (page p + 1) from the Scene and destroy D (page p).
    scene->remove(E);
    engine->destroy(D);
    em.destroy(D);
    prepare(scene, view, T);

    EXPECT_FALSE(hasRenderableRow(view, E));
    EXPECT_FALSE(hasRenderableRow(view, D));
    EXPECT_TRUE(hasRenderableRow(view, X));
    EXPECT_TRUE(hasRenderableRow(view, Y));

    // The cache must stay correct on later frames too.
    prepare(scene, view, T);
    EXPECT_TRUE(hasRenderableRow(view, X));
    EXPECT_TRUE(hasRenderableRow(view, Y));
}

TEST_F(SceneCacheTest, SceneSwitchDropsOldSceneRows) {
    Scene* sceneA = createScene();
    Scene* sceneB = createScene();
    View* view = createView();

    Entity const a = createRenderable();
    Entity const pA = createPointLight();
    Entity const sunA = createDirectionalLight();
    Entity const b = createRenderable();
    sceneA->addEntity(a);
    sceneA->addEntity(pA);
    sceneA->addEntity(sunA);
    sceneB->addEntity(b);

    view->setScene(sceneA);
    prepare(sceneA, view, T);
    ASSERT_TRUE(hasRenderableRow(view, a));
    ASSERT_TRUE(hasLightRow(view, pA));
    ASSERT_TRUE(hasDirectionalLight(view, sunA));

    view->setScene(sceneB);
    prepare(sceneB, view, T);
    EXPECT_FALSE(hasRenderableRow(view, a));
    EXPECT_FALSE(hasLightRow(view, pA));
    EXPECT_FALSE(hasDirectionalLight(view, sunA));
    EXPECT_TRUE(hasRenderableRow(view, b));
}

TEST_F(SceneCacheTest, SceneSwitchKeepsSharedEntity) {
    Scene* sceneA = createScene();
    Scene* sceneB = createScene();
    View* view = createView();

    Entity const s = createRenderable();
    sceneA->addEntity(s);
    sceneB->addEntity(s);

    view->setScene(sceneA);
    prepare(sceneA, view, T);
    ASSERT_TRUE(hasRenderableRow(view, s));

    sceneA->remove(s);
    view->setScene(sceneB);
    prepare(sceneB, view, T);
    EXPECT_TRUE(hasRenderableRow(view, s));
}

TEST_F(SceneCacheTest, FreshCacheLoadsExistingEntities) {
    Scene* scene = createScene();
    View* view = createView();

    Entity const e = createRenderable();
    scene->addEntity(e);

    view->setScene(scene);
    prepare(scene, view, mat4{});
    EXPECT_TRUE(hasRenderableRow(view, e));
}

// An Entity destroyed before it is added can never be pruned lazily (its destruction
// notification has already been delivered), so addEntity() / addEntities() must not add it.
TEST_F(SceneCacheTest, AddDestroyedEntityIsNoOp) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& em = engine->getEntityManager();

    Entity const dead = createRenderable();
    Entity const alive = createRenderable();
    engine->destroy(dead);
    em.destroy(dead);

    scene->addEntity(dead);
    scene->addEntity(alive);
    EXPECT_FALSE(scene->hasEntity(dead));
    EXPECT_TRUE(scene->hasEntity(alive));
    EXPECT_EQ(1u, scene->getEntityCount());

    // the batch path skips dead entities too, and re-adding a live one is still idempotent
    Entity const batch[] = { dead, alive };
    scene->addEntities(batch, 2);
    EXPECT_FALSE(scene->hasEntity(dead));
    EXPECT_EQ(1u, scene->getEntityCount());

    // the null Entity is never alive
    scene->addEntity(Entity{});
    EXPECT_FALSE(scene->hasEntity(Entity{}));
    EXPECT_EQ(1u, scene->getEntityCount());

    prepare(scene, view, T);
    EXPECT_FALSE(hasRenderableRow(view, dead));
    EXPECT_TRUE(hasRenderableRow(view, alive));
    EXPECT_EQ(1u, scene->getEntityCount());
}

TEST_F(SceneCacheTest, RemoveAllEntitiesEvictsRows) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();

    Entity const r = createRenderable();
    Entity const p = createPointLight();
    Entity const d = createDirectionalLight();

    // 1. Fast path (same worldTransform).
    scene->addEntity(r);
    scene->addEntity(p);
    scene->addEntity(d);
    prepare(scene, view, T);
    ASSERT_EQ(1u, cache.renderableCache.size());
    ASSERT_EQ(1u, cache.lightCache.size());
    ASSERT_FALSE(cache.directionalLights.empty());

    scene->removeAllEntities();
    prepare(scene, view, T);
    EXPECT_EQ(0u, cache.renderableCache.size());
    EXPECT_EQ(0u, cache.lightCache.size());
    EXPECT_TRUE(cache.directionalLights.empty());

    // 2. Full-rebuild path (different worldRotation).
    mat4 const T2 = mat4::rotation(0.5, double3{ 0, 1, 0 }) * T;
    scene->addEntity(r);
    scene->addEntity(p);
    scene->addEntity(d);
    prepare(scene, view, T);
    ASSERT_EQ(1u, cache.renderableCache.size());
    ASSERT_EQ(1u, cache.lightCache.size());
    ASSERT_FALSE(cache.directionalLights.empty());

    scene->removeAllEntities();
    prepare(scene, view, T2);
    EXPECT_EQ(0u, cache.renderableCache.size());
    EXPECT_EQ(0u, cache.lightCache.size());
    EXPECT_TRUE(cache.directionalLights.empty());

    // 3. Re-add r after removeAllEntities() and before prepare().
    scene->addEntity(r);
    scene->addEntity(p);
    scene->addEntity(d);
    prepare(scene, view, T2);
    scene->removeAllEntities();
    scene->addEntity(r);
    prepare(scene, view, T2);
    EXPECT_TRUE(hasRenderableRow(view, r));
    EXPECT_FALSE(hasLightRow(view, p));
    EXPECT_FALSE(hasDirectionalLight(view, d));
}

TEST_F(SceneCacheTest, SetSkinningBufferUpdatesCache) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& rcm = engine->getRenderableManager();

    SkinningBuffer* sb1 = createSkinningBuffer(256);
    SkinningBuffer* sb2 = createSkinningBuffer(256);

    Entity const e = createEntity();
    engine->getTransformManager().create(e);
    RenderableManager::Builder(1)
            .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
            .enableSkinningBuffers(true)
            .skinning(sb1, 256, 0)
            .build(*engine, e);
    scene->addEntity(e);

    prepare(scene, view, T);
    auto const ri = rcm.getInstance(e);
    auto const handle1 = downcast(rcm).getSkinningBufferInfo(ri).handle;
    uint32_t const idx1 = cache.renderableCache.getIndex(e);
    ASSERT_NE(0xFFFFFFFFu, idx1);
    EXPECT_EQ(handle1,
            cache.renderableCache.getSoA().elementAt<FScene::SKINNING_BUFFER>(idx1).handle);

    rcm.setSkinningBuffer(ri, sb2, 256, 0);
    auto const handle2 = downcast(rcm).getSkinningBufferInfo(ri).handle;
    ASSERT_NE(handle1, handle2);

    prepare(scene, view, T);
    uint32_t const idx2 = cache.renderableCache.getIndex(e);
    ASSERT_NE(0xFFFFFFFFu, idx2);
    EXPECT_EQ(handle2,
            cache.renderableCache.getSoA().elementAt<FScene::SKINNING_BUFFER>(idx2).handle);
}

TEST_F(SceneCacheTest, LightDataCapacityForSimdOverRead) {
    auto roundup4 = [](size_t n) { return (n + 3u) & ~size_t(3u); };

    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();

    for (size_t p = 1; p <= 48; ++p) {
        Entity const e = createPointLight();
        scene->addEntity(e);
        prepare(scene, view, T);
        EXPECT_GT(cache.lightData.capacity(), roundup4(p)) << "p = " << p;
        EXPECT_GE(cache.lightData.capacity(), roundup4(p + 1)) << "p = " << p;
    }
}

// Guards the scratch size invariant asserted in FView::prepareVisibleLights() (debug builds).
// The buffer must hold the directional light slot too, rounded up to 4.
TEST_F(SceneCacheTest, LightDistancesFitScratchBuffer) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    createCamera(view);

    for (size_t p = 1; p <= 8; ++p) {
        scene->addEntity(createPointLight());
        ASSERT_TRUE(renderFrame(view)) << "p = " << p;
        // all lights must be visible, so p = 4 and p = 8 hit the worst case
        EXPECT_EQ(p + FScene::DIRECTIONAL_LIGHTS_COUNT,
                downcast(view)->getSceneCache()->lightData.size()) << "p = " << p;
    }
}

TEST_F(SceneCacheTest, EntitiesWithoutTransformUseIdentity) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& tcm = engine->getTransformManager();
    auto& rcm = engine->getRenderableManager();
    auto& lcm = engine->getLightManager();

    float3 const pos{ 1.0f, 2.0f, 3.0f };
    float3 const expectedPos = (mat4f{ T } * float4{ pos, 1.0f }).xyz;

    Entity const r1 = createRenderable(true);
    tcm.destroy(r1);
    Entity const r2 = createRenderable(true);
    tcm.setTransform(tcm.getInstance(r2), mat4f::translation(float3{ 10.0f, 0.0f, 0.0f }));
    Entity const p = createPointLight(false, pos);
    Entity const sun = createDirectionalLight(false, LightManager::Type::SUN);

    scene->addEntity(r1);
    scene->addEntity(r2);
    scene->addEntity(p);
    scene->addEntity(sun);

    // 1. Full rebuild path (first prepare).
    prepare(scene, view, T);

    uint32_t idxR1 = cache.renderableCache.getIndex(r1);
    ASSERT_NE(0xFFFFFFFFu, idxR1);
    EXPECT_EQ(double3{ 0.0 }, cache.renderableCache.getTranslations()[idxR1]);
    EXPECT_EQ(mat4f{ T }, cache.renderableData.elementAt<FScene::WORLD_TRANSFORM>(idxR1));

    uint32_t idxP = cache.lightCache.getIndex(p);
    ASSERT_NE(0xFFFFFFFFu, idxP);
    EXPECT_EQ(double3{ pos }, cache.lightCache.getTranslations()[idxP]);
    EXPECT_EQ(expectedPos,
            cache.lightData.elementAt<FScene::POSITION_RADIUS>(
                    FScene::DIRECTIONAL_LIGHTS_COUNT + idxP).xyz);

    EXPECT_TRUE(hasDirectionalLight(view, sun));

    // 2. Fast path (same T) after dirtying each entity without a transform.
    rcm.setPriority(rcm.getInstance(r1), 5);
    tcm.destroy(r2);
    lcm.setIntensity(lcm.getInstance(p), 2000.0f);
    lcm.setIntensity(lcm.getInstance(sun), 2000.0f);

    prepare(scene, view, T);

    idxR1 = cache.renderableCache.getIndex(r1);
    ASSERT_NE(0xFFFFFFFFu, idxR1);
    EXPECT_EQ(double3{ 0.0 }, cache.renderableCache.getTranslations()[idxR1]);
    EXPECT_EQ(mat4f{ T }, cache.renderableData.elementAt<FScene::WORLD_TRANSFORM>(idxR1));

    uint32_t const idxR2 = cache.renderableCache.getIndex(r2);
    ASSERT_NE(0xFFFFFFFFu, idxR2);
    EXPECT_EQ(double3{ 0.0 }, cache.renderableCache.getTranslations()[idxR2]);
    EXPECT_EQ(mat4f{ T }, cache.renderableData.elementAt<FScene::WORLD_TRANSFORM>(idxR2));

    idxP = cache.lightCache.getIndex(p);
    ASSERT_NE(0xFFFFFFFFu, idxP);
    EXPECT_EQ(double3{ pos }, cache.lightCache.getTranslations()[idxP]);
    EXPECT_EQ(expectedPos,
            cache.lightData.elementAt<FScene::POSITION_RADIUS>(
                    FScene::DIRECTIONAL_LIGHTS_COUNT + idxP).xyz);

    EXPECT_TRUE(hasDirectionalLight(view, sun));
}

TEST_F(SceneCacheTest, DirectionalLightTies) {
    Engine::Config config{};
    config.enableMultipleDirectionalLights = true;
    recreateEngine(config);
    ASSERT_NE(nullptr, engine);

    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& lcm = engine->getLightManager();

    Entity lights[3] = { createEntity(), createEntity(), createEntity() };
    std::sort(std::begin(lights), std::end(lights), [](Entity a, Entity b) {
        return a.getId() < b.getId();
    });

    for (size_t i = 0; i < 3; ++i) {
        LightManager::ShadowOptions shadowOpts{};
        shadowOpts.screenSpaceContactShadows = (i == 0);
        LightManager::Builder(LightManager::Type::DIRECTIONAL)
                .intensity(1000.0f)
                .direction(normalize(float3{ float(i + 1), -1.0f, 0.0f }))
                .shadowOptions(shadowOpts)
                .build(*engine, lights[i]);
        scene->addEntity(lights[i]);
    }

    prepare(scene, view, T);

    EXPECT_EQ(lights[0], cache.lightData.elementAt<FScene::LIGHT_ENTITY>(0));
    ASSERT_EQ(2u, cache.extraDirectionalLightCount);
    auto const li0 = downcast(lcm).getInstance(lights[0]);
    auto const li1 = downcast(lcm).getInstance(lights[1]);
    auto const li2 = downcast(lcm).getInstance(lights[2]);
    EXPECT_NE(li0, cache.extraDirectionalLightInstances[0]);
    EXPECT_NE(li0, cache.extraDirectionalLightInstances[1]);
    EXPECT_EQ(li1, cache.extraDirectionalLightInstances[0]);
    EXPECT_EQ(li2, cache.extraDirectionalLightInstances[1]);
    EXPECT_TRUE(cache.lightsHaveContactShadows);

    // Enable contact shadows only on non-dominant directional lights, with no punctual lights.
    LightManager::ShadowOptions noContact{};
    noContact.screenSpaceContactShadows = false;
    LightManager::ShadowOptions withContact{};
    withContact.screenSpaceContactShadows = true;
    lcm.setShadowOptions(lcm.getInstance(lights[0]), noContact);
    lcm.setShadowOptions(lcm.getInstance(lights[1]), withContact);
    lcm.setShadowOptions(lcm.getInstance(lights[2]), withContact);

    prepare(scene, view, T);
    EXPECT_EQ(lights[0], cache.lightData.elementAt<FScene::LIGHT_ENTITY>(0));
    EXPECT_FALSE(cache.lightsHaveContactShadows);
}

TEST_F(SceneCacheTest, ConcurrentDestroyAndViewSceneChanges) {
    Scene* sceneA = createScene();
    Scene* sceneB = createScene();
    View* view1 = createView();
    View* view2 = createView();
    auto& em = engine->getEntityManager();

    constexpr size_t kEntityCount = 2048;
    constexpr size_t kRenderableCount = 16;
    std::vector<Entity> entities(kEntityCount);
    em.create(kEntityCount, entities.data());
    mEntities.insert(mEntities.end(), entities.begin(), entities.end());

    for (size_t i = 0; i < kRenderableCount; ++i) {
        engine->getTransformManager().create(entities[i]);
        RenderableManager::Builder(1)
                .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
                .build(*engine, entities[i]);
        sceneA->addEntity(entities[i]);
        sceneB->addEntity(entities[i]);
    }

    View* extraViews[8];
    for (View*& v : extraViews) {
        v = createView();
    }

    view1->setScene(sceneA);
    view2->setScene(sceneB);
    prepare(sceneA, view1, T);
    prepare(sceneB, view2, T);
    for (size_t i = 0; i < kRenderableCount; ++i) {
        ASSERT_TRUE(hasRenderableRow(view1, entities[i]));
        ASSERT_TRUE(hasRenderableRow(view2, entities[i]));
    }

    std::atomic<bool> start{ false };
    std::atomic<bool> done{ false };
    std::thread destroyer([&] {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (Entity const e : entities) {
            em.destroy(1, &e);
        }
        done.store(true, std::memory_order_release);
    });

    start.store(true, std::memory_order_release);
    while (!done.load(std::memory_order_acquire)) {
        for (View* v : extraViews) {
            v->setScene(sceneA);
        }
        view1->setScene(sceneB);
        view1->setScene(nullptr);
        view1->setScene(sceneA);
        for (View* v : extraViews) {
            v->setScene(nullptr);
        }
        Scene* temp = engine->createScene();
        view2->setScene(temp);
        view2->setScene(sceneB);
        engine->destroy(temp);
    }
    destroyer.join();

    view1->setScene(sceneA);
    view2->setScene(sceneB);
    prepare(sceneA, view1, T);
    prepare(sceneB, view2, T);
    for (size_t i = 0; i < kRenderableCount; ++i) {
        EXPECT_FALSE(hasRenderableRow(view1, entities[i]));
        EXPECT_FALSE(hasRenderableRow(view2, entities[i]));
    }
}

TEST_F(SceneCacheTest, DestroyedEntityPrunedOnUnregisterView) {
    Scene* sceneA = createScene();
    Scene* sceneB = createScene();
    View* view1 = createView();
    View* view2 = createView();

    Entity const r1 = createRenderable();
    Entity const r2 = createRenderable();
    sceneA->addEntity(r1);
    sceneA->addEntity(r2);

    view1->setScene(sceneA);
    prepare(sceneA, view1, T);
    ASSERT_TRUE(sceneA->hasEntity(r1));
    ASSERT_TRUE(sceneA->hasEntity(r2));
    ASSERT_EQ(2u, sceneA->getEntityCount());

    // 1. Destroy r1, then detach view1 before prepare() runs on sceneA.
    engine->getEntityManager().destroy(r1);
    view1->setScene(nullptr);
    EXPECT_FALSE(sceneA->hasEntity(r1));
    EXPECT_EQ(1u, sceneA->getEntityCount());

    // Even after another View attaches and prepares sceneA, r1 must not remain in sceneA.
    view2->setScene(sceneA);
    prepare(sceneA, view2, T);
    EXPECT_FALSE(sceneA->hasEntity(r1));
    EXPECT_TRUE(sceneA->hasEntity(r2));
    EXPECT_EQ(1u, sceneA->getEntityCount());

    // 2. Destroy r2, then switch view2 to sceneB before prepare() runs on sceneA.
    engine->getEntityManager().destroy(r2);
    view2->setScene(sceneB);
    prepare(sceneB, view2, T);
    EXPECT_FALSE(sceneA->hasEntity(r2));
    EXPECT_EQ(0u, sceneA->getEntityCount());
}

// The PRIMITIVES column is a Slice into the FRenderPrimitive array owned by the renderable
// component, and it is now cached across frames. Rebuilding a renderable frees that array and
// allocates a new one, so the row must be refreshed before the next frame reads it, all the way
// down to the per-frame SoA that RenderPass consumes.
TEST_F(SceneCacheTest, RebuiltRenderableRefreshesFramePrimitives) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    createCamera(view);
    auto& rcm = engine->getRenderableManager();

    Entity const e = createEntity();
    engine->getTransformManager().create(e);
    scene->addEntity(e);

    auto const rebuild = [&](size_t const primitiveCount) {
        RenderableManager::Builder builder(primitiveCount);
        builder.boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }});
        for (size_t i = 0; i < primitiveCount; i++) {
            setGeometry(builder, i);
        }
        builder.build(*engine, e);
    };

    // Renders a frame, then checks that the row of `e` in the per-frame SoA points to the
    // component's current primitive array, and that the color pass summed the right count.
    auto const renderAndCheck = [&](size_t const primitiveCount) {
        ASSERT_TRUE(renderFrame(view));
        auto const& soa = downcast(view)->getRenderableData();
        uint32_t const row = findFrameRow(view, e);
        ASSERT_NE(0xFFFFFFFFu, row);
        auto const& visible = downcast(view)->getVisibleRenderables();
        ASSERT_TRUE(row >= visible.first && row < visible.last) << "the renderable was culled";

        auto const current = downcast(rcm).getRenderPrimitives(rcm.getInstance(e), 0);
        ASSERT_EQ(primitiveCount, current.size());
        auto const& cached = soa.elementAt<FScene::PRIMITIVES>(row);
        EXPECT_EQ(current.data(), cached.data());
        EXPECT_EQ(current.size(), cached.size());
        // RenderPass::updateSummedPrimitiveCounts() ran on the frame's PRIMITIVES
        EXPECT_EQ(primitiveCount, FScene::getPrimitiveCount(soa, visible.first, visible.last));
    };

    // Built after being added to the Scene: the addComponent() notification brings it in.
    rebuild(1);
    ASSERT_NO_FATAL_FAILURE(renderAndCheck(1));

    // Rebuilding frees the previous FRenderPrimitive array: a stale slice would dangle.
    rebuild(3);
    ASSERT_NO_FATAL_FAILURE(renderAndCheck(3));

    // Shrinking it would also make a stale slice read past the new array.
    rebuild(2);
    ASSERT_NO_FATAL_FAILURE(renderAndCheck(2));
}

// lightsHaveContactShadows is a property of the Scene's lights, not of the lights visible this
// frame, and it is kept up to date through setShadowOptions(), which only notifies the caches when
// the effective (clamped) options actually change.
TEST_F(SceneCacheTest, ContactShadowsFollowSceneLightsAndShadowOptions) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& lcm = engine->getLightManager();
    auto& rcm = engine->getRenderableManager();
    auto& tcm = engine->getTransformManager();

    Entity const r = createRenderable();
    Entity const sun = createDirectionalLight();
    Entity const p = createPointLight();
    scene->addEntity(r);
    scene->addEntity(sun);
    scene->addEntity(p);

    prepare(scene, view, T);
    EXPECT_FALSE(cache.lightsHaveContactShadows);

    auto const li = lcm.getInstance(p);
    LightManager::ShadowOptions options = lcm.getShadowOptions(li);

    // 1. Enabling contact shadows on a positional light notifies, and is picked up.
    options.screenSpaceContactShadows = true;
    lcm.setShadowOptions(li, options);
    EXPECT_TRUE(cache.dirtyEntities[EntityManager::getIndex(p)]);
    prepare(scene, view, T);
    EXPECT_TRUE(cache.lightsHaveContactShadows);

    // 2. Setting the same options again is a no-op: nothing is dirtied.
    lcm.setShadowOptions(li, options);
    EXPECT_FALSE(cache.dirtyEntities[EntityManager::getIndex(p)]);
    EXPECT_FALSE(cache.hasDirtyEntities());

    // 3. Any other field notifies (operator== covers every field), and the comparison is made
    //    after clamping: 4096 clamps to 2048, so going from 2048 to 4096 is a no-op.
    options.mapSize = 2048;
    lcm.setShadowOptions(li, options);
    EXPECT_TRUE(cache.dirtyEntities[EntityManager::getIndex(p)]);
    prepare(scene, view, T);
    EXPECT_TRUE(cache.lightsHaveContactShadows);
    options.mapSize = 4096;
    lcm.setShadowOptions(li, options);
    EXPECT_FALSE(cache.dirtyEntities[EntityManager::getIndex(p)]);

    // 4. The dominant directional light counts too.
    options.screenSpaceContactShadows = false;
    lcm.setShadowOptions(li, options);
    prepare(scene, view, T);
    EXPECT_FALSE(cache.lightsHaveContactShadows);

    auto const sunInstance = lcm.getInstance(sun);
    LightManager::ShadowOptions sunOptions = lcm.getShadowOptions(sunInstance);
    sunOptions.screenSpaceContactShadows = true;
    lcm.setShadowOptions(sunInstance, sunOptions);
    prepare(scene, view, T);
    EXPECT_TRUE(cache.lightsHaveContactShadows);

    // 5. Removing that light from the Scene clears it.
    scene->remove(sun);
    prepare(scene, view, T);
    EXPECT_FALSE(cache.lightsHaveContactShadows);

    // 6. End to end: the flag does not depend on light culling. The point light (radius 10) is
    //    moved to z = +50, behind a camera at z = +5 looking down -z, so it is culled; yet
    //    View::hasContactShadows() is true because a visible renderable and a Scene light both
    //    have contact shadows enabled.
    createCamera(view);
    rcm.setScreenSpaceContactShadows(rcm.getInstance(r), true);
    tcm.setTransform(tcm.getInstance(p), mat4f::translation(float3{ 0, 0, 50 }));
    options.screenSpaceContactShadows = true;
    lcm.setShadowOptions(li, options);
    ASSERT_TRUE(renderFrame(view));
    // the frame's light list was shrunk to the visible lights: only the directional slot is left
    EXPECT_EQ(FScene::DIRECTIONAL_LIGHTS_COUNT, cache.lightData.size());
    EXPECT_TRUE(cache.renderablesHaveContactShadows);
    EXPECT_TRUE(cache.lightsHaveContactShadows);
    EXPECT_TRUE(downcast(view)->hasContactShadows());
}

TEST_F(SceneCacheTest, CameraTranslationSkipsRebuildAndPreservesPrecision) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& tcm = engine->getTransformManager();
    tcm.setAccurateTranslationsEnabled(true);

    Box const aabb{ { 1.25f, -2.5f, 3.75f }, { 4.5f, 5.5f, 6.5f } };
    Entity const r = createEntity();
    tcm.create(r);
    RenderableManager::Builder(1).boundingBox(aabb).build(*engine, r);

    tcm.setTransform(tcm.getInstance(r),
            mat4::translation(double3{ 100000.25, -50000.5, 25000.125 }) *
                    mat4::rotation(0.7, double3{ 0, 1, 0 }) *
                    mat4::scaling(double3{ 1.5, 2.0, 0.5 }));
    mat4 const modelR = tcm.getWorldTransformAccurate(tcm.getInstance(r));

    float3 const localLightPos{ 3.5f, -7.25f, 11.125f };
    Entity const p = createPointLight(true, localLightPos);
    tcm.setTransform(tcm.getInstance(p),
            mat4::translation(double3{ 100005.0, -49995.0, 25010.0 }) *
                    mat4::rotation(-0.35, double3{ 1, 0, 0 }));
    mat4 const modelP = tcm.getWorldTransformAccurate(tcm.getInstance(p));

    Entity const sun = createDirectionalLight(false);

    scene->addEntity(r);
    scene->addEntity(p);
    scene->addEntity(sun);

    mat3 const R1 = mat3::rotation(0.3, double3{ 0, 1, 0 }) *
            mat3::rotation(-0.2, double3{ 1, 0, 0 });
    double3 const cam1{ 100000.0, -50000.0, 25000.0 };
    mat4 const W1 = mat4{ R1 } * mat4::translation(-cam1);

    prepare(scene, view, W1);

    // 1. Pure camera translation does not rebuild the master cache.
    double3 const cam2{ 100010.5, -50003.25, 24990.75 };
    mat4 const W2 = mat4{ R1 } * mat4::translation(-cam2);
    EXPECT_FALSE(downcast(scene)->processDeferredUpdates(W2.upperLeft(), false, cache));

    prepare(scene, view, W2);

    auto const verifyFrameData = [&](mat4 const& W) {
        uint32_t const idxR = cache.renderableCache.getIndex(r);
        ASSERT_NE(0xFFFFFFFFu, idxR);
        mat4f const expectedShaderWorld = mat4f{ W * modelR };
        EXPECT_EQ(expectedShaderWorld,
                cache.renderableData.elementAt<FScene::WORLD_TRANSFORM>(idxR));

        Box const expectedAabb = rigidTransform(aabb, expectedShaderWorld);
        EXPECT_EQ(expectedAabb.center,
                cache.renderableData.elementAt<FScene::WORLD_AABB_CENTER>(idxR));
        EXPECT_EQ(expectedAabb.center.x,
                cache.renderableData.elementAt<FScene::WORLD_AABB_CENTER_X>(idxR));
        EXPECT_EQ(expectedAabb.center.y,
                cache.renderableData.elementAt<FScene::WORLD_AABB_CENTER_Y>(idxR));
        EXPECT_EQ(expectedAabb.center.z,
                cache.renderableData.elementAt<FScene::WORLD_AABB_CENTER_Z>(idxR));
        EXPECT_EQ(expectedAabb.halfExtent,
                cache.renderableData.elementAt<FScene::WORLD_AABB_EXTENT>(idxR));

        uint32_t const idxP = cache.lightCache.getIndex(p);
        ASSERT_NE(0xFFFFFFFFu, idxP);
        uint32_t const lightRow = FScene::DIRECTIONAL_LIGHTS_COUNT + idxP;
        float3 const expectedLightPos = float3((W * (modelP * double4{ localLightPos, 1.0 })).xyz);
        EXPECT_EQ(expectedLightPos,
                cache.lightData.elementAt<FScene::POSITION_RADIUS>(lightRow).xyz);
        EXPECT_EQ(expectedLightPos.x, cache.lightData.elementAt<FScene::POSITION_X>(lightRow));
        EXPECT_EQ(expectedLightPos.y, cache.lightData.elementAt<FScene::POSITION_Y>(lightRow));
        EXPECT_EQ(expectedLightPos.z, cache.lightData.elementAt<FScene::POSITION_Z>(lightRow));
    };

    ASSERT_NO_FATAL_FAILURE(verifyFrameData(W2));

    // 2. Changing the 3x3 rotation of worldTransform triggers a master cache rebuild.
    mat3 const R2 = mat3::rotation(-0.4, double3{ 0, 0, 1 });
    mat4 const W3 = mat4{ R2 } * mat4::translation(-cam2);
    EXPECT_TRUE(downcast(scene)->processDeferredUpdates(W3.upperLeft(), false, cache));

    prepare(scene, view, W3);
    ASSERT_NO_FATAL_FAILURE(verifyFrameData(W3));
    EXPECT_EQ(normalize(mat3f{ R2 } * float3{ 0.0f, -1.0f, 0.0f }),
            cache.lightData.elementAt<FScene::DIRECTION>(0));
}

TEST_F(SceneCacheTest, UnrelatedEntitiesDoNotDirtySceneCache) {
    Scene* scene = createScene();
    View* view = createView();
    view->setScene(scene);
    auto& cache = *downcast(view)->getSceneCache();
    auto& rcm = engine->getRenderableManager();
    auto& lcm = engine->getLightManager();
    auto& tcm = engine->getTransformManager();

    Entity const inScene = createRenderable();
    scene->addEntity(inScene);

    mat4 const T{};
    prepare(scene, view, T);
    EXPECT_FALSE(cache.hasDirtyEntities());

    // Creating or mutating entities outside the scene must not dirty the scene's view cache.
    Entity const outsideRenderable = createRenderable();
    Entity const outsideLight = createPointLight();
    rcm.setAxisAlignedBoundingBox(rcm.getInstance(outsideRenderable),
            Box{ { 0, 0, 0 }, { 2, 2, 2 } });
    lcm.setIntensity(lcm.getInstance(outsideLight), 5000.0f);
    tcm.setTransform(tcm.getInstance(outsideRenderable), mat4f::translation(float3{ 1, 2, 3 }));
    downcast(tcm).ensureWorldTransformsUpToDate();

    EXPECT_FALSE(cache.hasDirtyEntities());
    EXPECT_FALSE(downcast(scene)->processDeferredUpdates(T.upperLeft(), false, cache));

    // Mutating an entity that IS in the scene still marks the cache dirty.
    tcm.setTransform(tcm.getInstance(inScene), mat4f::translation(float3{ 4, 5, 6 }));
    downcast(tcm).ensureWorldTransformsUpToDate();
    EXPECT_TRUE(cache.hasDirtyEntities());
    EXPECT_TRUE(downcast(scene)->processDeferredUpdates(T.upperLeft(), false, cache));
}

TEST_F(SceneCacheTest, SceneHoldsEbrWatermarkAndMultiViewEvictionSurvivesIndexRecycling) {
    Scene* scene = createScene();
    View* viewX = createView();
    View* viewY = createView();
    viewX->setScene(scene);
    viewY->setScene(scene);
    EntityManager& em = engine->getEntityManager();

    // Flush any pending epochs from earlier tests and drain pre-existing free-list entries until
    // EntityManager bump-allocates a fresh generation-0 index (meaning mFreeList.size() < 1024).
    engine->gc();
    engine->gc();
    while (true) {
        Entity const drain = createEntity();
        if (drain.getId() == EntityManager::getIndex(drain)) {
            break;
        }
    }

    Entity const r1 = createRenderable();
    Entity const p1 = createPointLight();
    Entity const d1 = createDirectionalLight();
    scene->addEntity(r1);
    scene->addEntity(p1);
    scene->addEntity(d1);

    prepare(scene, viewX, T);
    prepare(scene, viewY, T);
    ASSERT_TRUE(hasRenderableRow(viewX, r1));
    ASSERT_TRUE(hasRenderableRow(viewY, r1));
    ASSERT_TRUE(hasLightRow(viewX, p1));
    ASSERT_TRUE(hasLightRow(viewY, p1));
    ASSERT_TRUE(hasDirectionalLight(viewX, d1));
    ASSERT_TRUE(hasDirectionalLight(viewY, d1));

    // Create > 2 * MIN_FREE_INDICES (2048) extra entities with higher indices than r1 so that once
    // reclaimed, r1 sits near the front of mFreeList while mFreeList.size() stays well above 1024.
    constexpr size_t kExtraCount = 2200;
    std::vector<Entity> extras(kExtraCount);
    em.create(kExtraCount, extras.data());
    mEntities.insert(mEntities.end(), extras.begin(), extras.end());

    std::unordered_set<uint32_t> destroyedIndices;
    destroyedIndices.insert(EntityManager::getIndex(r1));
    destroyedIndices.insert(EntityManager::getIndex(p1));
    destroyedIndices.insert(EntityManager::getIndex(d1));
    for (Entity const e : extras) {
        destroyedIndices.insert(EntityManager::getIndex(e));
    }

    // Destroy component data, then destroy the entities in EntityManager.
    engine->destroy(r1);
    engine->destroy(p1);
    engine->destroy(d1);
    em.destroy(r1);
    em.destroy(p1);
    em.destroy(d1);
    em.destroy(extras.size(), extras.data());

    // Seal the epoch and attempt reclamation directly on EntityManager WITHOUT running FScene::gc()
    // or prepare(): Scene's component manager must hold the EBR watermark so none of the 2203
    // destroyed indices can be recycled (even across 1050 > MIN_FREE_INDICES allocations).
    em.advanceEpoch();
    em.reclaimSafeEpochs();
    for (size_t i = 0; i < 1050; ++i) {
        Entity const probe = createEntity();
        EXPECT_EQ(0u, destroyedIndices.count(EntityManager::getIndex(probe)));
    }

    // Now run FEngine::gc() WITHOUT calling prepare() on viewY. FScene::gc() evicts r1/p1/d1 from
    // Scene AND immediately evicts them from all attached View caches (including inactive viewY),
    // then advances its EBR watermark so EntityManager can recycle their 17-bit indices.
    engine->gc();
    EXPECT_FALSE(scene->hasEntity(r1));
    EXPECT_FALSE(hasRenderableRow(viewY, r1));
    EXPECT_FALSE(hasLightRow(viewY, p1));
    EXPECT_FALSE(hasDirectionalLight(viewY, d1));

    // Allocate until we obtain a recycled entity reusing r1's 17-bit index (guaranteed within 1025
    // allocations since r1 has the smallest index among the 2203 newly reclaimed indices).
    Entity r1Recycled;
    for (size_t i = 0; i < 1100; ++i) {
        Entity const candidate = createEntity();
        if (EntityManager::getIndex(candidate) == EntityManager::getIndex(r1)) {
            r1Recycled = candidate;
            break;
        }
    }
    ASSERT_FALSE(r1Recycled.isNull());
    EXPECT_NE(r1Recycled, r1);

    // Attach a new renderable to r1Recycled, add to Scene, and finally prepare inactive viewY.
    engine->getTransformManager().create(r1Recycled);
    RenderableManager::Builder(1)
            .boundingBox({{ -1, -1, -1 }, { 1, 1, 1 }})
            .build(*engine, r1Recycled);
    scene->addEntity(r1Recycled);

    prepare(scene, viewY, T);
    EXPECT_FALSE(hasRenderableRow(viewY, r1));
    EXPECT_TRUE(hasRenderableRow(viewY, r1Recycled));
}

TEST_F(SceneCacheTest, SoaCacheEntityInstanceMapInvariants) {
    EntityManager& em = engine->getEntityManager();
    FScene::SceneCacheData::RenderableCache cache;

    // 1. Empty cache and null entity return 0xFFFFFFFFu.
    EXPECT_EQ(0u, cache.size());
    EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(Entity{}));

    // 2. Multi-page acquire (> 2 * 1024 entries per page) with 0-based row indices. The Extra
    //    (PrevTransform) only exists when motion vectors are compiled in.
    constexpr size_t kCount = 2500;
    std::vector<Entity> entities(kCount);
    em.create(kCount, entities.data());
    mEntities.insert(mEntities.end(), entities.begin(), entities.end());

    // Unallocated page query before insertion returns 0xFFFFFFFFu.
    for (size_t i = 0; i < kCount; ++i) {
        EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(entities[i]));
    }

    for (size_t i = 0; i < kCount; ++i) {
        double3 const t{ double(i), double(i * 2), double(i * 3) };
        auto const [idx, inserted] = cache.acquire(entities[i], t);
        ASSERT_TRUE(inserted);
        ASSERT_EQ(uint32_t(i), idx);
        // A new row has its EntityColumn populated by acquire() itself.
        EXPECT_EQ(entities[i], cache.getSoA().elementAt<FScene::RENDERABLE_ENTITY>(idx));
        cache.getSoA().elementAt<FScene::USER_DATA>(idx) = float(i + 100);
#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS)
        cache.extraAt(idx) = PrevTransform{
            mat4f::translation(float3{ float(i), 0.0f, 0.0f }),
            float3{ float(i), 1.0f, 2.0f }
        };
#endif
    }
    EXPECT_EQ(kCount, cache.size());

    // 3. Re-acquiring existing entities returns { idx, false } and updates translation in-place.
    for (size_t i = 0; i < kCount; ++i) {
        EXPECT_EQ(uint32_t(i), cache.getIndex(entities[i]));
        double3 const updatedT{ double(i + 10), double(i + 20), double(i + 30) };
        auto const [idx, inserted] = cache.acquire(entities[i], updatedT);
        EXPECT_FALSE(inserted);
        EXPECT_EQ(uint32_t(i), idx);
        EXPECT_EQ(updatedT, cache.getTranslations()[idx]);
        EXPECT_EQ(float(i + 100), cache.getSoA().elementAt<FScene::USER_DATA>(idx));
#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS)
        EXPECT_EQ(float(i), cache.extraAt(idx).lo.x);
#endif
    }

    // 4. Forged/stale generation sharing the same 17-bit index must miss getIndex() and remove().
    Entity const target = entities[0];
    uint32_t const forgedId = target.getId() ^ (1u << FILAMENT_GENERATION_SHIFT);
    Entity const forged = Entity::import(static_cast<int32_t>(forgedId));
    ASSERT_EQ(EntityManager::getIndex(target), EntityManager::getIndex(forged));
    ASSERT_NE(target, forged);
    EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(forged));
    cache.remove(forged);
    EXPECT_EQ(kCount, cache.size());
    EXPECT_EQ(0u, cache.getIndex(target));

    // 5. Swap-and-pop removal from front (row 0) migrates the last row into row 0.
    Entity const lastEntity = entities[kCount - 1];
    cache.remove(target);
    EXPECT_EQ(kCount - 1, cache.size());
    EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(target));
    EXPECT_EQ(0u, cache.getIndex(lastEntity));
    EXPECT_EQ(lastEntity, cache.getSoA().elementAt<FScene::RENDERABLE_ENTITY>(0));
    EXPECT_EQ(float(kCount - 1 + 100), cache.getSoA().elementAt<FScene::USER_DATA>(0));
    EXPECT_EQ((double3{ double(kCount - 1 + 10), double(kCount - 1 + 20), double(kCount - 1 + 30) }),
            cache.getTranslations()[0]);
#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS)
    EXPECT_EQ(float(kCount - 1), cache.extraAt(0).lo.x);
#endif

    // 6. Removing the current last row pops without swapping.
    Entity const newLast = cache.getSoA().elementAt<FScene::RENDERABLE_ENTITY>(cache.size() - 1);
    cache.remove(newLast);
    EXPECT_EQ(kCount - 2, cache.size());
    EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(newLast));
    EXPECT_EQ(0u, cache.getIndex(lastEntity));

    // 7. clear() resets all rows and map entries.
    cache.clear();
    EXPECT_EQ(0u, cache.size());
    for (Entity const e : entities) {
        EXPECT_EQ(0xFFFFFFFFu, cache.getIndex(e));
    }
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
