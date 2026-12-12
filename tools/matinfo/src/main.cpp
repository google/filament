/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "UirInspector.h"

#include <matdbg/DebugServer.h>
#include <matdbg/ShaderExtractor.h>
#include <matdbg/ShaderInfo.h>
#include <matdbg/TextWriter.h>

#include <filament/MaterialChunkType.h>

#include <filaflat/ChunkContainer.h>

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <utils/getopt.h>
#include <utils/Path.h>

#include <smolv.h>
#include <spirv-tools/libspirv.h>
#include <spirv_glsl.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace filament::matdbg;

using filaflat::BlobDictionary;
using filaflat::ChunkContainer;
using filament::backend::Backend;
using utils::Path;

enum class ShaderAction : uint8_t {
    NONE = 0,
    GLSL,
    ESSL1,
    SPIRV,
    VKGLSL,
    ANALYZE_SPIRV,
    DUMP_SPIRV,
    METAL,
    DUMP_METAL_LIB,
    WGSL,
};

struct Config {
    bool printGLSL = false;
    bool printESSL1 = false;
    bool printSPIRV = false;
    bool printMetal = false;
    bool printWGSL = false;
    bool printDictionaryGLSL = false;
    bool printDictionaryESSL1 = false;
    bool printDictionarySPIRV = false;
    bool printDictionaryMetal = false;
    bool printDictionaryWGSL = false;
    bool transpile = false;
    bool binary = false;
    bool analyze = false;
    ShaderAction shaderAction = ShaderAction::NONE;
    bool multipleShaderActions = false;
    uint64_t shaderIndex = 0;
    int serverPort = 0;
    matinfo::UirOptions uir;
};

static void printUsage(const char* name) {
    std::string const execName(utils::Path(name).getName());
    std::string usage(
            "MATINFO prints information about material files compiled with matc\n"
            "\n"
            "Caution! MATINFO was designed to operate on trusted inputs. To minimize the risk of\n"
            "triggering memory corruption vulnerabilities, please make sure that the files passed\n"
            "to MATINFO come from a trusted source, or run MATINFO in a sandboxed environment.\n"
            "\n"
            "Usage:\n"
            "    MATINFO [options] <material file>\n"
            "\n"
            "Options:\n"
            "   --help, -h\n"
            "       Print this message\n\n"
            "   --print-glsl=[index], -g\n"
            "       Print GLSL for the nth shader (0 is the first OpenGL shader)\n\n"
            "   --print-essl1=[index], -G\n"
            "       Print GLES SL version 1 shader for the nth shader (0 is the first ESSL shader)\n\n"
            "   --print-spirv=[index], -s\n"
            "       Validate and print disasm for the nth shader (0 is the first Vulkan shader)\n\n"
            "   --print-metal=[index], -m\n"
            "       Print Metal Shading Language for the nth shader (0 is the first Metal shader)\n\n"
            "   --print-vkglsl=[index], -v\n"
            "       Print the nth Vulkan shader transpiled into GLSL\n\n"
            "   --print-wgsl=[index], -u\n"
            "       Print WGSL for the nth shader (0 is the first WebGPU shader)\n\n"
            "   --print-dic-glsl\n"
            "       Print the GLSL dictionary\n\n"
            "   --print-dic-essl1\n"
            "       Print the ESSL1 dictionary\n\n"
            "   --print-dic-metal\n"
            "       Print the Metal dictionary\n\n"
            "   --print-dic-vk\n"
            "       Print the Vulkan dictionary\n\n"
            "   --print-dic-wgsl\n"
            "       Print the WebGPU dictionary\n\n"
            "   --web-server=[port], -w\n"
            "       Serve a web page at the given port (e.g. 8080)\n\n"
            "   --dump-spirv-binary=[index], -b\n"
            "       Dump binary SPIRV for the nth Vulkan shader to 'out.spv'\n\n"
            "   --dump-metal-library=[index]\n"
            "       Dump binary Metal library for the nth Metal precompiled library to 'out.metallib'\n\n"
            "   --license\n"
            "       Print copyright and license information\n\n"
            "   --analyze-spirv=[index], -a\n"
            "       Print annotated GLSL for the nth shader (0 is the first Vulkan shader)\n\n"
            "Universal IR (MAT_UIR) options:\n"
            "   Entry indices for --print-ir=index and --from-ir refer to the #N row in the\n"
            "   'Universal IR (MAT_UIR)' entry table of the default summary (sorted by\n"
            "   shader model, variant, and stage).\n\n"
            "   --print-ir[=index]\n"
            "       Print structured Universal IR for all entries, or for the single entry at\n"
            "       index (including reachable helpers when HDR_HAS_FUNC_EXT is set). Use '='\n"
            "       when providing an index (e.g. --print-ir=0)\n\n"
            "   --print-ir-stats\n"
            "       Print MAT_UIR section sizes, record counts, shared vs. material pool\n"
            "       counts, entry/function counts, and MAT_UIRS sideband metadata\n\n"
            "   --from-ir\n"
            "       Rehydrate shader output on demand from MAT_UIR for --print-glsl,\n"
            "       --print-spirv (validated via SPIRV-Tools), --print-vkglsl,\n"
            "       --dump-spirv-binary, --analyze-spirv, and --print-metal (via MAT_UIRS).\n"
            "       Defaults to off when the requested legacy shader chunk exists, and is\n"
            "       automatically enabled when the legacy chunk is absent and MAT_UIR exists\n\n"
            "   --spec-const=<id>=<value>\n"
            "       Override specialization constant <id> (0..65535) during rehydration.\n"
            "       Repeatable (last value wins). <value> accepts true, false, signed int32,\n"
            "       unsigned int32 (suffix 'u' or 2147483648..4294967295), or finite float\n\n"
            "   --spec-mode=<fold|native>\n"
            "       Specialization constant emission mode: 'fold' (default, fold and prune)\n"
            "       or 'native' (#define / OpSpecConstant / [[function_constant]])\n\n"
            "   --es300\n"
            "       Target OpenGL ES 3.00 for mobile GLSL rehydration (mutually exclusive\n"
            "       with --es310, --gl410, --gl430)\n\n"
            "   --es310\n"
            "       Target OpenGL ES 3.10 for mobile GLSL rehydration\n\n"
            "   --gl410\n"
            "       Target desktop OpenGL 4.10 GLSL rehydration (forces desktop on mobile)\n\n"
            "   --gl430\n"
            "       Target desktop OpenGL 4.30 GLSL rehydration (forces desktop on mobile)\n\n"
            "   --emulate-desktop-packing\n"
            "       Emulate packing built-ins on desktop GL < 4.2 without\n"
            "       GL_ARB_shading_language_packing\n\n"
            "   --framebuffer-fetch\n"
            "       Enable GL_EXT_shader_framebuffer_fetch for mobile fragment subpasses\n\n"
            "   --omit-varying-locations\n"
            "       Omit layout(location = ...) qualifiers on inter-stage GLSL varyings\n\n"
            "   --multiview-views=<count>\n"
            "       Set GL_OVR_multiview2 num_views for multiview vertex shaders (1..255,\n"
            "       default: 2)\n\n"
            "   --workaround-powervr\n"
            "       Enable PowerVR workaround (gl_InstanceID wrapping and gather emulation)\n\n"
            "   --strip-texture-bias-offset\n"
            "       Strip bias/offset operands from implicit-LOD texture ops (GLSL/SPIR-V)\n\n"
    );

    const std::string from("MATINFO");
    for (size_t pos = usage.find(from); pos != std::string::npos; pos = usage.find(from, pos)) {
        usage.replace(pos, from.length(), execName);
    }
    printf("%s", usage.c_str());
}

