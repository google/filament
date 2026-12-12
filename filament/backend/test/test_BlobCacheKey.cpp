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

#include "BlobCacheKey.h"

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace filament::backend {

namespace {

using SpecConstant = Program::SpecializationConstant;
using SpecConstants = BlobCacheKey::SpecializationConstants;

// Writes `value` into `dst` such that every byte of the variant's object representation that
// is not part of its value (unused union bytes, padding) is set to `fill`. This simulates
// spec constants coming from uninitialized memory.
void putWithGarbage(SpecConstant* dst, unsigned char fill, SpecConstant const& value) {
    alignas(SpecConstant) unsigned char storage[sizeof(SpecConstant)];
    std::memset(storage, fill, sizeof(storage));
    new (storage) SpecConstant(value);
    // SpecConstant is trivially copyable, so copying its object representation is well-defined.
    std::memcpy(static_cast<void*>(dst), storage, sizeof(SpecConstant));
}

SpecConstants makeConstants(unsigned char fill) {
    SpecConstants constants(5);
    putWithGarbage(&constants[0], fill, SpecConstant{ true });
    putWithGarbage(&constants[1], fill, SpecConstant{ int32_t(42) });
    putWithGarbage(&constants[2], fill, SpecConstant{ 1.5f });
    putWithGarbage(&constants[3], fill, SpecConstant{ false });
    putWithGarbage(&constants[4], fill, SpecConstant{ int32_t(-1) });
    return constants;
}

bool sameBytes(BlobCacheKey const& a, BlobCacheKey const& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

BlobCacheKey makeKey(uint64_t id, SpecConstant const& value) {
    SpecConstants constants(1);
    constants[0] = value;
    return { id, constants };
}

} // namespace

static_assert(std::is_trivially_copyable_v<Program::SpecializationConstant>,
        "putWithGarbage() relies on SpecializationConstant being trivially copyable");

TEST(BlobCacheKeyTest, DefaultIsEmpty) {
    BlobCacheKey const key;
    EXPECT_FALSE(key);
    EXPECT_EQ(key.size(), 0u);
    EXPECT_EQ(key.data(), nullptr);
}

TEST(BlobCacheKeyTest, SizeIsHeaderPlusEightBytesPerConstant) {
    BlobCacheKey const empty{ 1, SpecConstants{} };
    EXPECT_TRUE(empty);
    EXPECT_EQ(empty.size(), sizeof(uint64_t));

    BlobCacheKey const key{ 1, makeConstants(0) };
    EXPECT_EQ(key.size(), sizeof(uint64_t) + 5 * 2 * sizeof(uint32_t));
}

// The key is hashed/compared as raw bytes by the platform blob cache. Bytes of the
// std::variant that are not part of its value must never leak into the key.
TEST(BlobCacheKeyTest, BytesIgnoreVariantGarbage) {
    BlobCacheKey const a{ 0x1234, makeConstants(0xAA) };
    BlobCacheKey const b{ 0x1234, makeConstants(0x55) };
    BlobCacheKey const c{ 0x1234, makeConstants(0x00) };
    EXPECT_TRUE(sameBytes(a, b));
    EXPECT_TRUE(sameBytes(a, c));
}

TEST(BlobCacheKeyTest, ExpectedLayout) {
    SpecConstants constants(3);
    constants[0] = SpecConstant{ true };
    constants[1] = SpecConstant{ int32_t(42) };
    constants[2] = SpecConstant{ 1.5f };
    BlobCacheKey const key{ 0x1122334455667788ull, constants };

    struct Expected {
        uint64_t id;
        uint32_t entries[6];
    } expected{};
    static_assert(sizeof(Expected) == sizeof(uint64_t) + 6 * sizeof(uint32_t));
    expected.id = 0x1122334455667788ull;
    expected.entries[0] = 2;            // bool
    expected.entries[1] = 1;            // true
    expected.entries[2] = 0;            // int32_t
    expected.entries[3] = 42;
    expected.entries[4] = 1;            // float
    float const f = 1.5f;
    std::memcpy(&expected.entries[5], &f, sizeof(f));

    ASSERT_EQ(key.size(), sizeof(Expected));
    EXPECT_EQ(std::memcmp(key.data(), &expected, sizeof(Expected)), 0);
}

TEST(BlobCacheKeyTest, DifferentInputsGiveDifferentKeys) {
    BlobCacheKey const base = makeKey(1, SpecConstant{ int32_t(1) });

    // same value, different id
    EXPECT_FALSE(sameBytes(base, makeKey(2, SpecConstant{ int32_t(1) })));
    // different value
    EXPECT_FALSE(sameBytes(base, makeKey(1, SpecConstant{ int32_t(2) })));
    // same raw bits (1), but a different type must not collide
    EXPECT_FALSE(sameBytes(base, makeKey(1, SpecConstant{ true })));
    // true vs false
    EXPECT_FALSE(sameBytes(makeKey(1, SpecConstant{ true }), makeKey(1, SpecConstant{ false })));
    // identical inputs give identical keys
    EXPECT_TRUE(sameBytes(base, makeKey(1, SpecConstant{ int32_t(1) })));
}

TEST(BlobCacheKeyTest, CopyAndMove) {
    BlobCacheKey original = makeKey(7, SpecConstant{ 3.0f });
    size_t const size = original.size();

    BlobCacheKey const copy = original;
    EXPECT_TRUE(sameBytes(copy, original));

    BlobCacheKey moved = std::move(original);
    EXPECT_EQ(moved.size(), size);
    EXPECT_TRUE(sameBytes(moved, copy));
    EXPECT_FALSE(original); // NOLINT(bugprone-use-after-move): moved-from key must be empty

    BlobCacheKey assigned;
    assigned = std::move(moved);
    EXPECT_TRUE(sameBytes(assigned, copy));
}

namespace {

Program makeProgram(char const* vs, char const* fs) {
    Program program;
    program.shader(ShaderStage::VERTEX, vs, std::strlen(vs) + 1);
    program.shader(ShaderStage::FRAGMENT, fs, std::strlen(fs) + 1);
    return program;
}

constexpr char const* VS = "#version 300 es\nvoid main() { gl_Position = vec4(0.0); }\n";
constexpr char const* FS = "#version 300 es\nout highp vec4 c;\nvoid main() { c = vec4(1.0); }\n";

} // namespace

TEST(BlobCacheKeyTest, ProgramIdIsDeterministic) {
    EXPECT_EQ(BlobCacheKey::computeProgramId(makeProgram(VS, FS)),
            BlobCacheKey::computeProgramId(makeProgram(VS, FS)));
}

TEST(BlobCacheKeyTest, ProgramIdTracksContent) {
    uint64_t const base = BlobCacheKey::computeProgramId(makeProgram(VS, FS));

    // a single character change in either stage
    EXPECT_NE(base, BlobCacheKey::computeProgramId(makeProgram(VS,
            "#version 300 es\nout highp vec4 c;\nvoid main() { c = vec4(0.0); }\n")));
    EXPECT_NE(base, BlobCacheKey::computeProgramId(makeProgram(
            "#version 300 es\nvoid main() { gl_Position = vec4(1.0); }\n", FS)));

    // swapping stages must not collide
    EXPECT_NE(base, BlobCacheKey::computeProgramId(makeProgram(FS, VS)));
}

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
namespace {

// Minimal zero-dependency builder producing valid 8-byte-aligned filair::UirPackageView payloads
// with arbitrary EntryRecord::specConstStart/Count slices for surgical BlobCacheKey testing.
class SyntheticUirBuilder {
public:
    uint16_t addSpecBool(uint16_t const specId) {
        filair::ConstRecord cr{};
        cr.kind = uint8_t(filair::ConstKind::SpecBool);
        cr.arity = 0u;
        cr.typeId = filair::TYPE_BOOL;
        cr.specIdOrOp = specId;
        cr.payloadIdx = 0u;
        uint16_t const cid = uint16_t(filair::kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return cid;
    }

    uint16_t addSpecInt(uint16_t const specId) {
        uint16_t const litIdx = uint16_t(mLit32.size());
        mLit32.push_back(0u);
        filair::ConstRecord cr{};
        cr.kind = uint8_t(filair::ConstKind::SpecScalar);
        cr.arity = 0u;
        cr.typeId = filair::TYPE_INT;
        cr.specIdOrOp = specId;
        cr.payloadIdx = litIdx;
        uint16_t const cid = uint16_t(filair::kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return cid;
    }

    uint16_t addSpecFloat(uint16_t const specId) {
        uint16_t const litIdx = uint16_t(mLit32.size());
        mLit32.push_back(0u);
        filair::ConstRecord cr{};
        cr.kind = uint8_t(filair::ConstKind::SpecScalar);
        cr.arity = 0u;
        cr.typeId = filair::TYPE_FLOAT;
        cr.specIdOrOp = specId;
        cr.payloadIdx = litIdx;
        uint16_t const cid = uint16_t(filair::kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return cid;
    }

    uint16_t addNonSpecInt() {
        uint16_t const litIdx = uint16_t(mLit32.size());
        mLit32.push_back(0u);
        filair::ConstRecord cr{};
        cr.kind = uint8_t(filair::ConstKind::Scalar32);
        cr.arity = 0u;
        cr.typeId = filair::TYPE_INT;
        cr.specIdOrOp = 0u;
        cr.payloadIdx = litIdx;
        uint16_t const cid = uint16_t(filair::kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return cid;
    }

    uint32_t addEntry(uint8_t const stage, std::vector<uint16_t> const& specConstIds,
            uint32_t const featureFlags = filair::FEAT_NONE, uint32_t const extraOobCount = 0u) {
        uint32_t const entryIdx = uint32_t(mEntries.size());
        uint32_t const specStart = uint32_t(mConstChildren.size());
        mConstChildren.insert(mConstChildren.end(), specConstIds.begin(), specConstIds.end());

        filair::EntryRecord entry{};
        entry.shaderModel = 1u;
        entry.stage = stage;
        entry.variant = uint8_t(entryIdx & 0x3Fu);
        entry.supportedApiMask = uint8_t(filair::API_OPENGL);
        entry.rootFuncId = 0u;
        entry.ifaceCount = 0u;
        entry.ifaceStart = 0u;
        entry.featureFlags = featureFlags;
        entry.specConstStart = specStart;
        entry.specConstCount = uint16_t(specConstIds.size() + extraOobCount);
        entry.reserved0 = 0u;
        entry.auxMetaIdx = 0xFFFFu;
        entry.reserved1 = 0u;
        entry.contentHash32 = entryIdx + 1u;
        mEntries.push_back(entry);
        return entryIdx;
    }

    std::shared_ptr<const filair::UirPackageView> build() const {
        struct OwnedUirPackage {
            std::vector<uint64_t> storage;
            filair::UirPackageView view;
        };

        std::vector<uint8_t> buf(sizeof(filair::UirHeader), 0u);
        auto padTo = [&](size_t const align) {
            while ((buf.size() & (align - 1u)) != 0u) {
                buf.push_back(0u);
            }
        };
        auto appendBytes = [&](void const* data, size_t const size) {
            if (size == 0u) {
                return;
            }
            auto const* bytes = static_cast<uint8_t const*>(data);
            buf.insert(buf.end(), bytes, bytes + size);
        };
        auto appendU32 = [&](uint32_t const v) { appendBytes(&v, sizeof(v)); };
        auto appendU64 = [&](uint64_t const v) { appendBytes(&v, sizeof(v)); };

        filair::UirHeader hdr{};
        hdr.magic = filair::UIR_MAGIC;
        hdr.irVersion = filair::UIR_VERSION;
        hdr.flags = filair::HDR_NONE;
        hdr.supportedApiMask = filair::API_OPENGL;
        hdr.shaderModelMask = 0x3u;
        hdr.entryCount = uint32_t(mEntries.size());
        hdr.uniqueFuncCount = 1u;
        hdr.typeCount = filair::kMaterialTypeBase;
        hdr.constCount = uint32_t(filair::kBuiltinConstCount + mConsts.size());
        hdr.globalCount = filair::kMaterialGlobalBase;

        // SEC_STRINGS (empty)
        hdr.sections[filair::SEC_STRINGS] = { uint32_t(buf.size()), 0u };

        // SEC_TYPES: [u32 sharedTypeMask=0, u32 storedTypeCount=0]
        padTo(4u);
        hdr.sections[filair::SEC_TYPES].byteOffset = uint32_t(buf.size());
        appendU32(0u);
        appendU32(0u);
        hdr.sections[filair::SEC_TYPES].countOrByteLen =
                uint32_t(buf.size()) - hdr.sections[filair::SEC_TYPES].byteOffset;

        // SEC_CONSTS: [u32 lit32Count, u32 childCount] + ConstRecord[] + u32[] + u16[]
        padTo(4u);
        hdr.sections[filair::SEC_CONSTS].byteOffset = uint32_t(buf.size());
        appendU32(uint32_t(mLit32.size()));
        appendU32(uint32_t(mConstChildren.size()));
        appendBytes(mConsts.data(), mConsts.size() * sizeof(filair::ConstRecord));
        appendBytes(mLit32.data(), mLit32.size() * sizeof(uint32_t));
        appendBytes(mConstChildren.data(), mConstChildren.size() * sizeof(uint16_t));
        hdr.sections[filair::SEC_CONSTS].countOrByteLen =
                uint32_t(buf.size()) - hdr.sections[filair::SEC_CONSTS].byteOffset;

        // SEC_GLOBALS: [u64 sharedGlobalMask=0, u32 storedGlobalCount=0]
        padTo(4u);
        hdr.sections[filair::SEC_GLOBALS].byteOffset = uint32_t(buf.size());
        appendU64(0ull);
        appendU32(0u);
        hdr.sections[filair::SEC_GLOBALS].countOrByteLen =
                uint32_t(buf.size()) - hdr.sections[filair::SEC_GLOBALS].byteOffset;

        // SEC_ENTRIES (8-byte aligned)
        padTo(8u);
        hdr.sections[filair::SEC_ENTRIES].byteOffset = uint32_t(buf.size());
        appendBytes(mEntries.data(), mEntries.size() * sizeof(filair::EntryRecord));
        hdr.sections[filair::SEC_ENTRIES].countOrByteLen =
                uint32_t(buf.size()) - hdr.sections[filair::SEC_ENTRIES].byteOffset;

        // SEC_FUNCS: 1 FUNC_ENTRY void function pointing to block 0
        padTo(4u);
        hdr.sections[filair::SEC_FUNCS].byteOffset = uint32_t(buf.size());
        filair::FuncRecord fn{};
        fn.retTypeId = filair::TYPE_VOID;
        fn.paramCount = 0u;
        fn.funcFlags = filair::FUNC_ENTRY;
        fn.localVarStart = 0u;
        fn.localVarCount = 0u;
        fn.rootBlockId = 0u;
        fn.contentHash32 = 1u;
        appendBytes(&fn, sizeof(fn));
        hdr.sections[filair::SEC_FUNCS].countOrByteLen = sizeof(fn);

        // SEC_BLOCKS: 1 empty block
        padTo(4u);
        hdr.sections[filair::SEC_BLOCKS].byteOffset = uint32_t(buf.size());
        filair::RawBlockRecord blk{};
        appendBytes(&blk, sizeof(blk));
        hdr.sections[filair::SEC_BLOCKS].countOrByteLen = sizeof(blk);

        // SEC_OPCODES, SEC_TYPETAGS, SEC_OPERANDS (empty)
        hdr.sections[filair::SEC_OPCODES] = { uint32_t(buf.size()), 0u };
        hdr.sections[filair::SEC_TYPETAGS] = { uint32_t(buf.size()), 0u };
        hdr.sections[filair::SEC_OPERANDS] = { uint32_t(buf.size()), 0u };

        std::memcpy(buf.data(), &hdr, sizeof(hdr));

        auto owner = std::make_shared<OwnedUirPackage>();
        owner->storage.assign((buf.size() + 7u) / 8u, 0ull);
        std::memcpy(owner->storage.data(), buf.data(), buf.size());
        bool const ok = owner->view.parse(
                reinterpret_cast<uint8_t const*>(owner->storage.data()), buf.size());
        EXPECT_TRUE(ok);
        return std::shared_ptr<const filair::UirPackageView>(owner, &owner->view);
    }

private:
    std::vector<filair::ConstRecord> mConsts;
    std::vector<uint32_t> mLit32;
    std::vector<uint16_t> mConstChildren;
    std::vector<filair::EntryRecord> mEntries;
};

Program::StageIrRef makeIrRef(std::shared_ptr<const filair::UirPackageView> const& pkg,
        uint32_t const entryIndex, uint64_t const contentHash64) {
    return Program::StageIrRef{ pkg, entryIndex, contentHash64 };
}

SpecConstants makeZeroSpecConstants(size_t const count) {
    SpecConstants sc(count);
    for (size_t i = 0; i < count; i++) {
        sc[i] = SpecConstant{ int32_t(i) };
    }
    return sc;
}

} // namespace

TEST(BlobCacheKeyTest, CreateDelegatesToLegacyWhenNoShaderIr) {
    Program populated = makeProgram(VS, FS);
    populated.specializationConstants(makeConstants(0));

    uint64_t const legacyId = BlobCacheKey::computeProgramId(populated);
    BlobCacheKey const legacyKey{ legacyId, populated.getSpecializationConstants() };

    for (uint64_t const flags : { 0ull, 1ull, 0x010000000000021Full, ~0ull }) {
        EXPECT_EQ(BlobCacheKey::computeProgramId(populated, flags), legacyId);
        BlobCacheKey const created = BlobCacheKey::create(populated, flags);
        EXPECT_TRUE(sameBytes(created, legacyKey));
    }

    Program const empty;
    uint64_t const emptyLegacyId = BlobCacheKey::computeProgramId(empty);
    BlobCacheKey const emptyLegacyKey{ emptyLegacyId, empty.getSpecializationConstants() };
    for (uint64_t const flags : { 0ull, 0xDEADBEEFCAFEBABEull }) {
        EXPECT_EQ(BlobCacheKey::computeProgramId(empty, flags), emptyLegacyId);
        BlobCacheKey const created = BlobCacheKey::create(empty, flags);
        EXPECT_TRUE(sameBytes(created, emptyLegacyKey));
    }
}

TEST(BlobCacheKeyTest, UirProgramIdDomainSeparationAndStageTracking) {
    SyntheticUirBuilder builder;
    uint32_t const vsIdx = builder.addEntry(0u, {});
    uint32_t const fsIdx = builder.addEntry(1u, {});
    uint32_t const csIdx = builder.addEntry(2u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    constexpr uint64_t FLAGS = 0x0100000000000003ull;
    constexpr uint64_t VS_HASH = 0x1111222233334444ull;
    constexpr uint64_t FS_HASH = 0x5555666677778888ull;
    constexpr uint64_t CS_HASH = 0x9999AAAABBBBCCCCull;

    auto makeVsFs = [&](uint64_t vsHash, uint64_t fsHash) {
        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, vsHash));
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, fsHash));
        return p;
    };

    Program const baseProg = makeVsFs(VS_HASH, FS_HASH);
    uint64_t const baseId = BlobCacheKey::computeProgramId(baseProg, FLAGS);

    // Deterministic
    EXPECT_EQ(baseId, BlobCacheKey::computeProgramId(makeVsFs(VS_HASH, FS_HASH), FLAGS));

    // Domain separation from legacy computeProgramId (which hashes empty ShaderSource here)
    EXPECT_NE(baseId, BlobCacheKey::computeProgramId(baseProg));

    // Sensitive to VS and FS contentHash64
    EXPECT_NE(baseId, BlobCacheKey::computeProgramId(makeVsFs(VS_HASH ^ 1ull, FS_HASH), FLAGS));
    EXPECT_NE(baseId, BlobCacheKey::computeProgramId(makeVsFs(VS_HASH, FS_HASH ^ 1ull), FLAGS));

    // Non-commutative on VS <-> FS swap
    EXPECT_NE(baseId, BlobCacheKey::computeProgramId(makeVsFs(FS_HASH, VS_HASH), FLAGS));

    // Sensitive to COMPUTE stage hash
    Program csProgA;
    csProgA.shaderIr(ShaderStage::COMPUTE, makeIrRef(pkg, csIdx, CS_HASH));
    Program csProgB;
    csProgB.shaderIr(ShaderStage::COMPUTE, makeIrRef(pkg, csIdx, CS_HASH ^ 1ull));
    uint64_t const csIdA = BlobCacheKey::computeProgramId(csProgA, FLAGS);
    uint64_t const csIdB = BlobCacheKey::computeProgramId(csProgB, FLAGS);
    EXPECT_NE(csIdA, csIdB);

    // Moving the exact same StageIrRef across stages 0, 1, 2 yields pairwise distinct IDs
    Program onlyVs;
    onlyVs.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, VS_HASH));
    Program onlyFs;
    onlyFs.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, vsIdx, VS_HASH));
    Program onlyCs;
    onlyCs.shaderIr(ShaderStage::COMPUTE, makeIrRef(pkg, vsIdx, VS_HASH));
    uint64_t const idVs = BlobCacheKey::computeProgramId(onlyVs, FLAGS);
    uint64_t const idFs = BlobCacheKey::computeProgramId(onlyFs, FLAGS);
    uint64_t const idCs = BlobCacheKey::computeProgramId(onlyCs, FLAGS);
    EXPECT_NE(idVs, idFs);
    EXPECT_NE(idVs, idCs);
    EXPECT_NE(idFs, idCs);
}

