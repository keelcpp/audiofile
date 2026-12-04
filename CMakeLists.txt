cmake_minimum_required(VERSION 3.21)
project(keel_audiofile VERSION 1.0.0 LANGUAGES CXX)

option(KEEL_AUDIOFILE_NO_EXCEPTIONS_RTTI "Compile keel_audiofile without C++ exceptions and RTTI" OFF)
option(KEEL_AUDIOFILE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in keel_audiofile" ${PROJECT_IS_TOP_LEVEL})
option(KEEL_AUDIOFILE_BUILD_TESTS "Build keel_audiofile unit tests and header purity checks" ${PROJECT_IS_TOP_LEVEL})
option(KEEL_AUDIOFILE_UNITY_BUILD "Compile keel_audiofile with CMake UNITY_BUILD enabled" OFF)

if(NOT TARGET keel::keel)
    find_package(keel QUIET CONFIG)
endif()
if(NOT TARGET keel::keel)
    include(FetchContent)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../keel/CMakeLists.txt" AND NOT DEFINED FETCHCONTENT_SOURCE_DIR_KEEL)
        set(FETCHCONTENT_SOURCE_DIR_KEEL "${CMAKE_CURRENT_SOURCE_DIR}/../keel" CACHE PATH "Local keel checkout")
    endif()
    if(KEEL_AUDIOFILE_NO_EXCEPTIONS_RTTI)
        set(KEEL_NO_EXCEPTIONS_RTTI ON CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(
        keel
        GIT_REPOSITORY https://github.com/keelcpp/keel.git
        GIT_TAG        c9930aa5887865c84c64091fdee76207a967f14b
    )
    FetchContent_MakeAvailable(keel)
endif()

add_library(keel_audiofile STATIC
    src/audio.cpp
    src/wav.cpp
    src/w64.cpp
    src/caf.cpp
    src/raw_pcm.cpp
    src/flac.cpp
    src/flac_enc.cpp
    src/mp3.cpp
    src/aiff.cpp
    src/au.cpp
    src/midi.cpp
    src/stream_writer.cpp
)
add_library(keel::audiofile ALIAS keel_audiofile)

target_link_libraries(keel_audiofile PUBLIC keel::keel)
target_compile_features(keel_audiofile PUBLIC cxx_std_20)
set_target_properties(keel_audiofile PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON
)
if(KEEL_AUDIOFILE_UNITY_BUILD)
    set_target_properties(keel_audiofile PROPERTIES UNITY_BUILD ON)
endif()

target_include_directories(keel_audiofile PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

if(MSVC)
    if(KEEL_AUDIOFILE_NO_EXCEPTIONS_RTTI)
        string(REGEX REPLACE "/EH[a-z]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
        string(REGEX REPLACE "/GR" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
        target_compile_options(keel_audiofile PUBLIC /EHs-c- /GR-)
        target_compile_definitions(keel_audiofile PUBLIC _HAS_EXCEPTIONS=0)
    endif()
else()
    if(KEEL_AUDIOFILE_NO_EXCEPTIONS_RTTI)
        target_compile_options(keel_audiofile PUBLIC -fno-exceptions -fno-rtti)
    endif()
endif()

if(KEEL_AUDIOFILE_BUILD_TESTS)
    enable_testing()
endif()

keel_enforce_guidelines(keel_audiofile
    SCOPE ALL
    BAN_STL ON
    BAN_RAW_INTS ALL
    BAN_RAW_FLOATS ALL
    BAN_ARITHMETIC_STATIC_CAST ALL
    ALLOW_STDEXCEPT OFF
    HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include"
    SCAN_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src"
    STANDALONE_HEADERS ${KEEL_AUDIOFILE_BUILD_TESTS}
    TEST_NAME test_guidelines_headers
    WARNINGS ON
    WARNINGS_AS_ERRORS ${KEEL_AUDIOFILE_WARNINGS_AS_ERRORS}
)

include(CMakePackageConfigHelpers)
install(TARGETS keel_audiofile EXPORT keel_audiofileTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY include/keel DESTINATION include)
install(EXPORT keel_audiofileTargets
    FILE keel_audiofileTargets.cmake
    NAMESPACE keel::
    DESTINATION lib/cmake/keel_audiofile
)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/keel_audiofileConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiofileConfig.cmake"
    INSTALL_DESTINATION lib/cmake/keel_audiofile
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiofileConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMinorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiofileConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/keel_audiofileConfigVersion.cmake"
    DESTINATION lib/cmake/keel_audiofile
)

if(KEEL_AUDIOFILE_BUILD_TESTS)
    add_executable(test_audiofile tests/test_audiofile.cpp)
    target_link_libraries(test_audiofile PRIVATE keel::audiofile)
    keel_enforce_guidelines(test_audiofile
        SCOPE ALL
        BAN_STL ON
        BAN_RAW_INTS ALL
        BAN_RAW_FLOATS ALL
        BAN_ARITHMETIC_STATIC_CAST ALL
        ALLOW_STDEXCEPT OFF
        WARNINGS ON
        WARNINGS_AS_ERRORS ${KEEL_AUDIOFILE_WARNINGS_AS_ERRORS}
    )
    add_test(NAME test_audiofile COMMAND test_audiofile)

    get_target_property(KEEL_CORE_INC_DIRS keel::keel INTERFACE_INCLUDE_DIRECTORIES)
    set(KEEL_CORE_INC_CLEAN "")
    foreach(IDIR IN LISTS KEEL_CORE_INC_DIRS)
        string(REGEX REPLACE "\\$<BUILD_INTERFACE:([^>]+)>" "\\1" IDIR_STRIPPED "${IDIR}")
        if(NOT IDIR_STRIPPED MATCHES "\\$<INSTALL_INTERFACE:" AND EXISTS "${IDIR_STRIPPED}")
            list(APPEND KEEL_CORE_INC_CLEAN "${IDIR_STRIPPED}")
        endif()
    endforeach()
    string(REPLACE ";" "|" KEEL_DEP_INC_JOINED "${KEEL_CORE_INC_CLEAN}")
    string(REPLACE ";" "|" KEEL_STD_INC_JOINED "${CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES}")

    add_test(
        NAME test_header_purity
        COMMAND ${CMAKE_COMMAND}
            "-DKEEL_INCLUDE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include"
            "-DKEEL_DEP_INC_DIRS=${KEEL_DEP_INC_JOINED}"
            "-DCOMPILER_PATH=${CMAKE_CXX_COMPILER}"
            "-DCOMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
            "-DSTD_INC_DIRS=${KEEL_STD_INC_JOINED}"
            "-DCMAKE_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckHeaderPurity.cmake"
    )
endif()