static void license() {
    static const char *license[] = {
        #include "licenses/licenses.inc"
        nullptr
    };

    const char **p = &license[0];
    while (*p)
        std::cout << *p++ << std::endl;
}

static int handleArguments(int argc, char* argv[], Config* config) {
    static constexpr const char* OPTSTR = "hla:g:G:s:v:b:m:b:w:u:UXxyz";
    enum {
        DUMP_METAL_LIBRARY_OPTION = 1000,
        PRINT_IR_OPTION,
        PRINT_IR_STATS_OPTION,
        FROM_IR_OPTION,
        SPEC_CONST_OPTION,
        SPEC_MODE_OPTION,
        ES300_OPTION,
        ES310_OPTION,
        GL410_OPTION,
        GL430_OPTION,
        EMULATE_DESKTOP_PACKING_OPTION,
        FRAMEBUFFER_FETCH_OPTION,
        OMIT_VARYING_LOCATIONS_OPTION,
        MULTIVIEW_VIEWS_OPTION,
        WORKAROUND_POWERVR_OPTION,
        STRIP_TEXTURE_BIAS_OFFSET_OPTION,
    };
    static const utils::getopt::option OPTIONS[] = {
            { "help",                      utils::getopt::no_argument,       nullptr, 'h' },
            { "license",                   utils::getopt::no_argument,       nullptr, 'l' },
            { "analyze-spirv",             utils::getopt::required_argument, nullptr, 'a' },
            { "print-glsl",                utils::getopt::required_argument, nullptr, 'g' },
            { "print-essl1",               utils::getopt::required_argument, nullptr, 'G' },
            { "print-spirv",               utils::getopt::required_argument, nullptr, 's' },
            { "print-vkglsl",              utils::getopt::required_argument, nullptr, 'v' },
            { "print-metal",               utils::getopt::required_argument, nullptr, 'm' },
            { "print-wgsl",                utils::getopt::required_argument, nullptr, 'u' },
            { "print-dic-glsl",            utils::getopt::no_argument,       nullptr, 'x' },
            { "print-dic-essl1",           utils::getopt::no_argument,       nullptr, 'X' },
            { "print-dic-metal",           utils::getopt::no_argument,       nullptr, 'y' },
            { "print-dic-wgsl",            utils::getopt::no_argument,       nullptr, 'U' },
            { "print-dic-vk",              utils::getopt::no_argument,       nullptr, 'z' },
            { "dump-binary",               utils::getopt::required_argument, nullptr, 'b' },  // backwards compatibility
            { "dump-spirv-binary",         utils::getopt::required_argument, nullptr, 'b' },
            { "dump-metal-library",        utils::getopt::required_argument, nullptr, DUMP_METAL_LIBRARY_OPTION },
            { "web-server",                utils::getopt::required_argument, nullptr, 'w' },
            { "print-ir",                  utils::getopt::optional_argument, nullptr, PRINT_IR_OPTION },
            { "print-ir-stats",            utils::getopt::no_argument,       nullptr, PRINT_IR_STATS_OPTION },
            { "from-ir",                   utils::getopt::no_argument,       nullptr, FROM_IR_OPTION },
            { "spec-const",                utils::getopt::required_argument, nullptr, SPEC_CONST_OPTION },
            { "spec-mode",                 utils::getopt::required_argument, nullptr, SPEC_MODE_OPTION },
            { "es300",                     utils::getopt::no_argument,       nullptr, ES300_OPTION },
            { "es310",                     utils::getopt::no_argument,       nullptr, ES310_OPTION },
            { "gl410",                     utils::getopt::no_argument,       nullptr, GL410_OPTION },
            { "gl430",                     utils::getopt::no_argument,       nullptr, GL430_OPTION },
            { "emulate-desktop-packing",   utils::getopt::no_argument,       nullptr, EMULATE_DESKTOP_PACKING_OPTION },
            { "framebuffer-fetch",         utils::getopt::no_argument,       nullptr, FRAMEBUFFER_FETCH_OPTION },
            { "omit-varying-locations",    utils::getopt::no_argument,       nullptr, OMIT_VARYING_LOCATIONS_OPTION },
            { "multiview-views",           utils::getopt::required_argument, nullptr, MULTIVIEW_VIEWS_OPTION },
            { "workaround-powervr",        utils::getopt::no_argument,       nullptr, WORKAROUND_POWERVR_OPTION },
            { "strip-texture-bias-offset", utils::getopt::no_argument,       nullptr, STRIP_TEXTURE_BIAS_OFFSET_OPTION },
            { nullptr, 0, nullptr, 0 }  // termination of the utils::getopt::option list
    };

    auto parseIndexOrExit = [](const char* optName) -> uint64_t {
        uint64_t value = 0;
        if (!matinfo::parseUint64Strict(utils::getopt::optarg, value)) {
            std::cerr << "Invalid index '" << (utils::getopt::optarg ? utils::getopt::optarg : "")
                      << "' for " << optName << ": expected non-negative integer." << std::endl;
            exit(1);
        }
        return value;
    };

    auto setGlslTargetOrExit = [config](matinfo::GlslTarget target) {
        if (config->uir.glslTarget != matinfo::GlslTarget::DEFAULT &&
                config->uir.glslTarget != target) {
            std::cerr << "Conflicting GLSL target version flags (--es300, --es310, --gl410, and "
                         "--gl430 are mutually exclusive)."
                      << std::endl;
            exit(1);
        }
        config->uir.glslTarget = target;
        config->uir.hasRehydrateOption = true;
    };

    auto recordShaderAction = [config](ShaderAction action) {
        if (config->shaderAction != ShaderAction::NONE && config->shaderAction != action) {
            config->multipleShaderActions = true;
        }
        config->shaderAction = action;
    };

    int opt;
    int optionIndex = 0;

    while ((opt = utils::getopt::getopt_long(argc, argv, OPTSTR, OPTIONS, &optionIndex)) >= 0) {
        std::string error;
        switch (opt) {
            default:
                printUsage(argv[0]);
                exit(1);
            case 'h':
                printUsage(argv[0]);
                exit(0);
            case 'l':
                license();
                exit(0);
            case 'g':
                recordShaderAction(ShaderAction::GLSL);
                config->printGLSL = true;
                config->shaderIndex = parseIndexOrExit("--print-glsl");
                break;
            case 'G':
                recordShaderAction(ShaderAction::ESSL1);
                config->printESSL1 = true;
                config->shaderIndex = parseIndexOrExit("--print-essl1");
                break;
            case 's':
                recordShaderAction(ShaderAction::SPIRV);
                config->printSPIRV = true;
                config->shaderIndex = parseIndexOrExit("--print-spirv");
                break;
            case 'v':
                recordShaderAction(ShaderAction::VKGLSL);
                config->printSPIRV = true;
                config->shaderIndex = parseIndexOrExit("--print-vkglsl");
                config->transpile = true;
                break;
            case 'a':
                recordShaderAction(ShaderAction::ANALYZE_SPIRV);
                config->printSPIRV = true;
                config->shaderIndex = parseIndexOrExit("--analyze-spirv");
                config->analyze = true;
                break;
            case 'b':
                recordShaderAction(ShaderAction::DUMP_SPIRV);
                config->printSPIRV = true;
                config->shaderIndex = parseIndexOrExit("--dump-spirv-binary");
                config->binary = true;
                break;
            case 'm':
                recordShaderAction(ShaderAction::METAL);
                config->printMetal = true;
                config->shaderIndex = parseIndexOrExit("--print-metal");
                config->binary = false;
                break;
            case 'u':
                recordShaderAction(ShaderAction::WGSL);
                config->printWGSL = true;
                config->shaderIndex = parseIndexOrExit("--print-wgsl");
                break;
            case 'w': {
                uint64_t port = 0;
                if (!matinfo::parseUint64Strict(utils::getopt::optarg, port) || port > 65535u) {
                    std::cerr << "Invalid port '"
                              << (utils::getopt::optarg ? utils::getopt::optarg : "")
                              << "' for --web-server." << std::endl;
                    exit(1);
                }
                config->serverPort = static_cast<int>(port);
                break;
            }
            case 'x':
                config->printDictionaryGLSL = true;
                break;
            case 'X':
                config->printDictionaryESSL1 = true;
                break;
            case 'y':
                config->printDictionaryMetal = true;
                break;
            case 'z':
                config->printDictionarySPIRV = true;
                break;
            case 'U':
                config->printDictionaryWGSL = true;
                break;
            case DUMP_METAL_LIBRARY_OPTION:
                recordShaderAction(ShaderAction::DUMP_METAL_LIB);
                config->printMetal = true;
                config->shaderIndex = parseIndexOrExit("--dump-metal-library");
                config->binary = true;
                break;
            case PRINT_IR_OPTION:
                config->uir.printIr = true;
                if (utils::getopt::optarg != nullptr) {
                    if (!matinfo::parseUint32Strict(utils::getopt::optarg,
                            config->uir.irEntryIndex)) {
                        std::cerr << "Invalid entry index '" << utils::getopt::optarg
                                  << "' for --print-ir: expected non-negative 32-bit integer."
                                  << std::endl;
                        exit(1);
                    }
                    config->uir.hasIrEntryIndex = true;
                } else {
                    config->uir.hasIrEntryIndex = false;
                }
                break;
            case PRINT_IR_STATS_OPTION:
                config->uir.printIrStats = true;
                break;
            case FROM_IR_OPTION:
                config->uir.fromIr = true;
                break;
            case SPEC_CONST_OPTION:
                if (!matinfo::parseSpecConstOverride(utils::getopt::optarg,
                        config->uir.specOverrides, error)) {
                    std::cerr << error << std::endl;
                    exit(1);
                }
                config->uir.hasRehydrateOption = true;
                break;
            case SPEC_MODE_OPTION:
                if (!matinfo::parseSpecModeStrict(utils::getopt::optarg, config->uir.specMode,
                        error)) {
                    std::cerr << error << std::endl;
                    exit(1);
                }
                config->uir.hasRehydrateOption = true;
                break;
            case ES300_OPTION:
                setGlslTargetOrExit(matinfo::GlslTarget::ES_300);
                break;
            case ES310_OPTION:
                setGlslTargetOrExit(matinfo::GlslTarget::ES_310);
                break;
            case GL410_OPTION:
                setGlslTargetOrExit(matinfo::GlslTarget::GL_410);
                break;
            case GL430_OPTION:
                setGlslTargetOrExit(matinfo::GlslTarget::GL_430);
                break;
            case EMULATE_DESKTOP_PACKING_OPTION:
                config->uir.emulateDesktopPacking = true;
                config->uir.hasRehydrateOption = true;
                break;
            case FRAMEBUFFER_FETCH_OPTION:
                config->uir.useFramebufferFetch = true;
                config->uir.hasRehydrateOption = true;
                break;
            case OMIT_VARYING_LOCATIONS_OPTION:
                config->uir.omitVaryingLocations = true;
                config->uir.hasRehydrateOption = true;
                break;
            case MULTIVIEW_VIEWS_OPTION:
                if (!matinfo::parseMultiviewCountStrict(utils::getopt::optarg,
                        config->uir.multiviewViewCount, error)) {
                    std::cerr << error << std::endl;
                    exit(1);
                }
                config->uir.hasMultiviewViews = true;
                config->uir.hasRehydrateOption = true;
                break;
            case WORKAROUND_POWERVR_OPTION:
                config->uir.workaroundPowerVr = true;
                config->uir.hasRehydrateOption = true;
                break;
            case STRIP_TEXTURE_BIAS_OFFSET_OPTION:
                config->uir.stripTextureBiasOffset = true;
                config->uir.hasRehydrateOption = true;
                break;
        }
    }

    return utils::getopt::optind;
}

