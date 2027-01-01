/*
 * Copyright 2020 The Android Open Source Project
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

#include <camutils/Bookmark.h>
#include <camutils/Manipulator.h>

#include <math/scalar.h>
#include <math/vec2.h>
#include <math/vec3.h>

#include <gtest/gtest.h>

#include <cmath>

using namespace filament::math;

namespace camutils = filament::camutils;

using CamManipulator = camutils::Manipulator<float>;

class CamUtilsTest : public testing::Test {};

#define EXPECT_VEC_EQ(a, x, y, z) expectVecEq(a, {x, y, z}, __LINE__)

static void expectVecEq(float3 a, float3 b, int line) {
    EXPECT_FLOAT_EQ(a.x, b.x);
    EXPECT_FLOAT_EQ(a.y, b.y);
    EXPECT_FLOAT_EQ(a.z, b.z);
}

// Returns the position of the given point in the viewport, which must be 256x256 with the default
// field of view.
static float2 projectToViewport(CamManipulator const& manip, float3 point) {
    float3 eye, target, up;
    manip.getLookAt(&eye, &target, &up);
    const float3 gaze = normalize(target - eye);
    const float3 right = normalize(cross(gaze, up));
    const float3 v = point - eye;
    const float2 ndc = float2(dot(v, right), dot(v, cross(right, gaze))) /
            (dot(v, gaze) * std::tan(33.0f * f::DEG_TO_RAD * 0.5f));
    return (ndc + 1.0f) * 128.0f - 0.5f;
}

// Checks that the point under the cursor stays there while panning.
static void expectPanFollowsCursor(CamManipulator& manip, int2 from, float3 grabbed) {
    const float2 start = projectToViewport(manip, grabbed);
    EXPECT_NEAR(start.x, from.x, 0.1f);
    EXPECT_NEAR(start.y, from.y, 0.1f);

    manip.grabBegin(from.x, from.y, manip.getMode() == camutils::Mode::ORBIT);
    manip.grabUpdate(from.x + 20, from.y - 30);
    manip.grabEnd();

    const float2 end = projectToViewport(manip, grabbed);
    EXPECT_NEAR(end.x, from.x + 20, 0.1f);
    EXPECT_NEAR(end.y, from.y - 30, 0.1f);
}

TEST_F(CamUtilsTest, Orbit) {

    float3 eye, targetPosition, up;

    CamManipulator* orbit = CamManipulator::Builder()
        .viewport(256, 256)
        .targetPosition(0, 0, 0)
        .upVector(0, 1, 0)
        .zoomSpeed(0.01)
        .orbitHomePosition(0, 0, 4)
        .orbitSpeed(1, 1)
        .build(camutils::Mode::ORBIT);

    orbit->getLookAt(&eye, &targetPosition, &up);
    EXPECT_VEC_EQ(eye, 0, 0, 4);
    EXPECT_VEC_EQ(targetPosition, 0, 0, 0);
    EXPECT_VEC_EQ(up, 0, 1, 0);

    orbit->grabBegin(100, 100, false);
    orbit->grabUpdate(200, 100);
    orbit->grabEnd();

    orbit->getLookAt(&eye, &targetPosition, &up);
    EXPECT_VEC_EQ(eye, 2.0254626, 0, 3.4492755);
    EXPECT_VEC_EQ(targetPosition, 1.519097, 0, 2.5869565);
    EXPECT_VEC_EQ(up, 0, 1, 0);

    delete orbit;
}

TEST_F(CamUtilsTest, Map) {

    float3 eye, targetPosition, up;

    CamManipulator* map = CamManipulator::Builder()
        .viewport(256, 256)
        .targetPosition(0, 0, 0)
        .zoomSpeed(0.01)
        .orbitHomePosition(0, 0, 4)
        .build(camutils::Mode::MAP);

    delete map;
}

TEST_F(CamUtilsTest, OrbitPanFollowsCursor) {
    const float3 targets[] = { {0, 0, 0}, {0, 0, -4}, {0, 0, 4}, {3, 5, -2} };
    for (const float3 target : targets) {
        for (int yaw : { 0, 60, 120, 180 }) {
            for (int pitch : { -80, -30, 0, 60 }) {
                SCOPED_TRACE(testing::Message() << "target " << target.x << " " << target.y << " "
                        << target.z << " yaw " << yaw << " pitch " << pitch);

                CamManipulator* orbit = CamManipulator::Builder()
                    .viewport(256, 256)
                    .targetPosition(target.x, target.y, target.z)
                    .orbitHomePosition(target.x, target.y, target.z + 5)
                    .orbitSpeed(f::DEG_TO_RAD, f::DEG_TO_RAD)
                    .build(camutils::Mode::ORBIT);

                orbit->grabBegin(0, 0, false);
                orbit->grabUpdate(-yaw, -pitch);
                orbit->grabEnd();

                // The grabbed point is on the ground plane, which goes through the target and faces
                // the home position. From behind the plane, it is as deep as the target.
                float3 grabbed;
                if (!orbit->raycast(128, 128, &grabbed)) {
                    float3 origin, dir, eye, lookat, up;
                    orbit->getRay(128, 128, &origin, &dir);
                    orbit->getLookAt(&eye, &lookat, &up);
                    const float3 gaze = normalize(lookat - eye);
                    grabbed = origin + dir * (dot(target - eye, gaze) / dot(dir, gaze));
                }
                EXPECT_LT(distance(grabbed, target), 0.1f);

                expectPanFollowsCursor(*orbit, { 128, 128 }, grabbed);
                delete orbit;
            }
        }
    }
}

TEST_F(CamUtilsTest, MapPanFollowsCursor) {
    CamManipulator* map = CamManipulator::Builder()
        .viewport(256, 256)
        .targetPosition(0, 0, 0)
        .groundPlane(0, 0, 1, 0)
        .build(camutils::Mode::MAP);

    float3 grabbed;
    ASSERT_TRUE(map->raycast(60, 200, &grabbed));
    expectPanFollowsCursor(*map, { 60, 200 }, grabbed);

    delete map;
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
