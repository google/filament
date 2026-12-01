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

#include "MaterialUirChunk.h"

#include "Chunk.h"
#include "Flattener.h"

#include <filament/MaterialChunkType.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace filamat {

MaterialUirChunk::MaterialUirChunk(std::vector<uint8_t>&& data)
        : Chunk(ChunkType::MaterialUir), mData(std::move(data)) {
}

void MaterialUirChunk::flatten(Flattener& f) {
    // UirPackageView::parse() skips 0..7 leading zero bytes to reach an 8-byte boundary.
    f.writeAlignmentPadding(8);
    if (!mData.empty()) {
        f.writeRaw(reinterpret_cast<const char*>(mData.data()), mData.size());
    }
}

// ------------------------------------------------------------------------------------------------

MaterialUirSidebandChunk::MaterialUirSidebandChunk(std::vector<uint8_t>&& data)
        : Chunk(ChunkType::MaterialUirSideband), mData(std::move(data)) {
}

void MaterialUirSidebandChunk::flatten(Flattener& f) {
    // UirPackageView::parse() skips 0..3 leading zero bytes to reach a 4-byte boundary.
    f.writeAlignmentPadding(4);
    if (!mData.empty()) {
        f.writeRaw(reinterpret_cast<const char*>(mData.data()), mData.size());
    }
}

} // namespace filamat