TEST(BlobCacheKeyTest, UirTargetFlagsAndMultiviewSensitivity) {
    SyntheticUirBuilder builder;
    uint32_t const vsIdx = builder.addEntry(0u, {});
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    Program prog;
    prog.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xCAFEBABE12345678ull));
    prog.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0x0FEDBCA987654321ull));

    constexpr uint64_t BASE_FLAGS = 0x0100000000000003ull;
    uint64_t const baseId = BlobCacheKey::computeProgramId(prog, BASE_FLAGS);
    BlobCacheKey const baseKey = BlobCacheKey::create(prog, BASE_FLAGS);

    // Flip every single bit 0..63 individually (covers feature flags, multiview byte, schema byte)
    std::vector<uint64_t> flippedIds;
    flippedIds.reserve(64u);
    for (unsigned bit = 0; bit < 64u; bit++) {
        uint64_t const flags = BASE_FLAGS ^ (1ull << bit);
        uint64_t const id = BlobCacheKey::computeProgramId(prog, flags);
        EXPECT_NE(id, baseId) << "bit=" << bit;
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(prog, flags))) << "bit=" << bit;
        flippedIds.push_back(id);
    }
    std::sort(flippedIds.begin(), flippedIds.end());
    EXPECT_EQ(std::unique(flippedIds.begin(), flippedIds.end()), flippedIds.end());

    // Explicit multiview view counts (bits 8..15): 0 (off), 2, 4, 255
    std::vector<uint64_t> mvIds;
    for (uint8_t const views : { uint8_t(0), uint8_t(2), uint8_t(4), uint8_t(255) }) {
        uint64_t const flags = (BASE_FLAGS & ~(0xFFull << 8u)) | (uint64_t(views) << 8u);
        mvIds.push_back(BlobCacheKey::computeProgramId(prog, flags));
    }
    std::sort(mvIds.begin(), mvIds.end());
    EXPECT_EQ(std::unique(mvIds.begin(), mvIds.end()), mvIds.end());

    // Schema version byte (bits 56..63)
    uint64_t const schemaV2 = (BASE_FLAGS & ~(0xFFull << 56u)) | (2ull << 56u);
    EXPECT_NE(baseId, BlobCacheKey::computeProgramId(prog, schemaV2));
}

