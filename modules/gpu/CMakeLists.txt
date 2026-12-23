add_library(nativekit_gpu ${NK_LIBRARY_TYPE} src/adapter.cpp)
add_library(NativeKit::gpu ALIAS nativekit_gpu)
target_compile_features(nativekit_gpu PRIVATE cxx_std_20)
set(NKGPU_BUFFER_CAPACITY 32768 CACHE STRING "Process-wide NativeKit GPU buffer slot budget")
if(NOT NKGPU_BUFFER_CAPACITY MATCHES "^[1-9][0-9]*$" OR NKGPU_BUFFER_CAPACITY GREATER 65535)
    message(FATAL_ERROR "NKGPU_BUFFER_CAPACITY must be an integer between 1 and 65535")
endif()
target_compile_definitions(nativekit_gpu PRIVATE NKGPU_BUILDING_LIBRARY
    NKGPU_BUFFER_CAPACITY=${NKGPU_BUFFER_CAPACITY})
if(NK_ENABLE_NO_EXCEPTIONS)
    target_compile_definitions(nativekit_gpu PRIVATE NK_ENABLE_NO_EXCEPTIONS=1)
    if(MSVC)
        target_compile_options(nativekit_gpu PRIVATE /EHs-c-)
    else()
        target_compile_options(nativekit_gpu PRIVATE -fno-exceptions)
    endif()
endif()
target_include_directories(nativekit_gpu
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE "${PROJECT_SOURCE_DIR}/src" "${NK_VENDOR_DIR}/sokol"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/sokol"
        ${NK_SOKOL_GRAPHICS_INCLUDE_DIRS})
target_compile_definitions(nativekit_gpu PRIVATE ${NK_SOKOL_COMPILE_DEFINITION})
if(EMSCRIPTEN)
    target_compile_options(nativekit_gpu PRIVATE
        $<$<CONFIG:Release>:-Oz>
        -ffunction-sections
        -fdata-sections
        $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>)
