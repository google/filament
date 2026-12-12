cmake_minimum_required(VERSION 3.19)
project(filair)

set(TARGET         filair)
set(PUBLIC_HDR_DIR include)

# ==================================================================================================
# Options
# ==================================================================================================
if (IS_HOST_PLATFORM OR FILAMENT_ENABLE_MATDBG)
    set(FILAIR_BUILD_ALL_EMITTERS_DEFAULT ON)
else()
    set(FILAIR_BUILD_ALL_EMITTERS_DEFAULT OFF)
endif()
option(FILAIR_BUILD_ALL_EMITTERS
        "Build all filair shader emitters regardless of active backends"
        ${FILAIR_BUILD_ALL_EMITTERS_DEFAULT})

if (NOT IS_HOST_PLATFORM AND NOT FILAMENT_BUILD_FILAMAT)
    set(FILAIR_RUNTIME_ONLY_DEFAULT ON)
else()
    set(FILAIR_RUNTIME_ONLY_DEFAULT OFF)
endif()
option(FILAIR_RUNTIME_ONLY
        "Strip encoder-only tables and helpers from filair"
        ${FILAIR_RUNTIME_ONLY_DEFAULT})

if (FILAIR_RUNTIME_ONLY AND FILAMENT_BUILD_FILAMAT)
    message(FATAL_ERROR
            "FILAIR_RUNTIME_ONLY=ON is incompatible with FILAMENT_BUILD_FILAMAT=ON: "
            "filamat's universal shader IR encoder requires filair's offline helper symbols.")
endif()

# Computed (non-cached) backend emitter switches so toggling FILAMENT_SUPPORTS_* re-evaluates cleanly
if (FILAMENT_SUPPORTS_OPENGL OR FILAIR_BUILD_ALL_EMITTERS)
    set(FILAIR_ENABLE_GLSL ON)
else()
    set(FILAIR_ENABLE_GLSL OFF)
endif()

if (FILAMENT_SUPPORTS_VULKAN OR FILAIR_BUILD_ALL_EMITTERS)
    set(FILAIR_ENABLE_SPIRV ON)
else()
    set(FILAIR_ENABLE_SPIRV OFF)
endif()

if (FILAMENT_SUPPORTS_METAL OR FILAIR_BUILD_ALL_EMITTERS)
    set(FILAIR_ENABLE_MSL ON)
else()
    set(FILAIR_ENABLE_MSL OFF)
endif()

# ==================================================================================================
# Sources and headers
# ==================================================================================================
set(PUBLIC_HDRS
        include/filair/EncoderHelpers.h
        include/filair/Format.h
        include/filair/Reader.h
        include/filair/Rehydrate.h
)

set(PRIVATE_HDRS
        src/UirEmitCommon.h
)

set(SRCS
        src/UirReader.cpp
        src/UirEmitCommon.cpp
)

if (FILAIR_ENABLE_GLSL)
    list(APPEND SRCS src/UirToGlsl.cpp)
endif()

if (FILAIR_ENABLE_SPIRV)
    list(APPEND SRCS src/UirToSpirv.cpp)
endif()

if (FILAIR_ENABLE_MSL)
    list(APPEND SRCS src/UirToMsl.cpp)
endif()

# Future M5:
# if (FILAMENT_SUPPORTS_WEBGPU OR FILAIR_BUILD_ALL_EMITTERS)
#     list(APPEND SRCS src/UirToWgsl.cpp)
# endif()

# ==================================================================================================
# Include and target definitions
# ==================================================================================================
add_library(${TARGET} STATIC ${PUBLIC_HDRS} ${PRIVATE_HDRS} ${SRCS})
target_include_directories(${TARGET} PUBLIC ${PUBLIC_HDR_DIR})
set_target_properties(${TARGET} PROPERTIES FOLDER Libs)

target_link_libraries(${TARGET} PRIVATE SPIRV-Headers)

# ==================================================================================================
# Compiler flags and definitions
# ==================================================================================================
if (MSVC)
    target_compile_options(${TARGET} PRIVATE /W4)
else()
    target_compile_options(${TARGET} PRIVATE -Wall -Wextra -Werror -fno-exceptions -fno-rtti)
    if (NOT IS_HOST_PLATFORM AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${TARGET} PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Oz>)
    endif()