TEST(BlobCacheKeyTest, UirSpecConstFilteringInvarianceAndLayout) {
    SyntheticUirBuilder builder;
    uint16_t const c1 = builder.addSpecBool(1u);
    uint16_t const c4 = builder.addSpecInt(4u);
    uint16_t const c7 = builder.addSpecFloat(7u);
    uint16_t const c64 = builder.addSpecInt(64u);
    uint16_t const c128 = builder.addSpecBool(128u);
    uint16_t const c255 = builder.addSpecFloat(255u);
    // SpecId 4 appears in both VS and FS to verify cross-stage deduplication.
    uint32_t const vsIdx = builder.addEntry(0u, { c1, c4 });
    uint32_t const fsIdx = builder.addEntry(1u, { c4, c7, c64, c128, c255 });
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    constexpr uint64_t FLAGS = 0x0100000000000001ull;
    auto buildSpec = [](unsigned char fill) {
        SpecConstants sc(256u);
        for (size_t i = 0; i < 256u; i++) {
            putWithGarbage(&sc[i], fill, SpecConstant{ int32_t(i) });
        }
        putWithGarbage(&sc[1], fill, SpecConstant{ true });
        putWithGarbage(&sc[4], fill, SpecConstant{ int32_t(42) });
        putWithGarbage(&sc[7], fill, SpecConstant{ 0.0f });
        putWithGarbage(&sc[64], fill, SpecConstant{ int32_t(-7) });
        putWithGarbage(&sc[128], fill, SpecConstant{ false });
        putWithGarbage(&sc[255], fill, SpecConstant{ 3.5f });
        return sc;
    };

    auto makeUirProg = [&](SpecConstants sc) {
        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0x1001ull));
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0x2002ull));
        p.specializationConstants(std::move(sc));
        return p;
    };

    Program const baseProg = makeUirProg(buildSpec(0x00));
    BlobCacheKey const baseKey = BlobCacheKey::create(baseProg, FLAGS);

    // Exact size: 8-byte header + 6 unique active entries * 8 bytes = 56 bytes
    constexpr size_t EXPECTED_ENTRIES = 6u;
    ASSERT_EQ(baseKey.size(), sizeof(uint64_t) + EXPECTED_ENTRIES * 2u * sizeof(uint32_t));

    // Exact binary layout check: ascending specId with type == (specId << 2) | variantIndex
    struct ExpectedLayout {
        uint64_t id;
        uint32_t entries[EXPECTED_ENTRIES * 2u];
    } expected{};
    static_assert(sizeof(ExpectedLayout) == sizeof(uint64_t) + EXPECTED_ENTRIES * 8u);
    expected.id = BlobCacheKey::computeProgramId(baseProg, FLAGS);
    // specId 1: bool(true) -> index 2
    expected.entries[0] = (1u << 2u) | 2u;
    expected.entries[1] = 1u;
    // specId 4: int32_t(42) -> index 0
    expected.entries[2] = (4u << 2u) | 0u;
    expected.entries[3] = 42u;
    // specId 7: float(+0.0f) -> index 1
    expected.entries[4] = (7u << 2u) | 1u;
    float const f7 = 0.0f;
    std::memcpy(&expected.entries[5], &f7, sizeof(f7));
    // specId 64: int32_t(-7) -> index 0
    expected.entries[6] = (64u << 2u) | 0u;
    int32_t const i64 = -7;
    std::memcpy(&expected.entries[7], &i64, sizeof(i64));
    // specId 128: bool(false) -> index 2
    expected.entries[8] = (128u << 2u) | 2u;
    expected.entries[9] = 0u;
    // specId 255: float(3.5f) -> index 1
    expected.entries[10] = (255u << 2u) | 1u;
    float const f255 = 3.5f;
    std::memcpy(&expected.entries[11], &f255, sizeof(f255));
    EXPECT_EQ(std::memcmp(baseKey.data(), &expected, sizeof(expected)), 0);

    // Variant padding garbage must not leak into filtered key bytes
    EXPECT_TRUE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(buildSpec(0xAA)), FLAGS)));
    EXPECT_TRUE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(buildSpec(0x55)), FLAGS)));

    // Mutating unused indices must produce byte-identical keys
    for (size_t const unusedIdx : { 0u, 2u, 3u, 5u, 6u, 8u, 63u, 65u, 127u, 191u, 254u }) {
        SpecConstants sc = buildSpec(0x00);
        sc[unusedIdx] = SpecConstant{ 999.25f };
        EXPECT_TRUE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)))
                << "unusedIdx=" << unusedIdx;
    }

    // Mutating every used index must produce a distinct key
    {
        SpecConstants sc = buildSpec(0x00);
        sc[1] = SpecConstant{ false };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
    {
        SpecConstants sc = buildSpec(0x00);
        sc[4] = SpecConstant{ int32_t(43) };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
    {
        // Same raw bits (1) with different alternative type: int32_t(1) vs bool(true)
        SpecConstants scInt = buildSpec(0x00);
        scInt[4] = SpecConstant{ int32_t(1) };
        SpecConstants scBool = buildSpec(0x00);
        scBool[4] = SpecConstant{ true };
        EXPECT_FALSE(sameBytes(
                BlobCacheKey::create(makeUirProg(std::move(scInt)), FLAGS),
                BlobCacheKey::create(makeUirProg(std::move(scBool)), FLAGS)));
    }
    {
        // +0.0f vs -0.0f (bit-exact IEEE-754 representation, matching UirReader.cpp)
        SpecConstants sc = buildSpec(0x00);
        sc[7] = SpecConstant{ -0.0f };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
    {
        SpecConstants sc = buildSpec(0x00);
        sc[64] = SpecConstant{ int32_t(-8) };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
    {
        SpecConstants sc = buildSpec(0x00);
        sc[128] = SpecConstant{ true };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
    {
        SpecConstants sc = buildSpec(0x00);
        sc[255] = SpecConstant{ 3.75f };
        EXPECT_FALSE(sameBytes(baseKey, BlobCacheKey::create(makeUirProg(std::move(sc)), FLAGS)));
    }
}

TEST(BlobCacheKeyTest, UirSpecConstFilteringZeroKeptAndWordBoundaries) {
    constexpr uint64_t FLAGS = 0x0100000000000002ull;

    // 1. specConstCount == 0 with non-empty specConstants -> 8-byte header only, invariant
    {
        SyntheticUirBuilder builder;
        uint32_t const vsIdx = builder.addEntry(0u, {});
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        Program pA;
        pA.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xAAA1ull));
        pA.specializationConstants(makeZeroSpecConstants(16u));

        SpecConstants mutated = makeZeroSpecConstants(16u);
        mutated[0] = SpecConstant{ true };
        mutated[15] = SpecConstant{ 123.5f };
        Program pB;
        pB.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xAAA1ull));
        pB.specializationConstants(std::move(mutated));

        BlobCacheKey const keyA = BlobCacheKey::create(pA, FLAGS);
        BlobCacheKey const keyB = BlobCacheKey::create(pB, FLAGS);
        EXPECT_TRUE(keyA);
        EXPECT_EQ(keyA.size(), sizeof(uint64_t));
        EXPECT_TRUE(sameBytes(keyA, keyB));
    }

    // 2. Used specId >= specConstants.size() -> masked out cleanly (keptCount == 0)
    {
        SyntheticUirBuilder builder;
        uint16_t const c10 = builder.addSpecInt(10u);
        uint32_t const vsIdx = builder.addEntry(0u, { c10 });
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xAAA2ull));
        p.specializationConstants(makeZeroSpecConstants(4u));

        BlobCacheKey const key = BlobCacheKey::create(p, FLAGS);
        EXPECT_TRUE(key);
        EXPECT_EQ(key.size(), sizeof(uint64_t));
    }

    // 3. specConstants.size() == 300 (> 256) with used {0, 255}: no OOB usedMask[4] read
    {
        SyntheticUirBuilder builder;
        uint16_t const c0 = builder.addSpecInt(0u);
        uint16_t const c255 = builder.addSpecInt(255u);
        uint32_t const vsIdx = builder.addEntry(0u, { c0, c255 });
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        auto makeProg300 = [&](SpecConstants sc) {
            Program p;
            p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xAAA3ull));
            p.specializationConstants(std::move(sc));
            return p;
        };

        BlobCacheKey const baseKey = BlobCacheKey::create(
                makeProg300(makeZeroSpecConstants(300u)), FLAGS);
        EXPECT_EQ(baseKey.size(), sizeof(uint64_t) + 2u * 8u);

        // Mutating 1..254 and 256..299 leaves key unchanged
        SpecConstants scUnused = makeZeroSpecConstants(300u);
        scUnused[1] = SpecConstant{ int32_t(9999) };
        scUnused[254] = SpecConstant{ int32_t(9999) };
        scUnused[256] = SpecConstant{ int32_t(9999) };
        scUnused[299] = SpecConstant{ int32_t(9999) };
        EXPECT_TRUE(sameBytes(baseKey,
                BlobCacheKey::create(makeProg300(std::move(scUnused)), FLAGS)));

        // Mutating 0 or 255 changes key
        SpecConstants sc0 = makeZeroSpecConstants(300u);
        sc0[0] = SpecConstant{ int32_t(777) };
        EXPECT_FALSE(sameBytes(baseKey,
                BlobCacheKey::create(makeProg300(std::move(sc0)), FLAGS)));

        SpecConstants sc255 = makeZeroSpecConstants(300u);
        sc255[255] = SpecConstant{ int32_t(777) };
        EXPECT_FALSE(sameBytes(baseKey,
                BlobCacheKey::create(makeProg300(std::move(sc255)), FLAGS)));
    }

    // 4. Exact word boundaries: specCount in {63, 64, 65, 128, 256} (zero shift-by-64 UB)
    constexpr size_t BOUNDARIES[] = { 63u, 64u, 65u, 128u, 256u };
    for (size_t const specCount : BOUNDARIES) {
        SyntheticUirBuilder builder;
        std::vector<uint16_t> cids;
        cids.push_back(builder.addSpecInt(uint16_t(specCount - 1u)));
        if (specCount < 256u) {
            // Also reference specId == specCount (just past the end) -> must be masked out!
            cids.push_back(builder.addSpecInt(uint16_t(specCount)));
        }
        uint32_t const vsIdx = builder.addEntry(0u, cids);
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xBB00ull + specCount));
        p.specializationConstants(makeZeroSpecConstants(specCount));
        BlobCacheKey const key = BlobCacheKey::create(p, FLAGS);
        EXPECT_EQ(key.size(), sizeof(uint64_t) + 8u) << "specCount=" << specCount;

        SpecConstants mutated = makeZeroSpecConstants(specCount);
        mutated[specCount - 1u] = SpecConstant{ int32_t(99999) };
        Program pMut;
        pMut.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xBB00ull + specCount));
        pMut.specializationConstants(std::move(mutated));
        EXPECT_FALSE(sameBytes(key, BlobCacheKey::create(pMut, FLAGS)))
                << "specCount=" << specCount;
    }
}

