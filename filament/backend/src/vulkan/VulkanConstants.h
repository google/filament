/*
 * Copyright (C) 2021 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANCONSTANTS_H
#define TNT_FILAMENT_BACKEND_VULKANCONSTANTS_H

#include <utils/Logger.h>

#include <stdint.h>

// In debug builds, we enable validation layers and set up a debug callback.
//
// To enable validation layers in Android, also be sure to set the jniLibs property in the gradle
// file for your app by adding the following lines into the "android" section. This copies the
// appropriate libraries from the NDK to the device. This makes the aar much larger, so it should be
// avoided in release builds.
//
// sourceSets.main.jniLibs {
//   srcDirs = ["${android.ndkDirectory}/sources/third_party/vulkan/src/build-android/jniLibs"]
// }
//
// If gradle claims that your NDK is not installed, try checking what versions you have with
// `ls $ANDROID_HOME/ndk` then direct gradle by adding something like this to the "android" section:
//
//     ndkVersion "23.1.7779620"
//
// Also consider changing the root `gradle.properties` to point to a debug build, although this is
// not required for validation.

// FVK is short for Filament Vulkan

// Enables Android systrace
#define FVK_DEBUG_SYSTRACE                0x00000001

// Group markers are used to denote collections of GPU commands.  It is typically at the
// granualarity of a renderpass. You can enable this along with FVK_DEBUG_DEBUG_UTILS to take
// advantage of vkCmdBegin/EndDebugUtilsLabelEXT. You can also just enable this with
// FVK_DEBUG_PRINT_GROUP_MARKERS to print the current marker to stdout.
#define FVK_DEBUG_GROUP_MARKERS           0x00000002

#define FVK_DEBUG_TEXTURE                 0x00000004
#define FVK_DEBUG_LAYOUT_TRANSITION       0x00000008
#define FVK_DEBUG_COMMAND_BUFFER          0x00000010
#define FVK_DEBUG_DUMP_API                0x00000020
#define FVK_DEBUG_VALIDATION              0x00000040
#define FVK_DEBUG_PRINT_GROUP_MARKERS     0x00000080
#define FVK_DEBUG_BLIT_FORMAT             0x00000100
#define FVK_DEBUG_BLITTER                 0x00000200
#define FVK_DEBUG_FBO_CACHE               0x00000400
#define FVK_DEBUG_SHADER_MODULE           0x00000800
#define FVK_DEBUG_READ_PIXELS             0x00001000
#define FVK_DEBUG_PIPELINE_CACHE          0x00002000
#define FVK_DEBUG_STAGING_ALLOCATION      0x00004000

// Enable the debug utils extension if it is available. This will also try to set the name on
// renderpasses, framebuffers, and more.
#define FVK_DEBUG_DEBUG_UTILS             0x00008000

// Use this to debug potential Handle/Resource leakage. It will print out reference counts for all
// the currently active resources.
#define FVK_DEBUG_RESOURCE_LEAK           0x00010000

// Set this to enable logging "only" to one output stream. This is useful in the case where we want
// to debug with print statements and want ordered logging (e.g LOG(INFO) and LOG(ERROR) will not
// appear in order of calls).
#define FVK_DEBUG_FORCE_LOG_TO_I          0x00020000

// Enable a minimal set of traces to assess the performance of the backend.
// All other debug features must be disabled.
#define FVK_DEBUG_PROFILING               0x00040000

#define FVK_DEBUG_VULKAN_BUFFER_CACHE     0x00080000

// Useful default combinations
#define FVK_DEBUG_EVERYTHING              (0xFFFFFFFF & ~FVK_DEBUG_PROFILING)
#define FVK_DEBUG_PERFORMANCE             FVK_DEBUG_SYSTRACE

#if defined(FILAMENT_BACKEND_DEBUG_FLAG)
#define FVK_DEBUG_FORWARDED_FLAG (FILAMENT_BACKEND_DEBUG_FLAG & FVK_DEBUG_EVERYTHING)
#else
#define FVK_DEBUG_FORWARDED_FLAG 0
#endif

#ifndef NDEBUG
#define FVK_DEBUG_FLAGS (FVK_DEBUG_PERFORMANCE | FVK_DEBUG_FORWARDED_FLAG)
#else
#define FVK_DEBUG_FLAGS 0
#endif

// Override the debug flags if we are forcing profiling mode
#if defined(FILAMENT_FORCE_PROFILING_MODE)
#undef FVK_DEBUG_FLAGS
#define FVK_DEBUG_FLAGS (FVK_DEBUG_PROFILING)
#endif

#define FVK_ENABLED(flags) (((FVK_DEBUG_FLAGS) & (flags)) == (flags))

// Group marker only works only if validation or debug utils is enabled since it uses
// vkCmd(Begin/End)DebugUtilsLabelEXT or vkCmdDebugMarker(Begin/End)EXT
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
static_assert(FVK_ENABLED(FVK_DEBUG_DEBUG_UTILS) || FVK_ENABLED(FVK_DEBUG_VALIDATION));
#endif

// Ensure dependencies are met between debug options
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
static_assert(FVK_ENABLED(FVK_DEBUG_GROUP_MARKERS));
#endif

#if FVK_ENABLED(FVK_DEBUG_PROFILING) && FVK_DEBUG_FLAGS != FVK_DEBUG_PROFILING
#error PROFILING is exclusive; all other debug features must be disabled.
#endif

// end dependcy checks

// Shorthand for combination of enabled debug flags
#if FVK_ENABLED(FVK_DEBUG_DEBUG_UTILS) && FVK_ENABLED(FVK_DEBUG_TEXTURE)
#define FVK_ENABLED_DEBUG_SAMPLER_NAME 1
#else
#define FVK_ENABLED_DEBUG_SAMPLER_NAME 0
#endif

// end shorthands

#if FVK_DEBUG_FLAGS == FVK_DEBUG_PROFILING

    #ifndef NDEBUG
        #error PROFILING is meaningless in DEBUG mode.
    #endif

    #define FVK_SYSTRACE_CONTEXT()
    #define FVK_SYSTRACE_START(marker)
    #define FVK_SYSTRACE_END()
    #define FVK_SYSTRACE_SCOPE()
    #define FVK_PROFILE_MARKER(marker)  PROFILE_SCOPE(marker)

#elif FVK_ENABLED(FVK_DEBUG_SYSTRACE)

    #include <private/utils/Tracing.h>

    #define FVK_SYSTRACE_CONTEXT()      FILAMENT_TRACING_CONTEXT(FILAMENT_TRACING_CATEGORY_FILAMENT)
    #define FVK_SYSTRACE_START(marker)  FILAMENT_TRACING_NAME_BEGIN(FILAMENT_TRACING_CATEGORY_FILAMENT, marker)
    #define FVK_SYSTRACE_END()          FILAMENT_TRACING_NAME_END(FILAMENT_TRACING_CATEGORY_FILAMENT)
    #define FVK_SYSTRACE_SCOPE()        FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT)
    #define FVK_PROFILE_MARKER(marker)  FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT)

#else
    #define FVK_SYSTRACE_CONTEXT()
    #define FVK_SYSTRACE_START(marker)
    #define FVK_SYSTRACE_END()
    #define FVK_SYSTRACE_SCOPE()
    #define FVK_PROFILE_MARKER(marker)
#endif

// In some instances, we want to enable systrace markers regardless of the build type (ie.e debug vs.
// release) or the compile-time configuration (i.e. FVK_DEBUG_SYSTRACE).
#define FVK_ALWAYS_ON_SYSTRACE_CONTEXT()      FILAMENT_TRACING_CONTEXT(FILAMENT_TRACING_CATEGORY_FILAMENT)
#define FVK_ALWAYS_ON_SYSTRACE_START(marker)  FILAMENT_TRACING_NAME_BEGIN(FILAMENT_TRACING_CATEGORY_FILAMENT, marker)
#define FVK_ALWAYS_ON_SYSTRACE_END()          FILAMENT_TRACING_NAME_END(FILAMENT_TRACING_CATEGORY_FILAMENT)
#define FVK_ALWAYS_ON_SYSTRACE_SCOPE()        FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT)

#ifndef FVK_HANDLE_ARENA_SIZE_IN_MB
#define FVK_HANDLE_ARENA_SIZE_IN_MB 8
#endif

#if FVK_ENABLED(FVK_DEBUG_FORCE_LOG_TO_I)
    #define FVK_LOGI LOG(INFO)
    #define FVK_LOGD FVK_LOGI
    #define FVK_LOGE FVK_LOGI
    #define FVK_LOGW FVK_LOGI
#else
    #define FVK_LOGE LOG(ERROR)
    #define FVK_LOGW LOG(WARNING)
    #define FVK_LOGD DLOG(INFO)
    #define FVK_LOGI LOG(INFO)
#endif

// All vkCreate* functions take an optional allocator. For now we select the default allocator by
// passing in a null pointer, and we highlight the argument by using the VKALLOC constant.
constexpr struct VkAllocationCallbacks* VKALLOC = nullptr;

constexpr static const int FVK_REQUIRED_VERSION_MAJOR = 1;
constexpr static const int FVK_REQUIRED_VERSION_MINOR = 1;

// Maximum number of VkCommandBuffer handles managed simultaneously by VulkanCommands.
//
// This includes the "current" command buffer that is being written into, as well as any command
// buffers that have been submitted but have not yet finished rendering. Note that Filament can
// issue multiple commit calls in a single frame, and that we use a triple buffered swap chain on
// some platforms.
//
// Heuristic: Triple Buffering (3) multiplied by maximum number of renderpasses (15).
constexpr static const int FVK_MAX_COMMAND_BUFFERS = 3 * 15;

// Number of frames before the fences, semaphores and command buffer memory that a burst of command
// buffers left idle are released.
//
// The number of command buffers in flight depends on how fast the GPU is, so it varies from frame to
// frame even when the workload does not. This must be long enough to not release, and then create
// again, objects that are only idle between two peaks.
constexpr static const uint32_t FVK_MAX_SYNC_OBJECT_AGE = 30;

// Number of command buffer submissions that should occur before an unused pipeline is removed
// from the cache.
//
// If this number is low, VkPipeline construction will occur frequently, which can
// be extremely slow. If this number is high, the memory footprint will be large.
constexpr static const int FVK_MAX_PIPELINE_AGE = FVK_MAX_COMMAND_BUFFERS;

// VulkanPipelineCache does not track which command buffers contain references to which pipelines,
// instead it simply waits for at least FVK_MAX_COMMAND_BUFFERS submissions to occur before
// destroying any unused pipeline object.
static_assert(FVK_MAX_PIPELINE_AGE >= FVK_MAX_COMMAND_BUFFERS);

#ifndef FVK_MAX_PIPELINE_COUNT
static constexpr size_t FVK_MAX_PIPELINE_COUNT = 64;
#endif // FVK_MAX_PIPELINE_COUNT

// Maximum accumulated pipeline binary size (in bytes) before size-based threshold eviction
// evicts expired pipelines (default: 16 MB).
#ifndef FVK_MAX_PIPELINE_CACHE_SIZE
static constexpr size_t FVK_MAX_PIPELINE_CACHE_SIZE = 16u * 1024u * 1024u;
#endif // FVK_MAX_PIPELINE_CACHE_SIZE

#endif
