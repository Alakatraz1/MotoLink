cmake_minimum_required(VERSION 3.22.1)
project(motolink_native LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Fetch libopus (built statically with zero bloat)
include(FetchContent)
set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(OPUS_ENABLE_FLOAT_API ON CACHE BOOL "" FORCE)
set(OPUS_FIXED_POINT OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    opus
    GIT_REPOSITORY https://github.com/xiph/opus.git
    GIT_TAG v1.5.2
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(opus)

# Keep Opus optimized even in debug builds
target_compile_options(opus PRIVATE -O2)

# Vendored Monocypher 4.0.2 (X25519 + XChaCha20-Poly1305, compiled WITHOUT -ffast-math)
add_library(monocypher STATIC
    third_party/monocypher.c
)
target_include_directories(monocypher PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_compile_options(monocypher PRIVATE -O2)

# Oboe via Android Prefab
find_package(oboe REQUIRED CONFIG)

add_library(motolink_native SHARED
    jni_bridge.cpp
    CryptoSession.cpp
    GroupCrypto.cpp
    MultiSpeakerMixer.cpp
    MusicMixer.cpp
    MeshRouter.cpp
    MeshTransport.cpp
    VadProcessor.cpp
    OpusWrapper.cpp
    JitterBuffer.cpp
    UdpTransport.cpp
    AudioEngine.cpp
)

target_include_directories(motolink_native PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_options(motolink_native PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -ffast-math
)

target_link_libraries(motolink_native
    oboe::oboe
    opus
    monocypher
    log
    android
)