TEST(BlobCacheKeyTest, UirIntrinsicSpecIdsSkippedWithoutFallback) {
    constexpr uint64_t FLAGS = 0x0100000000000003ull;

    // Mixed user specId (2) + intrinsic specIds (2032, 2045, 2046)
    {
        SyntheticUirBuilder builder;
        uint16_t const c2 = builder.addSpecInt(2u);
        uint16_t const cFirst = builder.addSpecBool(filair::kIntrinsicSpecIdFirst);
        uint16_t const cGather = builder.addSpecBool(filair::SPEC_ID_EMULATE_TEXTURE_GATHER);
        uint16_t const cFlipY = builder.addSpecBool(filair::SPEC_ID_FLIP_RT_Y);
        uint16_t const cLast = builder.addSpecBool(filair::kIntrinsicSpecIdLast);
        uint32_t const fsIdx = builder.addEntry(1u, { c2, cFirst, cGather, cFlipY, cLast });
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        auto makeProg = [&](SpecConstants sc) {
            Program p;
            p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xCC01ull));
            p.specializationConstants(std::move(sc));
            return p;
        };

        BlobCacheKey const baseKey = BlobCacheKey::create(
                makeProg(makeZeroSpecConstants(16u)), FLAGS);
        // Only specId 2 kept (no fallback to 16 entries!)
        EXPECT_EQ(baseKey.size(), sizeof(uint64_t) + 8u);

        SpecConstants unusedMut = makeZeroSpecConstants(16u);
        unusedMut[0] = SpecConstant{ int32_t(555) };
        unusedMut[15] = SpecConstant{ int32_t(555) };
        EXPECT_TRUE(sameBytes(baseKey,
                BlobCacheKey::create(makeProg(std::move(unusedMut)), FLAGS)));

        SpecConstants usedMut = makeZeroSpecConstants(16u);
        usedMut[2] = SpecConstant{ int32_t(555) };
        EXPECT_FALSE(sameBytes(baseKey,
                BlobCacheKey::create(makeProg(std::move(usedMut)), FLAGS)));
    }

    // Intrinsic-only entry -> keptCount == 0 (8-byte header only)
    {
        SyntheticUirBuilder builder;
        uint16_t const cGather = builder.addSpecBool(filair::SPEC_ID_EMULATE_TEXTURE_GATHER);
        uint16_t const cFlipY = builder.addSpecBool(filair::SPEC_ID_FLIP_RT_Y);
        uint32_t const fsIdx = builder.addEntry(1u, { cGather, cFlipY });
        auto const pkg = builder.build();
        ASSERT_TRUE(pkg->valid());

        Program p;
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xCC02ull));
        p.specializationConstants(makeZeroSpecConstants(16u));

        BlobCacheKey const key = BlobCacheKey::create(p, FLAGS);
        EXPECT_TRUE(key);
        EXPECT_EQ(key.size(), sizeof(uint64_t));
    }
}

TEST(BlobCacheKeyTest, UirFilteringBoundaryFallbacksToUnfiltered) {
    constexpr uint64_t FLAGS = 0x0100000000000003ull;

    auto verifyUnfilteredFallback = [&](char const* label,
            std::shared_ptr<const filair::UirPackageView> const& pkg, uint32_t const entryIndex) {
        SCOPED_TRACE(label);
        auto makeProg = [&](SpecConstants sc) {
            Program p;
            p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, entryIndex, 0xDD01ull));
            p.specializationConstants(std::move(sc));
            return p;
        };

        Program const pBase = makeProg(makeZeroSpecConstants(8u));
        BlobCacheKey const actual = BlobCacheKey::create(pBase, FLAGS);
        BlobCacheKey const expectedUnfiltered{
            BlobCacheKey::computeProgramId(pBase, FLAGS),
            pBase.getSpecializationConstants()
        };
        EXPECT_TRUE(sameBytes(actual, expectedUnfiltered));
        EXPECT_EQ(actual.size(), sizeof(uint64_t) + 8u * 8u);

        // Because it fell back to unfiltered, mutating index 7 changes the key.
        SpecConstants mutated = makeZeroSpecConstants(8u);
        mutated[7] = SpecConstant{ int32_t(7777) };
        EXPECT_FALSE(sameBytes(actual, BlobCacheKey::create(makeProg(std::move(mutated)), FLAGS)));
    };

    // 1. specId == 256 (first non-intrinsic out-of-bitset ID)
    {
        SyntheticUirBuilder b;
        uint16_t const c = b.addSpecInt(256u);
        uint32_t const idx = b.addEntry(0u, { c });
        verifyUnfilteredFallback("specId == 256", b.build(), idx);
    }

    // 2. specId == kIntrinsicSpecIdFirst - 1 (2031)
    {
        SyntheticUirBuilder b;
        uint16_t const c = b.addSpecInt(filair::kIntrinsicSpecIdFirst - 1u);
        uint32_t const idx = b.addEntry(0u, { c });
        verifyUnfilteredFallback("specId == kIntrinsicSpecIdFirst - 1", b.build(), idx);
    }

    // 3. specId == kIntrinsicSpecIdLast + 1 (2047)
    {
        SyntheticUirBuilder b;
        uint16_t const c = b.addSpecInt(filair::kIntrinsicSpecIdLast + 1u);
        uint32_t const idx = b.addEntry(0u, { c });
        verifyUnfilteredFallback("specId == kIntrinsicSpecIdLast + 1", b.build(), idx);
    }

    // 4. kInvalidConstId via OOB slice (specConstCount exceeds mConstChildCount)
    {
        SyntheticUirBuilder b;
        uint16_t const c0 = b.addSpecInt(0u);
        uint32_t const idx = b.addEntry(0u, { c0 }, filair::FEAT_NONE, /*extraOobCount=*/1u);
        verifyUnfilteredFallback("kInvalidConstId via OOB slice", b.build(), idx);
    }

    // 5. kInvalidConstId via non-spec Scalar32 constant in entrySpecConstId list
    {
        SyntheticUirBuilder b;
        uint16_t const cNonSpec = b.addNonSpecInt();
        uint32_t const idx = b.addEntry(0u, { cNonSpec });
        verifyUnfilteredFallback("kInvalidConstId via non-spec Scalar32", b.build(), idx);
    }

    // 6. kInvalidConstId via built-in CONST_TRUE in entrySpecConstId list
    {
        SyntheticUirBuilder b;
        uint32_t const idx = b.addEntry(0u, { filair::CONST_TRUE });
        verifyUnfilteredFallback("kInvalidConstId via builtin CONST_TRUE", b.build(), idx);
    }

    // 7. Out-of-bounds entryIndex (>= entryCount())
    {
        SyntheticUirBuilder b;
        b.addEntry(0u, {});
        verifyUnfilteredFallback("OOB entryIndex", b.build(), /*entryIndex=*/1u);
    }

    // 8. Unparsed invalid UirPackageView (!valid())
    {
        auto invalidPkg = std::make_shared<const filair::UirPackageView>();
        ASSERT_FALSE(invalidPkg->valid());
        verifyUnfilteredFallback("invalid !valid() package", invalidPkg, /*entryIndex=*/0u);
    }
}