template<typename T>
static bool read(const filaflat::ChunkContainer& container, filamat::ChunkType type,
        T* value) noexcept {
    if (!container.hasChunk(type)) {
        return false;
    }

    auto [start, end] = container.getChunkRange(type);
    filaflat::Unflattener unflattener(start, end);
    return unflattener.read(value);
}

static std::ifstream::pos_type getFileSize(const char* filename) {
    std::ifstream in(filename, std::ifstream::ate | std::ifstream::binary);
    return in.tellg();
}

// Consumes SPIRV binary and produces a GLSL-ES string.
static void transpileSpirv(filament::backend::ShaderModel shaderModel,
        const std::vector<uint32_t>& spirv) {
    std::cout << ShaderExtractor::spirvToGLSL(shaderModel, spirv.data(), spirv.size()).c_str();
}

// Consumes SPIRV binary and produces an ordered map from "line number" to "GLSL string" where
// the line number is determined by line directives, and the GLSL string is one or more lines of
// transpiled GLSL-ES.
static std::map<int, std::string> transpileSpirvToLines(const std::vector<uint32_t>& spirv) {
    using namespace spirv_cross;

    CompilerGLSL::Options emitOptions;
    emitOptions.es = true;
    emitOptions.vulkan_semantics = true;
    emitOptions.emit_line_directives = true;

    CompilerGLSL glslCompiler(spirv);
    glslCompiler.set_common_options(emitOptions);
    std::string transpiled = glslCompiler.compile();

    std::map<int, std::string> result;
    const std::regex lineDirectivePattern("\\#line ([0-9]+)");

    std::istringstream ss(glslCompiler.compile());
    std::string glslCodeline;
    int currentLineNumber = -1;
    while (std::getline(ss, glslCodeline, '\n')) {
        std::smatch matchResult;
        if (std::regex_search(glslCodeline, matchResult, lineDirectivePattern)) {
            currentLineNumber = stoi(matchResult[1].str());
        } else {
            result[currentLineNumber] += glslCodeline + "\n";
        }
    }

    return result;
}

