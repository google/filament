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

#ifndef TNT_FILAIR_REHYDRATE_H
#define TNT_FILAIR_REHYDRATE_H

#include <filair/Reader.h>

#include <cstdint>
#include <string>
#include <vector>

namespace filair {

bool rehydrateSpirv(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::vector<uint32_t>& outSpirv);

bool rehydrateGlsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::string& outGlsl);

bool rehydrateMsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::string& outMsl);

} // namespace filair

#endif // TNT_FILAIR_REHYDRATE_H