TEST(BlobCacheKeyTest, MixedStageUsesUnfilteredFallbackAndTracksBothStages) {
    SyntheticUirBuilder builder;
    uint16_t const c0 = builder.addSpecInt(0u);
    uint32_t const vsIdx = builder.addEntry(0u, { c0 });
    uint32_t const fsIdx = builder.addEntry(1u, { c0 });
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    constexpr uint64_t FLAGS = 0x0100000000000003ull;
    constexpr char const* FS_ALT =
            "#version 300 es\nout highp vec4 c;\nvoid main() { c = vec4(0.0); }\n";
    constexpr char const* VS_ALT =
            "#version 300 es\nvoid main() { gl_Position = vec4(1.0); }\n";

    // Case A: UIR VS + legacy FS (e.g. MOT FS borrow from legacy defaultMaterial)
    {
        auto makeMixed = [&](uint64_t vsHash, char const* fsSrc, SpecConstants sc) {
            Program p;
            p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, vsHash));
            p.shader(ShaderStage::FRAGMENT, fsSrc, std::strlen(fsSrc) + 1u);
            p.specializationConstants(std::move(sc));
            return p;
        };

        Program const base = makeMixed(0xEE01ull, FS, makeZeroSpecConstants(6u));
        ASSERT_TRUE(base.hasShaderIr());
        uint64_t const baseId = BlobCacheKey::computeProgramId(base, FLAGS);
        BlobCacheKey const baseKey = BlobCacheKey::create(base, FLAGS);

        // Must fall back to unfiltered (all 6 constants included)
        BlobCacheKey const expectedUnfiltered{ baseId, base.getSpecializationConstants() };
        EXPECT_TRUE(sameBytes(baseKey, expectedUnfiltered));

        // Unused index 5 mutation must change key (unfiltered fallback)
        SpecConstants scMut = makeZeroSpecConstants(6u);
        scMut[5] = SpecConstant{ int32_t(999) };
        EXPECT_FALSE(sameBytes(baseKey,
                BlobCacheKey::create(makeMixed(0xEE01ull, FS, std::move(scMut)), FLAGS)));

        // Legacy FS 1-char mutation changes ID & key
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(
                makeMixed(0xEE01ull, FS_ALT, makeZeroSpecConstants(6u)), FLAGS));

        // UIR VS contentHash64 mutation changes ID & key
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(
                makeMixed(0xEE02ull, FS, makeZeroSpecConstants(6u)), FLAGS));

        // targetFlags mutation changes ID
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(base, FLAGS ^ 1ull));

        // Distinct from pure-legacy and pure-UIR IDs
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(makeProgram(VS, FS)));
        Program pureUir;
        pureUir.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xEE01ull));
        pureUir.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xEE02ull));
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(pureUir, FLAGS));
    }

    // Case B: legacy VS + UIR FS (e.g. legacy custom VS + UIR MOT FS borrow)
    {
        auto makeMixed = [&](char const* vsSrc, uint64_t fsHash, SpecConstants sc) {
            Program p;
            p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
            p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, fsHash));
            p.specializationConstants(std::move(sc));
            return p;
        };

        Program const base = makeMixed(VS, 0xFF01ull, makeZeroSpecConstants(6u));
        ASSERT_TRUE(base.hasShaderIr());
        uint64_t const baseId = BlobCacheKey::computeProgramId(base, FLAGS);
        BlobCacheKey const baseKey = BlobCacheKey::create(base, FLAGS);

        BlobCacheKey const expectedUnfiltered{ baseId, base.getSpecializationConstants() };
        EXPECT_TRUE(sameBytes(baseKey, expectedUnfiltered));

        SpecConstants scMut = makeZeroSpecConstants(6u);
        scMut[5] = SpecConstant{ int32_t(999) };
        EXPECT_FALSE(sameBytes(baseKey,
                BlobCacheKey::create(makeMixed(VS, 0xFF01ull, std::move(scMut)), FLAGS)));

        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(
                makeMixed(VS_ALT, 0xFF01ull, makeZeroSpecConstants(6u)), FLAGS));
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(
                makeMixed(VS, 0xFF02ull, makeZeroSpecConstants(6u)), FLAGS));
        EXPECT_NE(baseId, BlobCacheKey::computeProgramId(base, FLAGS ^ 1ull));
    }
}

#if defined(__has_feature)
#define FILAMENT_TEST_HAS_ASAN __has_feature(address_sanitizer)
#define FILAMENT_TEST_HAS_TSAN __has_feature(thread_sanitizer)
#define FILAMENT_TEST_HAS_MSAN __has_feature(memory_sanitizer)
#define FILAMENT_TEST_HAS_UBSAN __has_feature(undefined_behavior_sanitizer)
#else
#define FILAMENT_TEST_HAS_ASAN 0
#define FILAMENT_TEST_HAS_TSAN 0
#define FILAMENT_TEST_HAS_MSAN 0
#define FILAMENT_TEST_HAS_UBSAN 0
#endif

TEST(BlobCacheKeyTest, UirHashingLatencyUnderBudget) {
    SyntheticUirBuilder builder;
    std::vector<uint16_t> vsSpecs;
    std::vector<uint16_t> fsSpecs;
    // 10 active user spec constants across VS+FS + 2 intrinsics (realistic Filament surface shader)
    for (uint16_t const id : { uint16_t(0), uint16_t(1), uint16_t(4), uint16_t(8), uint16_t(12) }) {
        vsSpecs.push_back(builder.addSpecInt(id));
    }
    for (uint16_t const id : { uint16_t(4), uint16_t(15), uint16_t(19), uint16_t(23),
                 uint16_t(28), uint16_t(31) }) {
        fsSpecs.push_back(builder.addSpecBool(id));
    }
    fsSpecs.push_back(builder.addSpecBool(filair::SPEC_ID_EMULATE_TEXTURE_GATHER));
    fsSpecs.push_back(builder.addSpecBool(filair::SPEC_ID_FLIP_RT_Y));

    uint32_t const vsIdx = builder.addEntry(0u, vsSpecs);
    uint32_t const fsIdx = builder.addEntry(1u, fsSpecs);
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    Program prog;
    prog.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0x123456789ABCDEF0ull));
    prog.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0x0FEDCBA987654321ull));
    prog.specializationConstants(makeZeroSpecConstants(36u));

    constexpr uint64_t BASE_FLAGS = 0x0100000000000203ull;
#if defined(NDEBUG) && !FILAMENT_TEST_HAS_ASAN && !FILAMENT_TEST_HAS_TSAN && \
        !FILAMENT_TEST_HAS_MSAN && !FILAMENT_TEST_HAS_UBSAN && \
        !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    constexpr size_t HASH_ITERS = 200000u;
    constexpr size_t CREATE_ITERS = 100000u;
    constexpr int TRIALS = 5;
#else
    constexpr size_t HASH_ITERS = 2000u;
    constexpr size_t CREATE_ITERS = 1000u;
    constexpr int TRIALS = 3;
#endif

    // Warmup
    uint64_t sink = 0;
    for (size_t i = 0; i < 1000u; i++) {
        sink ^= BlobCacheKey::computeProgramId(prog, BASE_FLAGS ^ i);
    }

    double bestHashNs = 1e9;
    for (int t = 0; t < TRIALS; t++) {
        auto const t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < HASH_ITERS; i++) {
            sink ^= BlobCacheKey::computeProgramId(prog, BASE_FLAGS ^ i);
        }
        auto const t1 = std::chrono::steady_clock::now();
        double const ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / HASH_ITERS;
        bestHashNs = std::min(bestHashNs, ns);
    }

    double bestCreateNs = 1e9;
    for (int t = 0; t < TRIALS; t++) {
        auto const t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < CREATE_ITERS; i++) {
            BlobCacheKey const key = BlobCacheKey::create(prog, BASE_FLAGS ^ i);
            sink += uint64_t(key.size()) +
                    uint64_t(static_cast<uint8_t const*>(key.data())[0]);
        }
        auto const t1 = std::chrono::steady_clock::now();
        double const ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / CREATE_ITERS;
        bestCreateNs = std::min(bestCreateNs, ns);
    }

    EXPECT_NE(sink, 0ull);
    RecordProperty("computeProgramId_ns", std::to_string(bestHashNs));
    RecordProperty("create_ns", std::to_string(bestCreateNs));