static void analyzeSpirv(const std::vector<uint32_t>& spirv, const char* disassembly) {
    using namespace std;

    const map<int, string> glsl = transpileSpirvToLines(spirv);
    const regex globalDecoratorPattern("OpDecorate (\\%[A-Za-z_0-9]+) RelaxedPrecision");
    const regex typeDefinitionPattern("(\\%[A-Za-z_0-9]+) = OpType[A-Z][a-z]+");
    const regex memberDecoratorPattern("OpMemberDecorate (\\%[A-Za-z_0-9]+) ([0-9]+) RelaxedPrecision");
    const regex lineDirectivePattern("OpLine (\\%[A-Za-z_0-9]+) ([0-9]+)");
    const regex binaryFunctionPattern("(\\%[A-Za-z_0-9]+).*(\\%[A-Za-z_0-9]+)");
    const regex operandPattern("(\\%[A-Za-z_0-9]+)");
    const regex sensitivePattern("OpComposite[A-Za-z]+");

    string spirvInstruction;
    smatch matchResult;

    // In the first pass, collect types and variables that are decorated as "relaxed".
    //
    // NOTE: We also collect struct members but do not use them in any analysis (yet).
    // In SPIR-V, struct fields are accessed through pointers, so we would need to:
    //
    // 1) Create a map of all OpConstant values (integers only, %int and %uint)
    // 2) Parse all "OpAccessChain" instructions and dereference their OpConstant arguments
    // 3) Follow through to the downstream OpStore / OpLoad
    //
    // Regarding struct field precision, the SPIR-V specification says:
    //
    //   When applied to a variable or structure member, all loads and stores from the decorated
    //   object may be treated as though they were decorated with RelaxedPrecision. Loads may also
    //   be decorated with RelaxedPrecision, in which case they are treated as operating at
    //   relaxed precision.

    set<string> relaxedPrecisionVariables;
    set<string> typeIds;
    {
        istringstream ss(disassembly);
        while (getline(ss, spirvInstruction, '\n')) {
            if (regex_search(spirvInstruction, matchResult, typeDefinitionPattern)) {
                typeIds.insert(matchResult[1].str());
            } else if (regex_search(spirvInstruction, matchResult, globalDecoratorPattern)) {
                relaxedPrecisionVariables.insert(matchResult[1].str());
            } else if (regex_search(spirvInstruction, matchResult, memberDecoratorPattern)) {
                string member = matchResult[1].str() + "." + matchResult[2].str();
                relaxedPrecisionVariables.insert(member);
            }
        }
    }

    // In the second pass, track line numbers and detect potential mixed precision.
    // The line directive are not necessarily in order (!) so we also track their ordering.

    map<int, string> mixedPrecisionInfo;
    vector<int> lineNumbers = {-1};
    {
        istringstream ss(disassembly);
        int currentLineNumber = -1;
        while (getline(ss, spirvInstruction, '\n')) {
            if (regex_search(spirvInstruction, matchResult, lineDirectivePattern)) {
                currentLineNumber = stoi(matchResult[2].str());
                lineNumbers.push_back(currentLineNumber);
            } else {

                // Trim out the leftmost whitespace.
                const string trimmed = regex_replace(spirvInstruction, regex("^\\s+"), string(""));

                // Check for mixed precision.
                bool mixed = false;
                int relaxed = -1;
                string remaining = trimmed;
                string info;
                while (regex_search(remaining, matchResult, operandPattern)) {
                    const string arg = matchResult[1].str();
                    if (typeIds.count(arg) == 0) {
                        if (relaxedPrecisionVariables.count(arg) > 0) {
                            mixed = relaxed == 0 ? true : mixed;
                            relaxed = 1;
                            info += arg + " ";
                        } else {
                            mixed = relaxed == 1 ? true : mixed;
                            relaxed = 0;
                        }
                    }
                    remaining = matchResult.suffix();
                }
                if (mixed && currentLineNumber > -1) {
                    if (regex_search(trimmed, matchResult, sensitivePattern)) {
                        info = "// " + trimmed + " ; relaxed = " + info + "\n";
                        mixedPrecisionInfo[currentLineNumber] += info;
                    }
                }
            }
        }
        if (currentLineNumber == -1) {
            cerr << "No #line directives found, did you use a debug version of matc?" << endl;
            return;
        }
    }

    // Finally, dump out the annotated GLSL.

    for (int lineNumber : lineNumbers) {
        if (!glsl.count(lineNumber)) {
            continue;
        }
        istringstream ss(glsl.at(lineNumber));
        string glslCodeline;
        bool firstLine = true;
        while (getline(ss, glslCodeline, '\n')) {
            cout << glslCodeline << endl;
            if (firstLine) {
                if (mixedPrecisionInfo.count(lineNumber)) {
                    string info = mixedPrecisionInfo.at(lineNumber);
                    cout << "// POTENTIAL MIXED PRECISION\n" << info;
                }
                firstLine = false;
            }
        }
    }
}

static void disassembleSpirv(const std::vector<uint32_t>& spirv, bool analyze) {
    utils::CString text = ShaderExtractor::spirvToText(spirv.data(), spirv.size());
    if (analyze) {
        analyzeSpirv(spirv, text.c_str());
    } else {
        std::cout << text.c_str() << std::endl;
    }
}

static void dumpSpirvBinary(const std::vector<uint32_t>& spirv, const std::string& filename) {
    std::ofstream out(filename, std::ofstream::binary);
    out.write((const char*) spirv.data(), spirv.size() * 4);
    std::cout << "Binary SPIR-V dumped to " << filename << std::endl;
}

static void dumpBinary(const uint8_t* data, size_t size, const std::string& filename) {
    std::ofstream out(filename, std::ofstream::binary);
    out.write(reinterpret_cast<const char*>(data), size);
}

