cmake_minimum_required(VERSION 3.19)
project(filament-tests)

if(IOS OR WASM)
    return()
endif()

# ==================================================================================================
# Filament test resources
# ==================================================================================================

set(GENERATION_ROOT ${CMAKE_CURRENT_BINARY_DIR})
set(RESOURCE_DIR  "${GENERATION_ROOT}/resources")
file(MAKE_DIRECTORY ${RESOURCE_DIR})

set(MATERIAL_DIR  "${GENERATION_ROOT}/material")
file(MAKE_DIRECTORY ${MATERIAL_DIR})

set(SANDBOX_TRANSFORM_NAME_MAT ${CMAKE_CURRENT_SOURCE_DIR}/sandboxTransformName.mat)
set(TEST_MATERIAL_TRANSFORM_NAME_FILAMAT ${MATERIAL_DIR}/test_material_transformname.filamat)

add_custom_command(
        OUTPUT ${TEST_MATERIAL_TRANSFORM_NAME_FILAMAT}
        COMMAND matc ${MATC_BASE_FLAGS} -o ${TEST_MATERIAL_TRANSFORM_NAME_FILAMAT} ${SANDBOX_TRANSFORM_NAME_MAT}
        MAIN_DEPENDENCY ${SANDBOX_TRANSFORM_NAME_MAT}
        DEPENDS matc
        COMMENT "Compiling material ${SANDBOX_TRANSFORM_NAME_MAT}"
)

get_resgen_vars(${RESOURCE_DIR} filament_test_resources)

set(RESOURCE_BINS
        ${CMAKE_CURRENT_SOURCE_DIR}/test_material.filamat
        ${TEST_MATERIAL_TRANSFORM_NAME_FILAMAT}
)

add_custom_command(
        OUTPUT ${RESGEN_OUTPUTS}
        COMMAND resgen ${RESGEN_FLAGS} ${RESOURCE_BINS}
        DEPENDS resgen ${RESOURCE_BINS}
        COMMENT "Aggregating resources"
)

if (DEFINED RESGEN_SOURCE_FLAGS)
    set_source_files_properties(${RESGEN_SOURCE} PROPERTIES COMPILE_FLAGS ${RESGEN_SOURCE_FLAGS})
endif()

# CMake fails to invoke ar on Windows unless there is at least one C/C++ file in the library.
set(DUMMY_SRC "${RESOURCE_DIR}/dummy.c")
add_custom_command(OUTPUT ${DUMMY_SRC} COMMAND echo "//" > ${DUMMY_SRC})
list(APPEND RESGEN_SOURCE ${DUMMY_SRC})

# ==================================================================================================
# Unit tests
# ==================================================================================================

if (FILAMENT_BUILD_TESTING)
    # The following tests rely on private APIs that are stripped
    # away in Release builds
    if (TNT_DEV)
        add_executable(test_${TARGET}
                MockDriver.h
                filament_AtlasAllocator_test.cpp
                test_BufferAllocator.cpp
                test_BufferAllocatorStress.cpp
                test_BufferBounds.cpp
                test_BufferPoolAllocator.cpp
                test_BufferStuffingDetector.cpp
                test_CircularQueue.cpp
                test_compact.cpp
                test_DeformationAndViewMemory.cpp
                test_EngineAndPostProcessMemory.cpp
                test_EngineShutdown.cpp
                test_FenceManager.cpp
                test_FramePacer.cpp
                test_HwDescriptorSetLayoutFactory.cpp
                test_LocalProgramCache.cpp
                test_RenderPassAutoInstancing.cpp
                test_TextureCache.cpp
                test_UboManager.cpp
                test_VertexBuffer.cpp
                filament_test_exposure.cpp
                filament_rendering_test.cpp
                filament_shadow_test.cpp
                filament_bimap_test.cpp
                filament_framegraph_test.cpp
                filament_test.cpp
                filament_test_material.cpp
                ${RESGEN_SOURCE})

        if (FILAMENT_SUPPORTS_MOTION_VECTORS)
            target_sources(test_${TARGET} PRIVATE filament_motion_vectors_test.cpp)
        endif()

        target_link_libraries(test_${TARGET} PRIVATE filamat filament gtest)
        if (FILAMENT_SUPPORTS_UNIVERSAL_IR)
            target_link_libraries(test_${TARGET} PRIVATE filair)
        endif()
        if (FILAMENT_SUPPORTS_OPENGL AND NOT IOS AND NOT ANDROID AND NOT WASM AND NOT FILAMENT_USE_EXTERNAL_GLES3)
            target_link_libraries(test_${TARGET} PRIVATE bluegl)
        endif()
        target_compile_options(test_${TARGET} PRIVATE ${COMPILER_FLAGS})
        target_include_directories(test_${TARGET} PRIVATE
                ${RESOURCE_DIR}
                ${FILAMENT}/filament/backend/src
        )
        set_target_properties(test_${TARGET} PROPERTIES FOLDER Tests)

        add_executable(test_depth depth_test.cpp)
        target_link_libraries(test_depth PRIVATE utils)
    endif()

    add_executable(test_material_parser
            filament_test_material_parser.cpp
            ${RESGEN_SOURCE}
    )
    target_link_libraries(test_material_parser PRIVATE filamat filament gtest)
    if (FILAMENT_SUPPORTS_UNIVERSAL_IR)
        target_link_libraries(test_material_parser PRIVATE filair)
    endif()
    target_compile_options(test_material_parser PRIVATE ${COMPILER_FLAGS})
    target_include_directories(test_material_parser PRIVATE ${RESOURCE_DIR})
    set_target_properties(test_material_parser PROPERTIES FOLDER Tests)

    if (ANDROID)
        add_executable(test_compiler compiler_test.cpp)
        target_link_libraries(test_compiler PRIVATE gtest utils EGL GLESv3)

        add_executable(test_framerate test_framerate.cpp)
        target_link_libraries(test_framerate PRIVATE filament gtest utils mediandk android)
    endif()
endif()