#if defined(NDEBUG) && !FILAMENT_TEST_HAS_ASAN && !FILAMENT_TEST_HAS_TSAN && \
        !FILAMENT_TEST_HAS_MSAN && !FILAMENT_TEST_HAS_UBSAN && \
        !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    EXPECT_LT(bestHashNs, 50.0);
    EXPECT_LT(bestCreateNs, 500.0);
#endif
}

#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3)
// Defined in opengl/OpenGLBlobCache.cpp (linked via libbackend.a without requiring bluegl headers).
bool shouldOmitVaryingLocationsForMixedStage(bool isDesktopGl, bool useModernVer,
        Program::ShaderSource const& shadersSource,
        Program::ShaderIrSources const& shadersIr) noexcept;
#endif

TEST(BlobCacheKeyTest, UirOmitVaryingLocationsFlagBitSensitivity) {
    SyntheticUirBuilder builder;
    uint16_t const c0 = builder.addSpecInt(0u);
    uint32_t const vsIdx = builder.addEntry(0u, { c0 });
    uint32_t const fsIdx = builder.addEntry(1u, { c0 });
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    constexpr uint64_t BASE_FLAGS = 0x0100000000000003ull;
    constexpr uint64_t OMIT_LOC_BIT = 1ull << 7; // OpenGLBlobCache::kUirFlagOmitVaryingLocations

    // Pure UIR program: toggling bit 7 changes both programId and full key.
    {
        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xAA10ull));
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xAA20ull));
        p.specializationConstants(makeZeroSpecConstants(4u));

        uint64_t const idOff = BlobCacheKey::computeProgramId(p, BASE_FLAGS);
        uint64_t const idOn = BlobCacheKey::computeProgramId(p, BASE_FLAGS | OMIT_LOC_BIT);
        EXPECT_NE(idOff, idOn);
        EXPECT_FALSE(sameBytes(
                BlobCacheKey::create(p, BASE_FLAGS),
                BlobCacheKey::create(p, BASE_FLAGS | OMIT_LOC_BIT)));
    }

    // Mixed-stage program (legacy VS + UIR FS): toggling bit 7 changes both programId and full key.
    {
        Program p;
        p.shader(ShaderStage::VERTEX, VS, std::strlen(VS) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xAA30ull));
        p.specializationConstants(makeZeroSpecConstants(4u));

        uint64_t const idOff = BlobCacheKey::computeProgramId(p, BASE_FLAGS);
        uint64_t const idOn = BlobCacheKey::computeProgramId(p, BASE_FLAGS | OMIT_LOC_BIT);
        EXPECT_NE(idOff, idOn);
        EXPECT_FALSE(sameBytes(
                BlobCacheKey::create(p, BASE_FLAGS),
                BlobCacheKey::create(p, BASE_FLAGS | OMIT_LOC_BIT)));
    }

    // Pure legacy program: targetFlags (including bit 7) are ignored for legacy invariance.
    {
        Program const p = makeProgram(VS, FS);
        EXPECT_EQ(BlobCacheKey::computeProgramId(p, BASE_FLAGS),
                BlobCacheKey::computeProgramId(p, BASE_FLAGS | OMIT_LOC_BIT));
        EXPECT_TRUE(sameBytes(
                BlobCacheKey::create(p, BASE_FLAGS),
                BlobCacheKey::create(p, BASE_FLAGS | OMIT_LOC_BIT)));
    }
}

