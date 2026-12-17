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

#include "opengl/GLUtils.h"

#include <gtest/gtest.h>

#include <array>

#include <stddef.h>

namespace test {

using namespace filament::backend;

TEST(OpenGLContextLostTest, GetGLErrorStringContextLost) {
    EXPECT_EQ(GLUtils::getGLErrorString(GL_CONTEXT_LOST), "GL_CONTEXT_LOST");
}

TEST(OpenGLContextLostTest, DrainGlErrorsForContextLost) {
    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_NO_ERROR;
        });
        EXPECT_EQ(err, GL_NO_ERROR);
        EXPECT_EQ(calls, 1);
    }

    {
        std::array<GLenum, 2> const queue = { GL_INVALID_OPERATION, GL_NO_ERROR };
        size_t index = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            return queue[index++];
        });
        EXPECT_EQ(err, GL_INVALID_OPERATION);
        EXPECT_EQ(index, 2u);
    }

    {
        // ANGLE returns errors in ascending enum order, so GL_CONTEXT_LOST can follow other errors.
        std::array<GLenum, 4> const queue = {
                GL_INVALID_VALUE, GL_INVALID_OPERATION, GL_CONTEXT_LOST, GL_NO_ERROR };
        size_t index = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            return queue[index++];
        });
        EXPECT_EQ(err, GL_CONTEXT_LOST);
        EXPECT_EQ(index, 3u);
    }

    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_CONTEXT_LOST;
        });
        EXPECT_EQ(err, GL_CONTEXT_LOST);
        EXPECT_EQ(calls, 1);
    }

    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_INVALID_OPERATION;
        });
        EXPECT_EQ(err, GL_INVALID_OPERATION);
        EXPECT_EQ(calls, 16);
    }
}

} // namespace test
