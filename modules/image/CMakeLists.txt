add_library(nativekit_image_stb OBJECT src/stb_impl.c)
target_include_directories(nativekit_image_stb PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/vendor/stb")
set_target_properties(nativekit_image_stb PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden)
nk_web_options(nativekit_image_stb)
nk_enable_sanitizers(nativekit_image_stb)

add_library(nativekit_image ${NK_LIBRARY_TYPE}
    src/image.cpp
    $<TARGET_OBJECTS:nativekit_image_stb>)
add_library(NativeKit::image ALIAS nativekit_image)
target_compile_features(nativekit_image PRIVATE cxx_std_17)
target_compile_definitions(nativekit_image PRIVATE NKI_BUILDING_LIBRARY)
target_include_directories(nativekit_image
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${NK_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/stb")

if(NOT NK_BUILD_SHARED OR EMSCRIPTEN)
    target_compile_definitions(nativekit_image PUBLIC NKI_STATIC)
endif()

nk_configure_library(nativekit_image EXPORT_NAME image)

install(TARGETS nativekit_image EXPORT NativeKitImageTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
nk_install_component(Image)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(NK_BUILD_TESTS)
    add_executable(nativekit_image_tests tests/image.cpp)
    target_compile_features(nativekit_image_tests PRIVATE cxx_std_17)
    target_link_libraries(nativekit_image_tests PRIVATE NativeKit::image)
    add_test(NAME image COMMAND nativekit_image_tests)
    set_tests_properties(image PROPERTIES TIMEOUT 30 LABELS "image")
endif()
nk_keep_assertions()
nk_sanitize_programs()