endif()

if (FILAIR_ENABLE_GLSL)
    target_compile_definitions(${TARGET} PUBLIC FILAIR_ENABLE_GLSL=1)
endif()

if (FILAIR_ENABLE_SPIRV)
    target_compile_definitions(${TARGET} PUBLIC FILAIR_ENABLE_SPIRV=1)
endif()

if (FILAIR_ENABLE_MSL)
    target_compile_definitions(${TARGET} PUBLIC FILAIR_ENABLE_MSL=1)
endif()

target_compile_definitions(${TARGET} PUBLIC
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>,$<BOOL:${FILAIR_MIN_SIZE}>>:FILAIR_MIN_SIZE>
)

if (FILAIR_RUNTIME_ONLY)
    target_compile_definitions(${TARGET} PRIVATE FILAIR_RUNTIME_ONLY)
endif()

# ==================================================================================================
# Installation
# ==================================================================================================
# filair headers are private to Filament and must not be installed to the public SDK include/.
install(TARGETS ${TARGET} ARCHIVE DESTINATION lib/${DIST_DIR})

# ==================================================================================================
# Tests
# ==================================================================================================
if (FILAMENT_BUILD_TESTING AND IS_HOST_PLATFORM)
    add_executable(test_filair tests/test_filair.cpp)
    target_include_directories(test_filair PRIVATE src)
    target_link_libraries(test_filair PRIVATE
            ${TARGET}
            SPIRV-Headers
            gtest
            $<$<TARGET_EXISTS:filabridge>:filabridge>
    )
    target_compile_definitions(test_filair PRIVATE
            $<$<TARGET_EXISTS:filabridge>:FILAIR_HAS_FILABRIDGE=1>
    )
    if (FILAIR_RUNTIME_ONLY)
        target_compile_definitions(test_filair PRIVATE FILAIR_RUNTIME_ONLY)
    endif()
    if (FILAIR_ENABLE_SPIRV)
        # third_party/spirv-tools is added later in root CMakeLists.txt, so attach via DEFER
        # with SYSTEM PRIVATE include path to keep third-party headers clean under -Werror.
        function(_filair_attach_spirv_tools)
            if (TARGET SPIRV-Tools)
                if (DEFINED spirv-tools_SOURCE_DIR)
                    target_include_directories(test_filair SYSTEM PRIVATE
                            ${spirv-tools_SOURCE_DIR}/include)
                endif()
                target_link_libraries(test_filair PRIVATE SPIRV-Tools)
                target_compile_definitions(test_filair PRIVATE FILAIR_HAS_SPIRV_TOOLS=1)
            endif()
        endfunction()
        cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _filair_attach_spirv_tools)
    endif()
    if (FILAIR_ENABLE_GLSL)
        # third_party/glslang/tnt is added later in root CMakeLists.txt, so attach via DEFER
        # with SYSTEM PRIVATE include paths to keep third-party headers clean under -Werror.
        function(_filair_attach_glslang)
            if (TARGET glslang)
                get_target_property(_glslang_inc glslang INTERFACE_INCLUDE_DIRECTORIES)
                if (_glslang_inc)
                    target_include_directories(test_filair SYSTEM PRIVATE ${_glslang_inc})
                endif()
                target_link_libraries(test_filair PRIVATE glslang)
                target_compile_definitions(test_filair PRIVATE FILAIR_HAS_GLSLANG=1)
            endif()
        endfunction()
        cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _filair_attach_glslang)
    endif()
    if (MSVC)
        target_compile_options(test_filair PRIVATE /W4)
    else()
        target_compile_options(test_filair PRIVATE -Wall -Wextra -Werror)
    endif()
    set_target_properties(test_filair PROPERTIES FOLDER Tests)

    add_executable(test_filair_fuzz tests/test_filair_fuzz.cpp)
    target_include_directories(test_filair_fuzz PRIVATE src)
    target_link_libraries(test_filair_fuzz PRIVATE ${TARGET} SPIRV-Headers gtest)
    if (MSVC)
        target_compile_options(test_filair_fuzz PRIVATE /W4)
    else()
        target_compile_options(test_filair_fuzz PRIVATE -Wall -Wextra -Werror)
    endif()
    set_target_properties(test_filair_fuzz PROPERTIES FOLDER Tests)
endif()
