add_library(nativekit_filesystem ${NK_LIBRARY_TYPE})
add_library(NativeKit::filesystem ALIAS nativekit_filesystem)
target_compile_features(nativekit_filesystem PRIVATE cxx_std_17)
target_compile_definitions(nativekit_filesystem PRIVATE NKFS_BUILDING_LIBRARY)
target_include_directories(nativekit_filesystem
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${NK_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

if(WIN32)
    target_sources(nativekit_filesystem PRIVATE src/windows.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    target_sources(nativekit_filesystem PRIVATE src/posix.cpp)
else()
    target_sources(nativekit_filesystem PRIVATE src/unsupported.cpp)
endif()

if(NOT NK_BUILD_SHARED OR EMSCRIPTEN)
    target_compile_definitions(nativekit_filesystem PUBLIC NKFS_STATIC)
endif()

nk_configure_library(nativekit_filesystem EXPORT_NAME filesystem)

install(TARGETS nativekit_filesystem EXPORT NativeKitFilesystemTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
nk_install_component(Filesystem)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(NK_BUILD_TESTS)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        add_executable(nativekit_filesystem_tests tests/filesystem.cpp)
    else()
        add_executable(nativekit_filesystem_tests tests/unsupported.cpp)
    endif()
    target_compile_features(nativekit_filesystem_tests PRIVATE cxx_std_17)
    target_link_libraries(nativekit_filesystem_tests PRIVATE NativeKit::filesystem)
    add_test(NAME filesystem COMMAND nativekit_filesystem_tests)
    set_tests_properties(filesystem PROPERTIES TIMEOUT 30 LABELS "filesystem")
endif()
nk_keep_assertions()
nk_sanitize_programs()