static bool validateSpirvBinary(spv_context context, const std::vector<uint32_t>& spirv,
        std::string& error) {
    spv_diagnostic diagnostic = nullptr;
    spv_result_t const result =
            spvValidateBinary(context, spirv.data(), spirv.size(), &diagnostic);
    if (result == SPV_SUCCESS) {
        spvDiagnosticDestroy(diagnostic);
        return true;
    }
    std::ostringstream ss;
    ss << "SPIR-V validation failed";
    if (diagnostic != nullptr) {
        if (diagnostic->isTextSource) {
            ss << " at " << diagnostic->position.line << ":" << diagnostic->position.column;
        } else {
            ss << " at word " << diagnostic->position.index;
        }
        if (diagnostic->error != nullptr) {
            ss << ": " << diagnostic->error;
        }
        spvDiagnosticDestroy(diagnostic);
    }
    ss << ".";
    error = ss.str();
    return false;
}

static bool validateAndDisassembleRehydratedSpirv(const std::vector<uint32_t>& spirv,
        std::string& outText, std::string& error) {
    spv_context context = spvContextCreate(SPV_ENV_UNIVERSAL_1_3);
    if (context == nullptr) {
        error = "Failed to create SPIRV-Tools context.";
        return false;
    }
    if (!validateSpirvBinary(context, spirv, error)) {
        spvContextDestroy(context);
        return false;
    }
    spv_text text = nullptr;
    spv_diagnostic diagnostic = nullptr;
    uint32_t const options = SPV_BINARY_TO_TEXT_OPTION_INDENT |
            SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES;
    spv_result_t const result = spvBinaryToText(
            context, spirv.data(), spirv.size(), options, &text, &diagnostic);
    if (result != SPV_SUCCESS || text == nullptr || text->str == nullptr) {
        error = "SPIR-V disassembly failed";
        if (diagnostic != nullptr && diagnostic->error != nullptr) {
            error += ": ";
            error += diagnostic->error;
        }
        error += ".";
        spvDiagnosticDestroy(diagnostic);
        spvTextDestroy(text);
        spvContextDestroy(context);
        return false;
    }
    outText.assign(text->str, text->length);
    spvDiagnosticDestroy(diagnostic);
    spvTextDestroy(text);
    spvContextDestroy(context);
    return true;
}

static bool rehydrateFromUir(const Config& config, const ChunkContainer& container) {
    matinfo::UirPackageInfo pkgInfo;
    std::string error;
    if (!matinfo::parseUirPackage(container, pkgInfo, error)) {
        std::cerr << error << std::endl;
        return false;
    }

    if (config.shaderIndex > std::numeric_limits<uint32_t>::max()) {
        std::cerr << "UIR entry index " << config.shaderIndex << " out of range (entry count: "
                  << pkgInfo.view.entryCount() << ")." << std::endl;
        return false;
    }
    uint32_t const entryIndex = static_cast<uint32_t>(config.shaderIndex);

    uint16_t requiredApi = 0u;
    const char* targetName = "";
    matinfo::RehydrateTarget target = matinfo::RehydrateTarget::GLSL;
    if (config.printGLSL) {
        requiredApi = filair::API_OPENGL;
        targetName = "OpenGL/GLSL";
        target = matinfo::RehydrateTarget::GLSL;
    } else if (config.printSPIRV) {
        requiredApi = filair::API_VULKAN;
        targetName = "Vulkan/SPIR-V";
        target = matinfo::RehydrateTarget::SPIRV;
    } else if (config.printMetal) {
        requiredApi = filair::API_METAL;
        targetName = "Metal/MSL";
        target = matinfo::RehydrateTarget::MSL;
    } else {
        std::cerr << "Unsupported shader target for --from-ir." << std::endl;
        return false;
    }

    if (!matinfo::validateUirEntryForApi(pkgInfo, entryIndex, requiredApi, targetName, error)) {
        std::cerr << error << std::endl;
        return false;
    }

    filair::RehydrateOptions opts;
    if (!matinfo::buildRehydrateOptions(pkgInfo.view, entryIndex, config.uir, target, opts,
            std::cerr, error)) {
        std::cerr << error << std::endl;
        return false;
    }

    filair::EntryRecord const& entry = pkgInfo.view.entry(entryIndex);

    if (config.printGLSL) {
#if defined(FILAIR_ENABLE_GLSL)
        filair::TextBuffer glsl;
        if (!filair::rehydrateGlsl(pkgInfo.view, entryIndex, opts, glsl)) {
            std::cerr << "Failed to rehydrate GLSL shader from MAT_UIR entry " << entryIndex
                      << "." << std::endl;
            return false;
        }
        std::cout.write(glsl.data(), static_cast<std::streamsize>(glsl.size()));
        return true;
#else
        std::cerr << "GLSL rehydration is disabled in this build of filair." << std::endl;
        return false;
#endif
    }

    if (config.printSPIRV) {
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> spirv;
        if (!filair::rehydrateSpirv(pkgInfo.view, entryIndex, opts, spirv)) {
            std::cerr << "Failed to rehydrate SPIR-V shader from MAT_UIR entry " << entryIndex
                      << "." << std::endl;
            return false;
        }
        if (config.binary) {
            spv_context context = spvContextCreate(SPV_ENV_UNIVERSAL_1_3);
            if (context != nullptr) {
                std::string valError;
                if (!validateSpirvBinary(context, spirv, valError)) {
                    std::cerr << "Warning: " << valError << std::endl;
                }
                spvContextDestroy(context);
            }
            std::ofstream out("out.spv", std::ofstream::binary);
            out.write(reinterpret_cast<const char*>(spirv.data()),
                    static_cast<std::streamsize>(spirv.size() * sizeof(uint32_t)));
            if (!out) {
                std::cerr << "Failed to write binary SPIR-V to out.spv." << std::endl;
                return false;
            }
            std::cout << "Binary SPIR-V dumped to out.spv" << std::endl;
            return true;
        }
        if (config.transpile) {
            if (entry.shaderModel != uint8_t(filament::backend::ShaderModel::MOBILE) &&
                    entry.shaderModel != uint8_t(filament::backend::ShaderModel::DESKTOP)) {
                std::cerr << "Unsupported shader model " << unsigned(entry.shaderModel)
                          << " on MAT_UIR entry " << entryIndex << " for --print-vkglsl."
                          << std::endl;
                return false;
            }
            try {
                transpileSpirv(static_cast<filament::backend::ShaderModel>(entry.shaderModel),
                        spirv);
            } catch (const std::exception& e) {
                std::cerr << "Failed to transpile rehydrated SPIR-V to GLSL: " << e.what()
                          << std::endl;
                return false;
            }
            return true;
        }
        std::string disassembly;
        if (!validateAndDisassembleRehydratedSpirv(spirv, disassembly, error)) {
            std::cerr << error << std::endl;
            return false;
        }
        if (config.analyze) {
            try {
                analyzeSpirv(spirv, disassembly.c_str());
            } catch (const std::exception& e) {
                std::cerr << "Failed to analyze rehydrated SPIR-V: " << e.what() << std::endl;
                return false;
            }
        } else {
            std::cout << disassembly << std::endl;
        }
        return true;
#else
        std::cerr << "SPIR-V rehydration is disabled in this build of filair." << std::endl;
        return false;
#endif
    }

    if (config.printMetal) {
#if defined(FILAIR_ENABLE_MSL)
        if (entry.stage == 2u) {
            std::cerr << "Metal rehydration does not support compute entries (entry " << entryIndex
                      << ")." << std::endl;
            return false;
        }
        if (!matinfo::validateMslSidebandForEntry(pkgInfo, entryIndex, error)) {
            std::cerr << error << std::endl;
            return false;
        }
        filair::TextBuffer msl;
        if (!filair::rehydrateMsl(pkgInfo.view, entryIndex, opts, msl)) {
            std::cerr << "Failed to rehydrate Metal shader from MAT_UIR entry " << entryIndex;
            if (!pkgInfo.hasSideband) {
                std::cerr << " (MAT_UIRS sideband chunk is absent)";
            }
            std::cerr << "." << std::endl;
            return false;
        }
        std::cout.write(msl.data(), static_cast<std::streamsize>(msl.size()));
        return true;
#else
        std::cerr << "Metal rehydration is disabled in this build of filair." << std::endl;
        return false;
#endif
    }

    return false;
}