endif()
target_link_libraries(nativekit_gpu PUBLIC NativeKit::nativekit)
if(NK_BUILD_GPU_BACKEND_MATRIX)
    function(nk_add_gpu_sokol_backend_objects target backend symbol_prefix graphics_include_dirs)
        add_library(${target} OBJECT src/sokol/runtime.c src/sokol/api.c)
        target_include_directories(${target} PRIVATE
            "${PROJECT_SOURCE_DIR}/include" "${NK_VENDOR_DIR}/sokol"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/sokol" ${graphics_include_dirs})
        target_compile_definitions(${target} PRIVATE ${backend}
            SOKOL_GFX_SYMBOL_PREFIX=${symbol_prefix}
            NK_SOKOL_API_PREFIX=${symbol_prefix}
            NK_SOKOL_RUNTIME_PREFIX=${symbol_prefix}runtime_)
    set_target_properties(${target} PROPERTIES
            POSITION_INDEPENDENT_CODE ON
            C_VISIBILITY_PRESET hidden)
        # OpenGL contexts share textures and programs, but not vertex-array
        # state. Keep an independent Sokol state cache for each surface
        # context while retaining the existing backend API contract.
        set(secondary_prefix "${symbol_prefix}secondary_")
        add_library(${target}_secondary OBJECT src/sokol/runtime.c src/sokol/api.c)
        target_include_directories(${target}_secondary PRIVATE
            "${PROJECT_SOURCE_DIR}/include" "${NK_VENDOR_DIR}/sokol"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/sokol" ${graphics_include_dirs})
        target_compile_definitions(${target}_secondary PRIVATE ${backend}
            SOKOL_GFX_SYMBOL_PREFIX=${secondary_prefix}
            NK_SOKOL_API_PREFIX=${secondary_prefix}
            NK_SOKOL_RUNTIME_PREFIX=${secondary_prefix}runtime_)
        set_target_properties(${target}_secondary PROPERTIES
            POSITION_INDEPENDENT_CODE ON
            C_VISIBILITY_PRESET hidden)
    endfunction()

    nk_add_gpu_sokol_backend_objects(nativekit_gpu_sokol_glcore_objects
        NK_SOKOL_BACKEND_GLCORE=1 nk_sokol_glcore_ "")
    nk_add_gpu_sokol_backend_objects(nativekit_gpu_sokol_gles3_objects
        NK_SOKOL_BACKEND_GLES3=1 nk_sokol_gles3_ "${NK_SOKOL_MATRIX_GLES3_INCLUDE_DIR}")
    target_sources(nativekit_gpu PRIVATE
        $<TARGET_OBJECTS:nativekit_gpu_sokol_glcore_objects>
        $<TARGET_OBJECTS:nativekit_gpu_sokol_glcore_objects_secondary>
        $<TARGET_OBJECTS:nativekit_gpu_sokol_gles3_objects>
        $<TARGET_OBJECTS:nativekit_gpu_sokol_gles3_objects_secondary>)
    target_compile_definitions(nativekit_gpu PRIVATE NK_SOKOL_RUNTIME_MATRIX=1)
    target_compile_definitions(nativekit_gpu PRIVATE NK_SOKOL_MULTI_CONTEXT=1)
    target_link_libraries(nativekit_gpu PRIVATE OpenGL::GL
        "${NK_SOKOL_MATRIX_GLES3_LIBRARY}")
else()
    if(NK_SOKOL_BACKEND STREQUAL "metal")
        target_sources(nativekit_gpu PRIVATE src/sokol/runtime_metal.mm
            src/sokol/runtime_metal_transfer.mm src/sokol/api.c)
        set_target_properties(nativekit_gpu PROPERTIES
            OBJCXX_STANDARD 17
            OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(nativekit_gpu PRIVATE
            $<$<COMPILE_LANGUAGE:OBJCXX>:-fblocks>)
    else()
        target_sources(nativekit_gpu PRIVATE src/sokol/runtime.c src/sokol/api.c)
        if(NK_SOKOL_BACKEND STREQUAL "d3d11")
            target_sources(nativekit_gpu PRIVATE src/sokol/runtime_d3d11.cpp)
        endif()
        # OpenGL contexts share textures and programs, but not vertex-array
        # state. Keep an independent Sokol state cache for each surface
        # context while retaining the existing backend API contract.
        if((NK_SOKOL_BACKEND STREQUAL "glcore" OR NK_SOKOL_BACKEND STREQUAL "gles3") AND NOT EMSCRIPTEN)
            add_library(nativekit_gpu_sokol_secondary_objects OBJECT
                src/sokol/runtime.c src/sokol/api.c)
            target_include_directories(nativekit_gpu_sokol_secondary_objects PRIVATE
                "${PROJECT_SOURCE_DIR}/include" "${NK_VENDOR_DIR}/sokol"
                "${CMAKE_CURRENT_SOURCE_DIR}/src/sokol" ${NK_SOKOL_GRAPHICS_INCLUDE_DIRS})
            target_compile_definitions(nativekit_gpu_sokol_secondary_objects PRIVATE
                ${NK_SOKOL_COMPILE_DEFINITION}
                SOKOL_GFX_SYMBOL_PREFIX=nk_sokol_secondary_
                NK_SOKOL_API_PREFIX=nk_sokol_secondary_
                NK_SOKOL_RUNTIME_PREFIX=nk_sokol_secondary_runtime_)
            set_target_properties(nativekit_gpu_sokol_secondary_objects PROPERTIES
                POSITION_INDEPENDENT_CODE ON
                C_VISIBILITY_PRESET hidden)
            target_sources(nativekit_gpu PRIVATE
                $<TARGET_OBJECTS:nativekit_gpu_sokol_secondary_objects>)
            target_compile_definitions(nativekit_gpu PRIVATE NK_SOKOL_MULTI_CONTEXT=1)
        endif()
    endif()
    target_link_libraries(nativekit_gpu PRIVATE
        ${NK_SOKOL_GRAPHICS_LIBRARIES})
endif()
set_target_properties(nativekit_gpu PROPERTIES
    EXPORT_NAME gpu
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
    VERSION ${PROJECT_VERSION}
    SOVERSION 0)

if(NK_BUILD_TESTS)
    target_compile_definitions(nativekit_gpu PRIVATE NKGPU_TESTING=1)
    add_library(nativekit_gpu_benchmark SHARED bench/benchmark.c)
    target_include_directories(nativekit_gpu_benchmark PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/bench")

    if(WIN32 OR APPLE)
        add_executable(nativekit_gpu_transfer_smoke_test tests/transfer_smoke.cpp)
        target_compile_features(nativekit_gpu_transfer_smoke_test PRIVATE cxx_std_17)
        target_include_directories(nativekit_gpu_transfer_smoke_test PRIVATE
            "${PROJECT_SOURCE_DIR}/src")
        target_link_libraries(nativekit_gpu_transfer_smoke_test PRIVATE NativeKit::gpu
            NativeKit::nativekit)
        add_test(NAME nativekit_gpu_transfer_smoke
            COMMAND $<TARGET_FILE:nativekit_gpu_transfer_smoke_test>)
        set_tests_properties(nativekit_gpu_transfer_smoke PROPERTIES
            LABELS "graphics;gpu;transfer"
            TIMEOUT 30)

        add_executable(nativekit_gpu_compute_readback_smoke_test tests/compute_readback_smoke.cpp)
        target_compile_features(nativekit_gpu_compute_readback_smoke_test PRIVATE cxx_std_17)
        target_include_directories(nativekit_gpu_compute_readback_smoke_test PRIVATE
            "${PROJECT_SOURCE_DIR}/src")
        target_link_libraries(nativekit_gpu_compute_readback_smoke_test PRIVATE NativeKit::gpu
            NativeKit::nativekit)
        add_test(NAME nativekit_gpu_compute_readback_smoke
            COMMAND $<TARGET_FILE:nativekit_gpu_compute_readback_smoke_test>)
        set_tests_properties(nativekit_gpu_compute_readback_smoke PROPERTIES
            LABELS "graphics;gpu;readback"
            TIMEOUT 30)

        add_executable(nativekit_gpu_timestamp_smoke_test tests/timestamp_smoke.cpp)
        target_compile_features(nativekit_gpu_timestamp_smoke_test PRIVATE cxx_std_17)
        target_include_directories(nativekit_gpu_timestamp_smoke_test PRIVATE
            "${PROJECT_SOURCE_DIR}/src")
        target_link_libraries(nativekit_gpu_timestamp_smoke_test PRIVATE NativeKit::gpu
            NativeKit::nativekit)
        add_test(NAME nativekit_gpu_timestamp_smoke
            COMMAND $<TARGET_FILE:nativekit_gpu_timestamp_smoke_test>)
        set_tests_properties(nativekit_gpu_timestamp_smoke PROPERTIES
            LABELS "graphics;gpu;timestamp"
            TIMEOUT 30)

        add_executable(nativekit_gpu_cubemap_smoke_test tests/cubemap_smoke.cpp)
        target_compile_features(nativekit_gpu_cubemap_smoke_test PRIVATE cxx_std_17)
        target_include_directories(nativekit_gpu_cubemap_smoke_test PRIVATE
            "${PROJECT_SOURCE_DIR}/src")
        target_link_libraries(nativekit_gpu_cubemap_smoke_test PRIVATE NativeKit::gpu
            NativeKit::nativekit)
        add_test(NAME nativekit_gpu_cubemap_smoke
            COMMAND $<TARGET_FILE:nativekit_gpu_cubemap_smoke_test>)
        set_tests_properties(nativekit_gpu_cubemap_smoke PROPERTIES
            LABELS "graphics;gpu;cubemap"
            TIMEOUT 30)
    endif()

    if(WIN32)
        add_executable(nativekit_gpu_fill_window_test tests/fill_window.c)
        target_link_libraries(nativekit_gpu_fill_window_test PRIVATE NativeKit::gpu NativeKit::nativekit)
        add_test(NAME nativekit_gpu_fill_window COMMAND $<TARGET_FILE:nativekit_gpu_fill_window_test>)
        set_tests_properties(nativekit_gpu_fill_window PROPERTIES
            LABELS "graphics;gpu"
            TIMEOUT 30)
    endif()

    add_executable(nativekit_gpu_shader_table_test tests/shader_table.c)
    target_include_directories(nativekit_gpu_shader_table_test PRIVATE src "${NK_VENDOR_DIR}/sokol")
    target_link_libraries(nativekit_gpu_shader_table_test PRIVATE NativeKit::gpu NativeKit::nativekit)
    add_test(NAME nativekit_gpu_shader_table_bindings
        COMMAND nativekit_gpu_shader_table_test --bindings)
    set_tests_properties(nativekit_gpu_shader_table_bindings PROPERTIES LABELS "gpu")

    if(APPLE AND NOT IOS)
        add_executable(nativekit_gpu_frame_autorelease_test tests/frame_autorelease.cpp)
        target_compile_features(nativekit_gpu_frame_autorelease_test PRIVATE cxx_std_17)
        target_link_libraries(nativekit_gpu_frame_autorelease_test PRIVATE NativeKit::gpu
            NativeKit::nativekit)
        add_test(NAME nativekit_gpu_frame_autorelease
            COMMAND $<TARGET_FILE:nativekit_gpu_frame_autorelease_test>)
        set_tests_properties(nativekit_gpu_frame_autorelease PROPERTIES
            LABELS "graphics;gpu;memory"
            TIMEOUT 60)
    endif()

    if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT EMSCRIPTEN AND NK_BACKEND_GTK_AVAILABLE)
        find_program(NKGPU_XVFB_RUN xvfb-run)
        if(NKGPU_XVFB_RUN)
            add_executable(nativekit_gpu_transfer_smoke_test tests/transfer_smoke.cpp)
            target_compile_features(nativekit_gpu_transfer_smoke_test PRIVATE cxx_std_17)
            target_include_directories(nativekit_gpu_transfer_smoke_test PRIVATE
                "${PROJECT_SOURCE_DIR}/src")
            target_link_libraries(nativekit_gpu_transfer_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            if(NK_BUILD_GPU_BACKEND_MATRIX)
                target_compile_definitions(nativekit_gpu_transfer_smoke_test PRIVATE
                    NKGPU_TRANSFER_SMOKE_GLES3=1)
            endif()
            add_test(NAME nativekit_gpu_transfer_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_transfer_smoke_test>)
            set_tests_properties(nativekit_gpu_transfer_smoke PROPERTIES
                LABELS "graphics;gpu;transfer"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_compute_readback_smoke_test
                tests/compute_readback_smoke.cpp)
            target_compile_features(nativekit_gpu_compute_readback_smoke_test PRIVATE cxx_std_17)
            target_include_directories(nativekit_gpu_compute_readback_smoke_test PRIVATE
                "${PROJECT_SOURCE_DIR}/src")
            target_link_libraries(nativekit_gpu_compute_readback_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            if(NK_BUILD_GPU_BACKEND_MATRIX)
                target_compile_definitions(nativekit_gpu_compute_readback_smoke_test PRIVATE
                    NKGPU_COMPUTE_READBACK_SMOKE_GLES3=1)
            endif()
            add_test(NAME nativekit_gpu_compute_readback_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_compute_readback_smoke_test>)
            set_tests_properties(nativekit_gpu_compute_readback_smoke PROPERTIES
                LABELS "graphics;gpu;readback"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_timestamp_smoke_test tests/timestamp_smoke.cpp)
            target_compile_features(nativekit_gpu_timestamp_smoke_test PRIVATE cxx_std_17)
            target_include_directories(nativekit_gpu_timestamp_smoke_test PRIVATE
                "${PROJECT_SOURCE_DIR}/src")
            target_link_libraries(nativekit_gpu_timestamp_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_timestamp_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_timestamp_smoke_test>)
            set_tests_properties(nativekit_gpu_timestamp_smoke PROPERTIES
                LABELS "graphics;gpu;timestamp"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_cubemap_smoke_test tests/cubemap_smoke.cpp)
            target_compile_features(nativekit_gpu_cubemap_smoke_test PRIVATE cxx_std_17)
            target_include_directories(nativekit_gpu_cubemap_smoke_test PRIVATE
                "${PROJECT_SOURCE_DIR}/src")
            target_link_libraries(nativekit_gpu_cubemap_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_cubemap_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_cubemap_smoke_test>)
            set_tests_properties(nativekit_gpu_cubemap_smoke PROPERTIES
                LABELS "graphics;gpu;cubemap"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_multi_draw_indirect_smoke_test
                tests/multi_draw_indirect_smoke.cpp)
            target_compile_features(nativekit_gpu_multi_draw_indirect_smoke_test PRIVATE cxx_std_17)
            target_link_libraries(nativekit_gpu_multi_draw_indirect_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_multi_draw_indirect_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a
                    $<TARGET_FILE:nativekit_gpu_multi_draw_indirect_smoke_test>)
            set(_nkgpu_multi_draw_tests nativekit_gpu_multi_draw_indirect_smoke)
            if(NK_BUILD_GPU_BACKEND_MATRIX)
                add_test(NAME nativekit_gpu_multi_draw_indirect_smoke_gles3
                    COMMAND ${NKGPU_XVFB_RUN} -a
                        $<TARGET_FILE:nativekit_gpu_multi_draw_indirect_smoke_test> --gles3)
                list(APPEND _nkgpu_multi_draw_tests nativekit_gpu_multi_draw_indirect_smoke_gles3)
            endif()
            set_tests_properties(${_nkgpu_multi_draw_tests} PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_color_mask_smoke_test tests/color_mask_smoke.cpp)
            target_compile_features(nativekit_gpu_color_mask_smoke_test PRIVATE cxx_std_17)
            target_link_libraries(nativekit_gpu_color_mask_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_color_mask_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_color_mask_smoke_test>)
            set_tests_properties(nativekit_gpu_color_mask_smoke PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_attachment_cache_smoke_test tests/attachment_cache_smoke.cpp)
            target_compile_features(nativekit_gpu_attachment_cache_smoke_test PRIVATE cxx_std_17)
            target_link_libraries(nativekit_gpu_attachment_cache_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_attachment_cache_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_attachment_cache_smoke_test>)
            set_tests_properties(nativekit_gpu_attachment_cache_smoke PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_test(NAME nativekit_gpu_shader_table
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_shader_table_test>)
            set_tests_properties(nativekit_gpu_shader_table PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_contract_smoke_test tests/contract_smoke.cpp)
            target_compile_features(nativekit_gpu_contract_smoke_test PRIVATE cxx_std_17)
            target_compile_definitions(nativekit_gpu_contract_smoke_test PRIVATE NKGPU_TESTING=1)
            if(NK_BUILD_GPU_BACKEND_MATRIX)
                target_compile_definitions(nativekit_gpu_contract_smoke_test PRIVATE
                    NK_GPU_TEST_BACKEND_MATRIX=1)
            endif()
            target_include_directories(nativekit_gpu_contract_smoke_test PRIVATE src)
            target_link_libraries(nativekit_gpu_contract_smoke_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            add_test(NAME nativekit_gpu_contract_smoke
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_contract_smoke_test>)
            set_tests_properties(nativekit_gpu_contract_smoke PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")
            add_executable(nativekit_gpu_fill_window_test tests/fill_window.c)
            target_link_libraries(nativekit_gpu_fill_window_test PRIVATE NativeKit::gpu NativeKit::nativekit)
            add_test(NAME nativekit_gpu_fill_window
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_fill_window_test>)
            set_tests_properties(nativekit_gpu_fill_window PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")

            add_executable(nativekit_gpu_batch_submit_test tests/batch_submit.cpp)
            target_compile_features(nativekit_gpu_batch_submit_test PRIVATE cxx_std_17)
            target_compile_definitions(nativekit_gpu_batch_submit_test PRIVATE NKGPU_TESTING=1)
            target_include_directories(nativekit_gpu_batch_submit_test PRIVATE src
                "${PROJECT_SOURCE_DIR}/src")
            target_link_libraries(nativekit_gpu_batch_submit_test PRIVATE NativeKit::gpu
                NativeKit::nativekit)
            if(NOT EMSCRIPTEN AND NOT ANDROID)
                find_package(OpenGL QUIET)
                if(TARGET OpenGL::GL)
                    target_link_libraries(nativekit_gpu_batch_submit_test PRIVATE OpenGL::GL)
                endif()
            endif()
            add_test(NAME nativekit_gpu_batch_submit
                COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_batch_submit_test>)
            set_tests_properties(nativekit_gpu_batch_submit PROPERTIES
                LABELS "graphics;gpu"
                TIMEOUT 120
                ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1;NO_AT_BRIDGE=1")
        endif()
    endif()
endif()

if(NK_BUILD_GPU_BACKEND_MATRIX AND NK_BUILD_TESTS)
  if(NKGPU_XVFB_RUN)
    add_executable(nativekit_gpu_gles3_smoke_test tests/gles3_smoke.cpp)
    target_compile_features(nativekit_gpu_gles3_smoke_test PRIVATE cxx_std_17)
    target_include_directories(nativekit_gpu_gles3_smoke_test PRIVATE
        src "${NK_SOKOL_MATRIX_GLES3_INCLUDE_DIR}")
    target_link_libraries(nativekit_gpu_gles3_smoke_test PRIVATE NativeKit::gpu
        NativeKit::nativekit "${NK_SOKOL_MATRIX_GLES3_LIBRARY}")
    add_test(NAME nativekit_gpu_gles3_smoke
        COMMAND ${NKGPU_XVFB_RUN} -a $<TARGET_FILE:nativekit_gpu_gles3_smoke_test>)
    set_tests_properties(nativekit_gpu_gles3_smoke PROPERTIES
        LABELS "graphics;gpu;sokol" TIMEOUT 30
        ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
  endif()

    add_executable(nativekit_sokol_runtime_matrix_test tests/runtime_matrix.c)
    target_include_directories(nativekit_sokol_runtime_matrix_test PRIVATE
        "${PROJECT_SOURCE_DIR}/include" "${NK_VENDOR_DIR}/sokol"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/sokol")
    target_sources(nativekit_sokol_runtime_matrix_test PRIVATE
        $<TARGET_OBJECTS:nativekit_gpu_sokol_glcore_objects>
        $<TARGET_OBJECTS:nativekit_gpu_sokol_gles3_objects>)
    target_link_libraries(nativekit_sokol_runtime_matrix_test PRIVATE OpenGL::GL
        "${NK_SOKOL_MATRIX_GLES3_LIBRARY}")
    add_test(NAME nativekit_sokol_runtime_matrix
        COMMAND nativekit_sokol_runtime_matrix_test)
    set_tests_properties(nativekit_sokol_runtime_matrix PROPERTIES LABELS "graphics;sokol")
endif()

if(NK_BUILD_EXAMPLES)
    add_executable(nativekit_gpu_triangle examples/triangle.c)
    target_link_libraries(nativekit_gpu_triangle PRIVATE NativeKit::gpu)
    set_target_properties(nativekit_gpu_triangle PROPERTIES LINKER_LANGUAGE CXX)
    add_executable(nativekit_gpu_frame_pacing examples/frame_pacing.cpp)
    target_compile_features(nativekit_gpu_frame_pacing PRIVATE cxx_std_17)
    target_link_libraries(nativekit_gpu_frame_pacing PRIVATE NativeKit::gpu)
endif()

install(TARGETS nativekit_gpu EXPORT NativeKitGpuTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
nk_install_component(Gpu)
if(NOT NK_LIBRARY_TYPE STREQUAL "SHARED" AND
   (NK_SOKOL_BACKEND STREQUAL "glcore" OR NK_BUILD_GPU_BACKEND_MATRIX))
    # A static GPU module carries its OpenGL link dependency to the consumer.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/NativeKitGpuDependencies.cmake"
        "include(CMakeFindDependencyMacro)\nfind_dependency(OpenGL)\n")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/NativeKitGpuDependencies.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/NativeKit)
endif()
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

option(NK_BUILD_SHADER_TOOLS "Build the native GPU shader driver" ON)
if(NK_BUILD_SHADER_TOOLS AND NOT CMAKE_CROSSCOMPILING)
    add_subdirectory(tools)
endif()
