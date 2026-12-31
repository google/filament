/*
 * Copyright 2022 The Android Open Source Project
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

#include <ktxreader/Ktx1Reader.h>
#include <ktxreader/Ktx2Reader.h>

#include <filament/Engine.h>
#include <filament/Texture.h>

#include <gtest/gtest.h>
#include <utils/Path.h>

#include <fstream>
#include <vector>

using namespace filament;
using namespace std;

using utils::Path;

class KtxReaderTest : public testing::Test {
protected:
    void SetUp() override {
        engine = Engine::create(Engine::Backend::NOOP);
    }

    void TearDown() override {
        Engine::destroy(&engine);
    }

    Engine* engine = nullptr;
};

static vector<uint8_t> readFile(const Path& inputPath) {
    std::ifstream file(inputPath, ios::binary);
    return vector<uint8_t>((istreambuf_iterator<char>(file)), {});
}

static void patchKtx2Dimension(vector<uint8_t>& data, size_t offset, uint32_t value) {
    data[offset + 0] = static_cast<uint8_t>(value & 0xffu);
    data[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xffu);
    data[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xffu);
    data[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xffu);
}

TEST_F(KtxReaderTest, Ktx1) {
    const utils::Path parent = Path::getCurrentExecutable().getParent();
    const auto contents = readFile(parent + "lightroom_ibl.ktx");
    ASSERT_EQ(contents.size(), 129368);

    image::Ktx1Bundle bundle(contents.data(), contents.size());

    Texture* tex = ktxreader::Ktx1Reader::createTexture(engine, bundle, false,
            [](void* userdata) {  /* */ }, nullptr);

    ASSERT_NE(tex, nullptr);
    ASSERT_EQ(tex->getWidth(), 64);
    ASSERT_EQ(tex->getHeight(), 64);

    engine->destroy(tex);
}

TEST_F(KtxReaderTest, Ktx2) {
    const utils::Path parent = Path::getCurrentExecutable().getParent();
    const auto contents = readFile(parent + "color_grid_uastc_zstd.ktx2");
    ASSERT_EQ(contents.size(), 170512);

    ktxreader::Ktx2Reader reader(*engine);

    reader.requestFormat(Texture::InternalFormat::DXT5_SRGBA);
    reader.requestFormat(Texture::InternalFormat::DXT5_RGBA);

    // Uncompressed formats are lower priority, so they get added last.
    reader.requestFormat(Texture::InternalFormat::SRGB8_A8);
    reader.requestFormat(Texture::InternalFormat::RGBA8);

    Texture* tex = reader.load(contents.data(), contents.size(),
            ktxreader::Ktx2Reader::TransferFunction::sRGB);

    ASSERT_NE(tex, nullptr);
    ASSERT_EQ(tex->getFormat(), Texture::InternalFormat::DXT5_SRGBA);
    ASSERT_EQ(tex->getWidth(), 1024);

    engine->destroy(tex);
}

TEST_F(KtxReaderTest, Ktx2OffGridFallback) {
    const utils::Path parent = Path::getCurrentExecutable().getParent();
    const auto aligned = readFile(parent + "color_grid_uastc_zstd.ktx2");
    ASSERT_EQ(aligned.size(), 170512);

    // KTX2 header offsets: pixelWidth at byte 20, pixelHeight at byte 24 (little-endian uint32).
    // Off-grid width (1023 is not divisible by 4) should skip DXT5_SRGBA and fall back to SRGB8_A8.
    {
        auto offGridWidth = aligned;
        patchKtx2Dimension(offGridWidth, 20, 1023);

        ktxreader::Ktx2Reader reader(*engine);
        reader.requestFormat(Texture::InternalFormat::DXT5_SRGBA);
        reader.requestFormat(Texture::InternalFormat::SRGB8_A8);

        Texture* tex = reader.load(offGridWidth.data(), offGridWidth.size(),
                ktxreader::Ktx2Reader::TransferFunction::sRGB);

        ASSERT_NE(tex, nullptr);
        ASSERT_EQ(tex->getFormat(), Texture::InternalFormat::SRGB8_A8);
        ASSERT_EQ(tex->getWidth(), 1023);
        ASSERT_EQ(tex->getHeight(), 1024);

        engine->destroy(tex);
    }

    // Off-grid height (1022 is not divisible by 4) should skip DXT5_SRGBA and fall back to SRGB8_A8.
    {
        auto offGridHeight = aligned;
        patchKtx2Dimension(offGridHeight, 24, 1022);

        ktxreader::Ktx2Reader reader(*engine);
        reader.requestFormat(Texture::InternalFormat::DXT5_SRGBA);
        reader.requestFormat(Texture::InternalFormat::SRGB8_A8);

        Texture* tex = reader.load(offGridHeight.data(), offGridHeight.size(),
                ktxreader::Ktx2Reader::TransferFunction::sRGB);

        ASSERT_NE(tex, nullptr);
        ASSERT_EQ(tex->getFormat(), Texture::InternalFormat::SRGB8_A8);
        ASSERT_EQ(tex->getWidth(), 1024);
        ASSERT_EQ(tex->getHeight(), 1022);

        engine->destroy(tex);
    }

    // Off-grid dimensions with only compressed formats requested should fail cleanly.
    {
        auto offGridWidth = aligned;
        patchKtx2Dimension(offGridWidth, 20, 1023);

        ktxreader::Ktx2Reader reader(*engine, /* quiet = */ true);
        reader.requestFormat(Texture::InternalFormat::DXT5_SRGBA);

        Texture* tex = reader.load(offGridWidth.data(), offGridWidth.size(),
                ktxreader::Ktx2Reader::TransferFunction::sRGB);

        ASSERT_EQ(tex, nullptr);
    }
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