static bool parseChunks(Config config, void* data, size_t size) {
    using namespace filament::matdbg;
    ChunkContainer container(data, size);
    if (!container.parse()) {
        std::cerr << "Failed to parse material chunk container." << std::endl;
        return false;
    }

    bool const hasUir = container.hasChunk(filamat::ChunkType::MaterialUir);
    bool const hasAnyShaderPrint = config.printGLSL || config.printESSL1 || config.printSPIRV ||
            config.printMetal || config.printWGSL;

    if (config.uir.fromIr && !hasAnyShaderPrint) {
        std::cerr << "--from-ir requires one of --print-glsl, --print-spirv, --print-vkglsl, "
                     "--dump-spirv-binary, --analyze-spirv, or --print-metal."
                  << std::endl;
        return false;
    }

    if (config.uir.printIrStats || config.uir.printIr) {
        if (hasAnyShaderPrint || config.serverPort != 0) {
            std::cerr << "Cannot combine --print-ir / --print-ir-stats with shader inspection or "
                         "--web-server flags."
                      << std::endl;
            return false;
        }
        if (config.uir.hasRehydrateOption) {
            std::cerr << "Warning: UIR rehydration options do not apply to --print-ir / "
                         "--print-ir-stats."
                      << std::endl;
        }
        matinfo::UirPackageInfo pkgInfo;
        std::string error;
        if (!matinfo::parseUirPackage(container, pkgInfo, error)) {
            std::cerr << error << std::endl;
            return false;
        }
        if (config.uir.printIrStats) {
            matinfo::printUirStats(std::cout, pkgInfo);
            if (config.uir.printIr) {
                std::cout << "\n";
            }
        }
        if (config.uir.printIr) {
            if (!matinfo::printUir(std::cout, std::cerr, container, pkgInfo,
                    config.uir.hasIrEntryIndex, config.uir.irEntryIndex)) {
                return false;
            }
        }
        return true;
    }

    if (config.serverPort) {
        // Spin up a web server on a secondary thread.
        DebugServer server(Backend::DEFAULT, filament::backend::ShaderLanguage::ESSL3,
                filament::matdbg::DbgShaderModel::MATINFO, config.serverPort);
        if (!server.isReady()) {
            return false;
        }

        // Notify the server that we have a filamat file.
        utils::CString name;
        read(container, filamat::MaterialName, &name);
        server.addMaterial(name, data, size);

        // Keep listening until the user does Ctrl+C.
        while (true) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        }

        return true;
    }

    if (hasAnyShaderPrint) {
        if (config.multipleShaderActions && config.uir.fromIr) {
            std::cerr << "Specify only one shader inspection flag at a time with --from-ir."
                      << std::endl;
            return false;
        }
        if (config.printGLSL || config.printSPIRV || (config.printMetal && !config.binary)) {
            filamat::ChunkType const legacyChunk = config.printGLSL
                    ? filamat::ChunkType::MaterialGlsl
                    : (config.printSPIRV ? filamat::ChunkType::MaterialSpirv
                                         : filamat::ChunkType::MaterialMetal);
            if (config.uir.fromIr || (hasUir && !container.hasChunk(legacyChunk))) {
                if (config.multipleShaderActions) {
                    std::cerr << "Specify only one shader inspection flag at a time when "
                                 "rehydrating from MAT_UIR."
                              << std::endl;
                    return false;
                }
                return rehydrateFromUir(config, container);
            }
            if (config.uir.hasRehydrateOption) {
                std::cerr << "Warning: UIR rehydration options are ignored when printing the "
                             "legacy shader chunk (pass --from-ir to rehydrate from MAT_UIR)."
                          << std::endl;
            }
        } else if (config.printESSL1) {
            if (config.uir.fromIr) {
                std::cerr << "--from-ir is not supported with --print-essl1 (ESSL 1.0 is excluded "
                             "from MAT_UIR)."
                          << std::endl;
                return false;
            }
            if (hasUir && !container.hasChunk(filamat::ChunkType::MaterialEssl1)) {
                std::cerr << "Material does not contain an ESSL1 shader chunk (ESSL 1.0 is "
                             "excluded from MAT_UIR)."
                          << std::endl;
                return false;
            }
        } else if (config.printWGSL) {
            if (config.uir.fromIr) {
                std::cerr << "--from-ir is not supported with --print-wgsl (WGSL rehydration is "
                             "not yet implemented)."
                          << std::endl;
                return false;
            }
            if (hasUir && !container.hasChunk(filamat::ChunkType::MaterialWgsl)) {
                std::cerr << "Material does not contain a WGSL shader chunk (WGSL rehydration "
                             "from MAT_UIR is not yet implemented)."
                          << std::endl;
                return false;
            }
        } else if (config.printMetal && config.binary) {
            if (config.uir.fromIr) {
                std::cerr << "--from-ir is not supported with --dump-metal-library." << std::endl;
                return false;
            }
            if (hasUir && !container.hasChunk(filamat::ChunkType::MaterialMetalLibrary)) {
                std::cerr << "Material does not contain a Metal precompiled library chunk "
                             "(--dump-metal-library is not supported from MAT_UIR)."
                          << std::endl;
                return false;
            }
        }

        filaflat::ShaderContent content;
        std::vector<ShaderInfo> info;

        if (config.printGLSL) {
            ShaderExtractor parser(filament::backend::ShaderLanguage::ESSL3, data, size);
            if (!parser.parse()) {
                return false;
            }

            info.resize(getShaderCount(container, filamat::ChunkType::MaterialGlsl));
            if (!getShaderInfo(container, info.data(), filamat::ChunkType::MaterialGlsl)) {
                std::cerr << "Failed to parse GLSL chunk." << std::endl;
                return false;
            }

            if (config.shaderIndex >= info.size()) {
                std::cerr << "Shader index out of range." << std::endl;
                return false;
            }

            const auto& item = info[config.shaderIndex];
            if (!parser.getShader(item.shaderModel, item.variant, item.pipelineStage, content) ||
                    content.empty()) {
                std::cerr << "Failed to extract GLSL shader." << std::endl;
                return false;
            }

            // Cast to char* to print as a string rather than hex value.
            std::cout << (const char*) content.data();

            return true;
        }

        if (config.printESSL1) {
            ShaderExtractor parser(filament::backend::ShaderLanguage::ESSL1, data, size);
            if (!parser.parse()) {
                return false;
            }

            info.resize(getShaderCount(container, filamat::ChunkType::MaterialEssl1));
            if (!getShaderInfo(container, info.data(), filamat::ChunkType::MaterialEssl1)) {
                std::cerr << "Failed to parse ESSL1 chunk." << std::endl;
                return false;
            }

            if (config.shaderIndex >= info.size()) {
                std::cerr << "Shader index out of range." << std::endl;
                return false;
            }

            const auto& item = info[config.shaderIndex];
            if (!parser.getShader(item.shaderModel, item.variant, item.pipelineStage, content) ||
                    content.empty()) {
                std::cerr << "Failed to extract ESSL1 shader." << std::endl;
                return false;
            }

            // Cast to char* to print as a string rather than hex value.
            std::cout << (const char*) content.data();

            return true;
        }

        if (config.printSPIRV) {
            ShaderExtractor parser(filament::backend::ShaderLanguage::SPIRV, data, size);
            if (!parser.parse()) {
                return false;
            }

            info.resize(getShaderCount(container, filamat::ChunkType::MaterialSpirv));
            if (!getShaderInfo(container, info.data(), filamat::ChunkType::MaterialSpirv)) {
                std::cerr << "Failed to parse SPIRV chunk." << std::endl;
                return false;
            }

            if (config.shaderIndex >= info.size()) {
                std::cerr << "Shader index out of range." << std::endl;
                return false;
            }

            const auto& item = info[config.shaderIndex];
            if (!parser.getShader(item.shaderModel, item.variant, item.pipelineStage, content)) {
                std::cerr << "Failed to extract SPIRV shader." << std::endl;
                return false;
            }

            // Build std::vector<uint32_t> since that's what the Khronos libraries consume.
            if ((content.size() % 4) != 0) {
                std::cerr << "Invalid SPIRV shader size." << std::endl;
                return false;
            }
            uint32_t const* words = reinterpret_cast<uint32_t const*>(content.data());
            const std::vector<uint32_t> spirv(words, words + content.size() / 4);

            if (config.transpile) {
                transpileSpirv(item.shaderModel, spirv);
            } else if (config.binary) {
                dumpSpirvBinary(spirv, "out.spv");
            } else {
                disassembleSpirv(spirv, config.analyze);
            }

            return true;
        }
        if (config.printMetal) {
            const filament::backend::ShaderLanguage language = config.binary
                    ? filament::backend::ShaderLanguage::METAL_LIBRARY
                    : filament::backend::ShaderLanguage::MSL;
            ShaderExtractor parser(language, data, size);
            if (!parser.parse()) {
                return false;
            }

            const filamat::ChunkType chunkType = config.binary
                    ? filamat::ChunkType::MaterialMetalLibrary
                    : filamat::ChunkType::MaterialMetal;
            size_t shaderCount = getShaderCount(container, chunkType);
            info.resize(shaderCount);
            if (!getShaderInfo(container, info.data(), chunkType)) {
                std::cerr << "Failed to parse Metal chunk." << std::endl;
                return false;
            }

            if (config.shaderIndex >= info.size()) {
                std::cerr << "Shader index out of range." << std::endl;
                return false;
            }

            const auto& item = info[config.shaderIndex];
            if (!parser.getShader(item.shaderModel, item.variant, item.pipelineStage, content)) {
                return false;
            }

            if (config.binary) {
                dumpBinary(content.data(), content.size(), "out.metallib");
            } else if (content.empty()) {
                std::cerr << "Failed to extract Metal shader." << std::endl;
                return false;
            } else {
                std::cout << (const char*) content.data();
            }

            return true;
        }
        if (config.printWGSL) {
            ShaderExtractor parser(filament::backend::ShaderLanguage::WGSL, data, size);
            if (!parser.parse()) {
                return false;
            }

            size_t const shaderCount = getShaderCount(container, filamat::ChunkType::MaterialWgsl);
            info.resize(shaderCount);
            if (!getShaderInfo(container, info.data(), filamat::ChunkType::MaterialWgsl)) {
                std::cerr << "Failed to parse WebGPU chunk." << std::endl;
                return false;
            }

            if (config.shaderIndex >= info.size()) {
                std::cerr << "Shader index out of range." << std::endl;
                return false;
            }

            const auto& item = info[config.shaderIndex];
            if (!parser.getShader(item.shaderModel, item.variant, item.pipelineStage, content) ||
                    content.empty()) {
                std::cerr << "Failed to extract WebGPU shader." << std::endl;
                return false;
            }

            // Cast to char* to print as a string rather than hex value.
            std::cout << (const char*) content.data();

            return true;
        }
    }

    TextWriter writer;

    if (config.printDictionaryGLSL || config.printDictionaryESSL1 || config.printDictionarySPIRV ||
            config.printDictionaryMetal || config.printDictionaryWGSL) {
        ShaderExtractor parser(
            (config.printDictionaryGLSL ? filament::backend::ShaderLanguage::ESSL3 :
             (config.printDictionaryESSL1 ? filament::backend::ShaderLanguage::ESSL1 :
              (config.printDictionarySPIRV ? filament::backend::ShaderLanguage::SPIRV :
                (config.printDictionaryMetal ? filament::backend::ShaderLanguage::MSL :
                filament::backend::ShaderLanguage::WGSL)))), data, size);

        if (!parser.parse()) {
            return false;
        }

        BlobDictionary dictionary;
        if (!parser.getDictionary(dictionary)) {
            return false;
        }

        std::vector<uint32_t> counts(dictionary.size(), 0);
        bool hasCounts = false;

        filamat::ChunkType chunkType = filamat::ChunkType::Unknown;
        if (config.printDictionaryGLSL) {
            chunkType = filamat::ChunkType::MaterialGlsl;
        } else if (config.printDictionaryESSL1) {
            chunkType = filamat::ChunkType::MaterialEssl1;
        } else if (config.printDictionaryMetal) {
            chunkType = filamat::ChunkType::MaterialMetal;
        } else if (config.printDictionaryWGSL) {
            chunkType = filamat::ChunkType::MaterialWgsl;
        }

        size_t indicesSize = 0;
        if (chunkType != filamat::ChunkType::Unknown) {
            filaflat::MaterialChunk materialChunk(container);
            if (materialChunk.initialize(chunkType)) {
                indicesSize = materialChunk.getDictionaryOccurrences(counts);
                hasCounts = true;
            }
        }

        size_t dictSize = 0;
        size_t compressedDictSize = 0;
        for (uint32_t i = 0; i < dictionary.size(); i++) {
            if (config.printDictionarySPIRV) {
                dictSize += smolv::GetDecodedBufferSize(dictionary[i].data(), dictionary[i].size());
                compressedDictSize += dictionary[i].size();
            } else {
                // Null-terminated string sizes map physically 1:1 with uncompressed Dictionary byte bounds
                dictSize += dictionary[i].size();
            }
        }

        if (config.printDictionarySPIRV) {
            std::cout << "Dictionary size: " << dictSize << " bytes (compressed: "
                      << compressedDictSize << " bytes)" << std::endl;
        } else {
            std::cout << "Dictionary size: " << dictSize << " bytes" << std::endl;
        }
        if (hasCounts) {
            std::cout << "Indices size: " << indicesSize << " bytes" << std::endl;
        }
        std::cout << std::endl;

        uint32_t index = 0;
        for (auto const& i : dictionary) {
            if (hasCounts && counts[index] == 0) {
                index++;
                continue;
            }

            if (config.printDictionarySPIRV) {
                size_t const decodedBlobSize = smolv::GetDecodedBufferSize(i.data(), i.size());
                std::cout << std::setw(4) << index << " | "
                          << decodedBlobSize << " bytes (compressed: " << i.size() << " bytes)"
                          << std::endl;
                index++;
                continue;
            }

            std::string str(reinterpret_cast<const char*>(i.data()),
                    i.size() > 0 ? i.size() - 1 : 0);
            // Replace \n with literal \n
            size_t pos = 0;
            while ((pos = str.find('\n', pos)) != std::string::npos) {
                str.replace(pos, 1, "\\n");
                pos += 2;
            }
            if (hasCounts) {
                int const bytes = (index < 240) ? 1 : ((index < 4080) ? 2 : 3);
                std::cout << std::setw(6) << counts[index] << " | "
                          << std::setw(4) << index << " | "
                          << bytes << " | "
                          << str << std::endl;
            } else {
                std::cout << str << std::endl;
            }
            index++;
        }

        return true;
    }

    matinfo::UirPackageInfo uirInfo;
    if (hasUir) {
        std::string error;
        if (!matinfo::parseUirPackage(container, uirInfo, error)) {
            std::cerr << error << std::endl;
            return false;
        }
    }

    if (config.uir.hasRehydrateOption) {
        std::cerr << "Warning: UIR rehydration options only apply when rehydrating shaders from "
                     "MAT_UIR."
                  << std::endl;
    }

    if (!writer.writeMaterialInfo(container)) {
        return false;
    }

    std::cout << writer.getString();
    if (hasUir) {
        matinfo::printUirSummary(std::cout, container, uirInfo);
    }

    return true;
}

