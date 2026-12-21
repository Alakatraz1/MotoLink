cmake_minimum_required(VERSION 3.16)
project(motolink_native_tests LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Reuse Opus sources fetched by Gradle when available, otherwise fetch directly
set(OPUS_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../app/.cxx" )
file(GLOB_RECURSE OPUS_CMAKELISTS "${OPUS_SRC_DIR}/*/opus-src/CMakeLists.txt")

set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_FIXED_POINT OFF CACHE BOOL "" FORCE)

if(OPUS_CMAKELISTS)
    list(GET OPUS_CMAKELISTS 0 FIRST_OPUS_CMAKE)
    get_filename_component(EXISTING_OPUS_DIR "${FIRST_OPUS_CMAKE}" DIRECTORY)
    message(STATUS "Reusing cached Opus source: ${EXISTING_OPUS_DIR}")
    add_subdirectory("${EXISTING_OPUS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/opus-build" EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    FetchContent_Declare(
        opus
        GIT_REPOSITORY https://github.com/xiph/opus.git
        GIT_TAG v1.5.2
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(opus)
endif()

set(CPP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../app/src/main/cpp")

add_library(monocypher STATIC
    ${CPP_DIR}/third_party/monocypher.c
)
target_include_directories(monocypher PUBLIC ${CPP_DIR}/third_party)
target_compile_options(monocypher PRIVATE -O2)

find_package(Threads REQUIRED)

add_executable(motolink_unit_tests
    native_unit_test.cpp
    ${CPP_DIR}/CryptoSession.cpp
    ${CPP_DIR}/GroupCrypto.cpp
    ${CPP_DIR}/MultiSpeakerMixer.cpp
    ${CPP_DIR}/MusicMixer.cpp
    ${CPP_DIR}/MeshRouter.cpp
    ${CPP_DIR}/UdpTransport.cpp
    ${CPP_DIR}/VadProcessor.cpp
    ${CPP_DIR}/OpusWrapper.cpp
    ${CPP_DIR}/JitterBuffer.cpp
)

target_include_directories(motolink_unit_tests PRIVATE ${CPP_DIR})
target_link_libraries(motolink_unit_tests PRIVATE opus monocypher Threads::Threads m)