#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3)
TEST(BlobCacheKeyTest, MixedStageOmitVaryingLocationsDetection) {
    SyntheticUirBuilder builder;
    uint32_t const vsIdx = builder.addEntry(0u, {});
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    auto makeLegacyVsUirFs = [&](char const* vsSrc) {
        Program p;
        p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBB01ull));
        return p;
    };
    auto makeUirVsLegacyFs = [&](char const* fsSrc) {
        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xBB02ull));
        p.shader(ShaderStage::FRAGMENT, fsSrc, std::strlen(fsSrc) + 1u);
        return p;
    };

    // 1. Pure-UIR -> false (Desktop GL and Mobile GLES 3.0/3.1+, 0 byte scanning).
    {
        Program pureUir;
        pureUir.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xBB10ull));
        pureUir.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBB11ull));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pureUir.getShadersSource(), pureUir.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, true, pureUir.getShadersSource(), pureUir.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                false, false, pureUir.getShadersSource(), pureUir.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                false, true, pureUir.getShadersSource(), pureUir.getShadersIr()));
    }

    // 2. Pure-legacy -> false (Desktop GL and Mobile GLES 3.0/3.1+).
    {
        Program const pureLegacy = makeProgram(VS, FS);
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pureLegacy.getShadersSource(), pureLegacy.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, true, pureLegacy.getShadersSource(), pureLegacy.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                false, false, pureLegacy.getShadersSource(), pureLegacy.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                false, true, pureLegacy.getShadersSource(), pureLegacy.getShadersIr()));
    }

    // 3. Mobile GLES 3.0 mixed -> true unconditionally (both directions, even with explicit loc).
    {
        Program const pA = makeLegacyVsUirFs(
                "#version 300 es\nlayout(location=0) in vec4 pos;\nout vec4 v;\nvoid main(){}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                false, false, pA.getShadersSource(), pA.getShadersIr()));

        Program const pB = makeUirVsLegacyFs(
                "#version 300 es\nin vec4 v;\nlayout(location = 0) out vec4 fragColor;\n"
                "void main() { fragColor = v; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                false, false, pB.getShadersSource(), pB.getShadersIr()));

        Program const pC = makeLegacyVsUirFs(
                "#version 310 es\nlayout(location=11) out vec4 v;\nvoid main(){}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                false, false, pC.getShadersSource(), pC.getShadersIr()));
    }

    // 4. Desktop GL mixed — Legacy VS WITH explicit varying locations -> false.
    {
        Program const pCompact = makeLegacyVsUirFs(
                "#version 410\n"
                "layout(location=11) out vec4 vertex_motionCurrClip;\n"
                "void main(){}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pCompact.getShadersSource(), pCompact.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, true, pCompact.getShadersSource(), pCompact.getShadersIr()));

        Program const pQuals = makeLegacyVsUirFs(
                "#version 410 core\n"
                "layout(component = 0, location = 11) "
                "smooth centroid noperspective highp out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pQuals.getShadersSource(), pQuals.getShadersIr()));

        Program const pFlatBefore = makeLegacyVsUirFs(
                "#version 430 core\nflat layout( /*c*/ location = 10 ) highp out int idx;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, true, pFlatBefore.getShadersSource(), pFlatBefore.getShadersIr()));

        // Raw unpreprocessed Filament MOT VS with B2-A-narrow (`VARYING` macro + VARIANT_HAS_MOT).
        Program const pRawMot = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARIANT_HAS_MOT\n"
                "#define VARYING out\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)\n"
                "layout(location = 11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#endif\n#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pRawMot.getShadersSource(), pRawMot.getShadersIr()));
    }

    // 5. Desktop GL mixed — Legacy VS WITHOUT explicit varying locations -> true.
    {
        // Only VS vertex attribute `layout(location=0) in`, `#define LAYOUT_LOCATION`, comments,
        // uniform location, function `out` parameter, and un-located `out` varying.
        Program const pNoVaryingLoc = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define LAYOUT_LOCATION(x) layout(location = x)\n"
                "#define TRICKY \\\n"
                "    layout(location = 11) out vec4 macroOut;\n"
                "// layout(location = 11) out vec4 lineCommented;\n"
                "/* layout(location = 12) out vec4 blockCommented; */\n"
                "layout(location = 0) in vec4 mesh_position;\n"
                "layout(location = 16) uniform Constants { int offset; } pushConstants;\n"
                "void helper(out vec4 dst) { dst = vec4(0.0); }\n"
                "LAYOUT_LOCATION(11) out highp vec4 vertex_motionCurrClip;\n"
                "out highp vec4 vertex_motionPrevClip;\n"
                "void main() { helper(vertex_motionCurrClip); }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pNoVaryingLoc.getShadersSource(), pNoVaryingLoc.getShadersIr()));

        // Raw unpreprocessed non-MOT Filament VS: inactive `#if defined(VARIANT_HAS_MOT)` ignored.
        Program const pRawNonMot = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out\n"
                "#define LAYOUT_LOCATION(x)\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)\n"
                "layout(location = 11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#endif\n#endif\n"
                "LAYOUT_LOCATION(6) VARYING highp vec4 vertex_worldPosition;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pRawNonMot.getShadersSource(), pRawNonMot.getShadersIr()));
    }

    // 6. Desktop GL mixed — Legacy FS WITHOUT vs WITH explicit varying locations.
    {
        Program const pFsNoLoc = makeUirVsLegacyFs(
                "#version 410 core\n"
                "#define LAYOUT_LOCATION(x) layout(location = x)\n"
                "layout(location = 0) out vec4 fragColor;\n"
                "layout(location = 1) inout vec4 fbfColor;\n"
                "void helper(in vec4 src) {}\n"
                "in highp vec4 vertex_motionCurrClip;\n"
                "flat in highp int instance_index;\n"
                "void main() { fragColor = vertex_motionCurrClip; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pFsNoLoc.getShadersSource(), pFsNoLoc.getShadersIr()));

        Program const pFsWithLoc = makeUirVsLegacyFs(
                "#version 410\n"
                "layout(location=11) flat in int instance_index;\n"
                "layout(location=0) out vec4 fragColor;\n"
                "void main() { fragColor = vec4(float(instance_index)); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                true, false, pFsWithLoc.getShadersSource(), pFsWithLoc.getShadersIr()));
    }
}

TEST(BlobCacheKeyTest, MixedStageMobileGles31ExplicitAndRawVaryingLocations) {
    SyntheticUirBuilder builder;
    uint32_t const vsIdx = builder.addEntry(0u, {});
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    auto makeLegacyVsUirFs = [&](char const* vsSrc) {
        Program p;
        p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBC01ull));
        return p;
    };
    auto makeUirVsLegacyFs = [&](char const* fsSrc) {
        Program p;
        p.shaderIr(ShaderStage::VERTEX, makeIrRef(pkg, vsIdx, 0xBC02ull));
        p.shader(ShaderStage::FRAGMENT, fsSrc, std::strlen(fsSrc) + 1u);
        return p;
    };

    // 1. Mobile GLES 3.1+ with production FL2/FL3 -O/-S legacy `#version 310 es` MOT VS:
    //    explicit layout(location=11/12) -> must NOT omit (shouldOmit == false).
    {
        Program const pFl2Perf = makeLegacyVsUirFs(
                "#version 310 es\n"
                "layout(location=0) in vec4 mesh_position;\n"
                "layout(location=11) out vec4 vertex_motionCurrClip;\n"
                "layout(location=12) out vec4 vertex_motionPrevClip;\n"
                "void main() { vertex_motionCurrClip = mesh_position; }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pFl2Perf.getShadersSource(), pFl2Perf.getShadersIr()));
        // Same shader on Mobile GLES 3.0 -> must short-circuit to omit (shouldOmit == true).
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/false,
                pFl2Perf.getShadersSource(), pFl2Perf.getShadersIr()));
    }

    // 2. Mobile GLES 3.1+ with FL1 `#version 300 es` legacy VS (no varying locations) -> omit.
    {
        Program const pFl1Perf = makeLegacyVsUirFs(
                "#version 300 es\n"
                "layout(location=0) in vec4 mesh_position;\n"
                "out vec4 vertex_motionCurrClip;\n"
                "out vec4 vertex_motionPrevClip;\n"
                "void main() { vertex_motionCurrClip = mesh_position; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pFl1Perf.getShadersSource(), pFl1Perf.getShadersIr()));
    }

    // 3. Mobile GLES 3.1+ with legacy FS WITH vs WITHOUT explicit varying locations.
    {
        Program const pFsWithLoc = makeUirVsLegacyFs(
                "#version 310 es\n"
                "layout(location=11) in highp vec4 vertex_motionCurrClip;\n"
                "layout(location=0) out highp vec2 outMotionVector;\n"
                "void main() { outMotionVector = vertex_motionCurrClip.xy; }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pFsWithLoc.getShadersSource(), pFsWithLoc.getShadersIr()));

        Program const pFsNoLoc = makeUirVsLegacyFs(
                "#version 310 es\n"
                "in highp vec4 vertex_motionCurrClip;\n"
                "layout(location=0) out highp vec2 outMotionVector;\n"
                "void main() { outMotionVector = vertex_motionCurrClip.xy; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pFsNoLoc.getShadersSource(), pFsNoLoc.getShadersIr()));
    }

    // 4. Mobile GLES 3.1+ with raw unpreprocessed Mobile -g FL2/FL3 MOT VS:
    //    `#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)` is DEAD because
    //    `TARGET_MOBILE` is defined -> must omit (shouldOmit == true).
    {
        Program const pMobDebugMot = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "#define VARIANT_HAS_MOT\n"
                "#define VARYING out\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS)\n"
                "#define LAYOUT_LOCATION(x) layout(location = x)\n"
                "#else\n"
                "#define LAYOUT_LOCATION(x)\n"
                "#endif\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)\n"
                "layout(location = 11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "layout(location = 12) VARYING highp vec4 vertex_motionPrevClip;\n"
                "#else\n"
                "LAYOUT_LOCATION(11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "LAYOUT_LOCATION(12) VARYING highp vec4 vertex_motionPrevClip;\n"
                "#endif\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pMobDebugMot.getShadersSource(), pMobDebugMot.getShadersIr()));

        // `#undef TARGET_MOBILE` makes `!defined(TARGET_MOBILE)` active -> shouldOmit == false.
        Program const pUndefTargetMobile = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "#undef TARGET_MOBILE\n"
                "#define VARIANT_HAS_MOT\n"
                "#define VARYING out\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)\n"
                "layout(location = 11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#else\n"
                "LAYOUT_LOCATION(11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#endif\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pUndefTargetMobile.getShadersSource(), pUndefTargetMobile.getShadersIr()));

        // `#define FILAMENT_VULKAN_SEMANTICS` makes the branch active -> shouldOmit == false.
        Program const pVulkanSem = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "#define FILAMENT_VULKAN_SEMANTICS\n"
                "#define VARIANT_HAS_MOT\n"
                "#define VARYING out\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#if defined(FILAMENT_VULKAN_SEMANTICS) || !defined(TARGET_MOBILE)\n"
                "layout(location = 11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#else\n"
                "LAYOUT_LOCATION(11) VARYING highp vec4 vertex_motionCurrClip;\n"
                "#endif\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pVulkanSem.getShadersSource(), pVulkanSem.getShadersIr()));

        // `#ifndef TARGET_MOBILE` dead branch with active `#else`, and active `#if` with dead
        // `#else` (ensures `#else` mirrors the `#if` branch truth value accurately).
        Program const pIfndefElseActive = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "#ifndef TARGET_MOBILE\n"
                "out vec4 plainV;\n"
                "#else\n"
                "layout(location = 11) out vec4 locV;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pIfndefElseActive.getShadersSource(), pIfndefElseActive.getShadersIr()));

        Program const pActiveIfDeadElse = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#if !defined(TARGET_MOBILE)\n"
                "out vec4 plainV;\n"
                "#else\n"
                "layout(location = 11) out vec4 deadInElse;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pActiveIfDeadElse.getShadersSource(), pActiveIfDeadElse.getShadersIr()));
    }
}

TEST(BlobCacheKeyTest, MixedStageScannerHandlesLineCommentsInPreprocessorDirectives) {
    SyntheticUirBuilder builder;
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    auto makeLegacyVsUirFs = [&](char const* vsSrc) {
        Program p;
        p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBD01ull));
        return p;
    };

    // `// /*` on `#version` must not open an unterminated block comment swallowing the shader.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core // note: /* not a block comment\n"
                "layout(location = 11) out vec4 v;\n"
                "void main() { v = vec4(0.0); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                p.getShadersSource(), p.getShadersIr()));
    }

    // `// /*` on `#define` must terminate at `\n`.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define FOO 1 // /*\n"
                "layout(location = 11) out vec4 v;\n"
                "void main() { v = vec4(0.0); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // `//` comment with `\\\n` and `\\\r\n` line continuations containing `/*`.
    {
        Program const pLf = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define BAR 1 // line continued \\\n"
                "/* still in line comment\n"
                "layout(location = 11) out vec4 v;\n"
                "void main() { v = vec4(0.0); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pLf.getShadersSource(), pLf.getShadersIr()));

        Program const pCrlf = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define BAZ 1 // crlf continued \\\r\n"
                "/* still in line comment\n"
                "layout(location = 11) out vec4 v;\n"
                "void main() { v = vec4(0.0); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pCrlf.getShadersSource(), pCrlf.getShadersIr()));
    }

    // `#define VARYING out // /*` must still recognize `VARYING == out` and not swallow shader.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out // /* trailing line comment\n"
                "layout(location = 11) VARYING vec4 v;\n"
                "void main() { v = vec4(0.0); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }
}

TEST(BlobCacheKeyTest, MixedStageScannerHandlesUndefAndVaryingRedefinition) {
    SyntheticUirBuilder builder;
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    auto makeLegacyVsUirFs = [&](char const* vsSrc) {
        Program p;
        p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBE01ull));
        return p;
    };

    // `#define VARYING out` -> `#undef VARYING` clears tracked VARYING qualifier.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out\n"
                "#undef VARYING\n"
                "layout(location = 0) VARYING vec4 pos;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // `#define VARYING out` -> `#undef VARYING` -> `#define VARYING in`.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out\n"
                "#undef VARYING\n"
                "#define VARYING in\n"
                "layout(location = 0) VARYING vec4 pos;\n"
                "void main() { gl_Position = pos; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // Direct overwrite `#define VARYING out` -> `#define VARYING in` (without `#undef`).
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out\n"
                "#define VARYING in\n"
                "layout(location = 0) VARYING vec4 pos;\n"
                "void main() { gl_Position = pos; }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // Trailing code tokens on `#define VARYING` are rejected; trailing comments are tolerated.
    {
        Program const pExtraToken = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out extraToken\n"
                "layout(location = 11) VARYING vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pExtraToken.getShadersSource(), pExtraToken.getShadersIr()));

        Program const pTrailingComments = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARYING out /* block comment */ // line comment\n"
                "layout(location = 11) VARYING vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pTrailingComments.getShadersSource(), pTrailingComments.getShadersIr()));
    }

    // `#define VARIANT_HAS_MOT` -> `#undef VARIANT_HAS_MOT` marks `#if defined(VARIANT_HAS_MOT)`
    // dead again.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARIANT_HAS_MOT\n"
                "#undef VARIANT_HAS_MOT\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "layout(location = 11) out vec4 dead;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // `#undef TARGET_MOBILE` inside an inactive `#if` block must not clear `TARGET_MOBILE`.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "#undef TARGET_MOBILE\n"
                "#endif\n"
                "#if !defined(TARGET_MOBILE)\n"
                "layout(location = 11) out vec4 dead;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                p.getShadersSource(), p.getShadersIr()));
    }
}

TEST(BlobCacheKeyTest, MixedStageScannerHandlesNestedPreprocessorDirectives) {
    SyntheticUirBuilder builder;
    uint32_t const fsIdx = builder.addEntry(1u, {});
    auto const pkg = builder.build();
    ASSERT_TRUE(pkg->valid());

    auto makeLegacyVsUirFs = [&](char const* vsSrc) {
        Program p;
        p.shader(ShaderStage::VERTEX, vsSrc, std::strlen(vsSrc) + 1u);
        p.shaderIr(ShaderStage::FRAGMENT, makeIrRef(pkg, fsIdx, 0xBF01ull));
        return p;
    };

    // 1. Nested `{ ... }` with `#if` / `#else` straddling unbalanced `{`:
    //    dead `#if !defined(TARGET_MOBILE)` opens `{` and active `#else` also opens `{`.
    //    Ignoring dead `{` keeps braceDepth balanced so the top-level varying below is detected.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "void helper(bool a, bool b) {\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    if (a) {\n"
                "#else\n"
                "    if (b) {\n"
                "#endif\n"
                "        gl_Position = vec4(0.0);\n"
                "    }\n"
                "}\n"
                "layout(location = 11) out vec4 vertex_motionCurrClip;\n"
                "void main() { helper(true, false); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                p.getShadersSource(), p.getShadersIr()));
    }

    // 2. Nested `{ ... }` with unbalanced `}` inside a dead `#if`:
    //    must not close the block early and expose inner tokens as a top-level varying.
    {
        Program const p = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "void helper() {\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    }\n"
                "#endif\n"
                "    layout(location = 11) out vec4 bogusInner;\n"
                "}\n"
                "out vec4 unlocatedVarying;\n"
                "void main() { helper(); }\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                p.getShadersSource(), p.getShadersIr()));
    }

    // 3. `#define` / `#undef` inside a `{ ... }` function body must update tracked macros.
    {
        Program const pDef = makeLegacyVsUirFs(
                "#version 410 core\n"
                "void helper() {\n"
                "#define VARIANT_HAS_MOT\n"
                "}\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "layout(location = 11) out vec4 v;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pDef.getShadersSource(), pDef.getShadersIr()));

        Program const pUndef = makeLegacyVsUirFs(
                "#version 410 core\n"
                "#define VARIANT_HAS_MOT\n"
                "void helper() {\n"
                "#undef VARIANT_HAS_MOT\n"
                "}\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "layout(location = 11) out vec4 deadV;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pUndef.getShadersSource(), pUndef.getShadersIr()));
    }

    // 4. Nested `( ... )` with `#if` / `#else` straddling unbalanced `(` and `)`:
    {
        // Unbalanced `(` in dead branch must not swallow the varying below.
        Program const pDeadOpenParen = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "void helper(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    vec4 a, (vec4 b\n"
                "#else\n"
                "    vec4 a\n"
                "#endif\n"
                ") {}\n"
                "layout(location = 11) out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pDeadOpenParen.getShadersSource(), pDeadOpenParen.getShadersIr()));

        // Unbalanced `)` in dead branch must not close parameter list early and leak `out` param.
        Program const pDeadCloseParen = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(location = 0) void helper(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    vec4 a)\n"
                "#else\n"
                "    out vec4 b)\n"
                "#endif\n"
                "{}\n"
                "out vec4 unlocatedVarying;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pDeadCloseParen.getShadersSource(), pDeadCloseParen.getShadersIr()));
    }

    // 5. Nested `layout( ... )` with `#if` / `#else` controlling `location =` and straddling `)`:
    {
        // `location = 11` only in dead `#if` inside `layout(...)` -> must NOT detect location.
        Program const pDeadLocInLayout = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    location = 11\n"
                "#else\n"
                "    std140\n"
                "#endif\n"
                ") out vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pDeadLocInLayout.getShadersSource(), pDeadLocInLayout.getShadersIr()));

        // Dead `(` inside `layout(...)` must not push parenDepth to 2 and hide active `location =`.
        Program const pDeadParenInLayout = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    (\n"
                "#else\n"
                "    location = 11\n"
                "#endif\n"
                ") out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pDeadParenInLayout.getShadersSource(), pDeadParenInLayout.getShadersIr()));

        // `#if` / `#else` straddling the closing `)` of `layout(...)`: both polarities.
        Program const pStraddleLayoutDead = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    location = 11)\n"
                "#else\n"
                "    std140)\n"
                "#endif\n"
                "out vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pStraddleLayoutDead.getShadersSource(), pStraddleLayoutDead.getShadersIr()));

        Program const pStraddleLayoutLive = makeLegacyVsUirFs(
                "#version 410 core\n"
                "layout(\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    location = 11)\n"
                "#else\n"
                "    std140)\n"
                "#endif\n"
                "out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                pStraddleLayoutLive.getShadersSource(), pStraddleLayoutLive.getShadersIr()));
    }

    // 6. Deeply nested braces and parens (widened size_t depth counters, zero overflow/UB).
    {
        std::string deep = "#version 410 core\nvoid f";
        deep.append(4096u, '(');
        deep.append(4096u, ')');
        deep.append(4096u, '{');
        deep.append(4096u, '}');
        deep += "\nlayout(location = 11) out vec4 v;\nvoid main() {}\n";
        Program const p = makeLegacyVsUirFs(deep.c_str());
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/true, /*useModernVer=*/false,
                p.getShadersSource(), p.getShadersIr()));
    }

    // 7. `#if 0` / `#if 1` / `#elif 0` / `#elif 1` straddling `{ ... }`, `( ... )`, and
    //    `layout( ... )`, plus conservative fallback on arithmetic/comparison expressions.
    {
        Program const pIfZeroBrace = makeLegacyVsUirFs(
                "#version 310 es\n"
                "void helper(bool a, bool b) {\n"
                "#if 0\n"
                "    if (a) {\n"
                "#else\n"
                "    if (b) {\n"
                "#endif\n"
                "        gl_Position = vec4(0.0);\n"
                "    }\n"
                "}\n"
                "layout(location = 11) out vec4 vertex_motionCurrClip;\n"
                "void main() { helper(true, false); }\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pIfZeroBrace.getShadersSource(), pIfZeroBrace.getShadersIr()));

        Program const pIfZeroLayout = makeLegacyVsUirFs(
                "#version 310 es\n"
                "layout(\n"
                "#if 0\n"
                "    location = 11\n"
                "#elif 1\n"
                "    std140\n"
                "#endif\n"
                ") out vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pIfZeroLayout.getShadersSource(), pIfZeroLayout.getShadersIr()));

        // `#if 0 == 0` is true in C/GLSL; conservative UNKNOWN fallback must keep it active.
        Program const pCompareFallback = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#if 0 == 0\n"
                "layout(location = 11) out vec4 v;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pCompareFallback.getShadersSource(), pCompareFallback.getShadersIr()));
    }

    // 8. `#if` / `#endif` separating `layout` from `(` and `location` from `=` (both polarities).
    {
        Program const pSplitLayoutLive = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout\n"
                "#if defined(TARGET_MOBILE)\n"
                "(location = 11)\n"
                "#else\n"
                "(std140)\n"
                "#endif\n"
                "out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pSplitLayoutLive.getShadersSource(), pSplitLayoutLive.getShadersIr()));

        Program const pSplitLayoutDead = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout\n"
                "#if !defined(TARGET_MOBILE)\n"
                "(location = 11)\n"
                "#else\n"
                "(std140)\n"
                "#endif\n"
                "out vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pSplitLayoutDead.getShadersSource(), pSplitLayoutDead.getShadersIr()));

        Program const pSplitEqLive = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(\n"
                "#if defined(TARGET_MOBILE)\n"
                "    location\n"
                "#endif\n"
                "    = 11\n"
                ") out vec4 v;\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pSplitEqLive.getShadersSource(), pSplitEqLive.getShadersIr()));

        Program const pSplitEqDead = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "layout(\n"
                "    location\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    = 11\n"
                "#endif\n"
                "    , std140\n"
                ") out vec4 v;\n"
                "void main() {}\n");
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pSplitEqDead.getShadersSource(), pSplitEqDead.getShadersIr()));
    }

    // 9. Comments and `\` line continuations adjacent to `#` directives inside nested skip loops,
    //    plus >64 nested `#if` overflow not mutating tracked macros via `#undef`.
    {
        Program const pCommentsAndCont = makeLegacyVsUirFs(
                "#version 310 es\n"
                "#define TARGET_MOBILE\n"
                "void helper() {\n"
                "    /* leading block comment */ // trailing line comment\n"
                "#if !defined(TARGET_MOBILE)\n"
                "    }\n"
                "#endif\n"
                "#define VARIANT_HAS_MOT \\\n"
                "    1\n"
                "    /* block */ #if !defined(TARGET_MOBILE)\n"
                "    {\n"
                "#endif\n"
                "}\n"
                "#if defined(VARIANT_HAS_MOT)\n"
                "layout(location = 11) out vec4 v;\n"
                "#endif\n"
                "void main() {}\n");
        EXPECT_FALSE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pCommentsAndCont.getShadersSource(), pCommentsAndCont.getShadersIr()));

        std::string overflowSrc = "#version 310 es\n#define TARGET_MOBILE\n";
        for (int i = 0; i < 65; ++i) {
            overflowSrc += "#if defined(TARGET_MOBILE)\n";
        }
        overflowSrc += "#undef TARGET_MOBILE\n";
        for (int i = 0; i < 65; ++i) {
            overflowSrc += "#endif\n";
        }
        overflowSrc += "#if !defined(TARGET_MOBILE)\n"
                       "layout(location = 11) out vec4 deadV;\n"
                       "#endif\n"
                       "void main() {}\n";
        Program const pOverflow = makeLegacyVsUirFs(overflowSrc.c_str());
        EXPECT_TRUE(shouldOmitVaryingLocationsForMixedStage(
                /*isDesktopGl=*/false, /*useModernVer=*/true,
                pOverflow.getShadersSource(), pOverflow.getShadersIr()));
    }
}
#endif

#undef FILAMENT_TEST_HAS_ASAN
#undef FILAMENT_TEST_HAS_TSAN
#undef FILAMENT_TEST_HAS_MSAN
#undef FILAMENT_TEST_HAS_UBSAN
#endif // FILAMENT_SUPPORTS_UNIVERSAL_IR

} // namespace filament::backend