// Parse the contents of .inc files, which look like: "0xba, 0xdf, 0xf0" etc. Happily, istream
// skips over whitespace and commas, and stoul takes care of leading "0x" when parsing hex.
static bool parseTextBlob(Config config, std::istream& in) {
    std::vector<uint8_t> bytes;
    std::string hexcode;
    while (in >> hexcode) {
        try {
            size_t pos = 0;
            unsigned long const value =
                    (hexcode[0] != '+' && hexcode[0] != '-') ? std::stoul(hexcode, &pos, 16) : 256;
            bool const validTail = pos == hexcode.size() ||
                    (pos + 1 == hexcode.size() && hexcode[pos] == ',');
            if (pos == 0 || value > 0xFFul || !validTail) {
                std::cerr << "Invalid hex byte '" << hexcode << "' in source material."
                          << std::endl;
                return false;
            }
            bytes.push_back(static_cast<uint8_t>(value));
        } catch (const std::exception&) {
            std::cerr << "Invalid hex byte '" << hexcode << "' in source material." << std::endl;
            return false;
        }
    }
    // Keep the container base 8-byte aligned to match EIFF MAT_UIR alignment padding.
    std::vector<uint64_t> aligned((bytes.size() + sizeof(uint64_t) - 1u) / sizeof(uint64_t), 0u);
    if (!bytes.empty()) {
        std::memcpy(aligned.data(), bytes.data(), bytes.size());
    }
    return parseChunks(config, aligned.data(), bytes.size());
}

