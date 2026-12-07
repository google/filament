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

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/Invocable.h>
#include <utils/ostream.h>
#include <utils/Panic.h>

#include <algorithm>
#include <utility>

#include <stddef.h>
#include <stdint.h>

namespace filament::backend {

using namespace utils;

static_assert(size_t(ShaderStage::VERTEX) < Program::SHADER_TYPE_COUNT);
static_assert(size_t(ShaderStage::FRAGMENT) < Program::SHADER_TYPE_COUNT);
static_assert(size_t(ShaderStage::COMPUTE) < Program::SHADER_TYPE_COUNT);

// We want these in the .cpp file, so they're not inlined (not worth it)
Program::Program() noexcept {  // NOLINT(modernize-use-equals-default)
}

Program::Program(Program&& rhs) noexcept = default;

Program& Program::operator=(Program&& rhs) noexcept = default;

Program::~Program() noexcept = default;

Program& Program::priorityQueue(CompilerPriorityQueue const priorityQueue) noexcept {
    mPriorityQueue = priorityQueue;
    return *this;
}

Program& Program::diagnostics(CString const& name,
        Invocable<io::ostream&(CString const& name, io::ostream&)>&& logger) {
    mName = name;
    mLogger = std::move(logger);
    return *this;
}

Program& Program::shader(ShaderStage const shader, void const* data, size_t const size) {
    assert_invariant(size_t(shader) < SHADER_TYPE_COUNT);
    ShaderBlob blob;
    if (size > 0) {
        blob = ShaderBlob(size);
        std::copy_n(static_cast<uint8_t const*>(data), size, blob.data());
    }
    mShadersSource[size_t(shader)] = std::move(blob);
    mShadersIr[size_t(shader)] = {};
    return *this;
}

Program& Program::shader(ShaderStage const shader, ShaderBlob&& blob) noexcept {
    assert_invariant(size_t(shader) < SHADER_TYPE_COUNT);
    mShadersSource[size_t(shader)] = std::move(blob);
    mShadersIr[size_t(shader)] = {};
    return *this;
}

Program& Program::shaderIr(ShaderStage const shader, StageIrRef&& ir) noexcept {
    assert_invariant(size_t(shader) < SHADER_TYPE_COUNT);
    if (mShadersSource[size_t(shader)].capacity() > 0) {
        mShadersSource[size_t(shader)] = {};
    }
    mShadersIr[size_t(shader)] = ir ? std::move(ir) : StageIrRef{};
    return *this;
}

bool Program::hasShaderIr() const noexcept {
    for (StageIrRef const& ir : mShadersIr) {
        if (ir) {
            return true;
        }
    }
    return false;
}

Program& Program::shaderLanguage(ShaderLanguage const shaderLanguage) {
    mShaderLanguage = shaderLanguage;
    return *this;
}

Program& Program::descriptorBindings(descriptor_set_t const set,
        DescriptorBindingsInfo descriptorBindings) noexcept {
    mDescriptorBindings[set] = std::move(descriptorBindings);
    return *this;
}

Program& Program::uniforms(uint32_t index, CString name, UniformInfo uniforms) {
    mBindingUniformsInfo.reserve(mBindingUniformsInfo.capacity() + 1);
    mBindingUniformsInfo.emplace_back(index, std::move(name), std::move(uniforms));
    return *this;
}

Program& Program::attributes(AttributesInfo attributes) noexcept {
    mAttributes = std::move(attributes);
    return *this;
}

Program& Program::specializationConstants(SpecializationConstantsInfo specConstants) noexcept {
    mSpecializationConstants = std::move(specConstants);
    return *this;
}

Program& Program::pushConstants(ShaderStage stage,
        FixedCapacityVector<PushConstant> constants) noexcept {
    mPushConstants[static_cast<uint8_t>(stage)] = std::move(constants);
    return *this;
}

Program& Program::multiview(bool const multiview) noexcept {
    mMultiview = multiview;
    return *this;
}

io::ostream& operator<<(io::ostream& out, const Program& builder) {
    out << "Program{";
    if (builder.mLogger) {
        builder.mLogger(builder.mName, out);
    } else {
        out << builder.mName.c_str_safe();
    }
    out << "}";
    return out;
}

} // namespace filament::backend