static bool parseBinary(Config config, std::istream& in, long fileSize) {
    size_t const byteSize = static_cast<size_t>(fileSize);
    // Keep the container base 8-byte aligned to match EIFF MAT_UIR alignment padding.
    std::vector<uint64_t> aligned((byteSize + sizeof(uint64_t) - 1u) / sizeof(uint64_t), 0u);
    if (in.read(reinterpret_cast<char*>(aligned.data()), fileSize)) {
        return parseChunks(config, aligned.data(), byteSize);
    }
    std::cerr << "Could not read the source material." << std::endl;
    return false;
}

int main(int argc, char* argv[]) {
    Config config;
    int const optionIndex = handleArguments(argc, argv, &config);

    int const numArgs = argc - optionIndex;
    if (numArgs < 1) {
        printUsage(argv[0]);
        return 1;
    }

    Path const src(argv[optionIndex]);
    if (!src.exists()) {
        std::cerr << "The source material " << src << " does not exist." << std::endl;
        uint32_t parsedIndex = 0;
        if (config.uir.printIr && !config.uir.hasIrEntryIndex && numArgs >= 2 &&
                matinfo::parseUint32Strict(argv[optionIndex], parsedIndex)) {
            std::cerr << "Hint: pass the entry index with '=' (e.g. --print-ir="
                      << argv[optionIndex] << ")." << std::endl;
        }
        return 1;
    }

    long const fileSize = static_cast<long>(getFileSize(src.c_str()));
    if (fileSize <= 0) {
        std::cerr << "The source material " << src << " is invalid." << std::endl;
        return 1;
    }

    std::ifstream in(src.c_str(), std::ifstream::in | std::ios::binary);
    if (in.is_open()) {
        if (src.getExtension() == "inc") {
            return parseTextBlob(config, in) ? 0 : 1;
        } else {
            return parseBinary(config, in, fileSize) ? 0 : 1;
        }
    } else {
        std::cerr << "Could not open the source material " << src << std::endl;
        return 1;
    };

    return 0;
}
