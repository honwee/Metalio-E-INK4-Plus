# muse_chat.cc 的主机端到端测试：真实的 muse_link（主机路径）+ 桩（stubs/）+ tools/muse/fake_vm.py。见 run.sh。
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(muse_chat_host_test C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

if(APPLE)
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("#include <cstddef>\nint main() { return 0; }" MC_HAVE_LIBCXX_HEADERS)
    if(NOT MC_HAVE_LIBCXX_HEADERS)
        execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE MC_SDK OUTPUT_STRIP_TRAILING_WHITESPACE)
        add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-nostdinc++> $<$<COMPILE_LANGUAGE:CXX>:-isystem${MC_SDK}/usr/include/c++/v1>)
    endif()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(CJSON REQUIRED IMPORTED_TARGET libcjson)
pkg_check_modules(MBEDCRYPTO REQUIRED IMPORTED_TARGET mbedcrypto)

option(MC_SANITIZE "Build with ASan and UBSan" OFF)
if(MC_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(REPO ${CMAKE_CURRENT_LIST_DIR}/../../../..)
set(ML ${REPO}/components/muse_link)
set(NOISE ${REPO}/components/noise_core)

add_library(noise_core_host STATIC
    ${NOISE}/src/ClientSession.cpp
    ${NOISE}/src/InitiatorHandshake.cpp
    ${NOISE}/src/MbedtlsCryptoBackend.cpp
    ${NOISE}/src/ServiceCodec.cpp
    ${NOISE}/src/Status.cpp
    ${NOISE}/src/Transport.cpp
    ${NOISE}/src/TransportFrameCodec.cpp
)
target_include_directories(noise_core_host PUBLIC ${NOISE}/include)
target_link_libraries(noise_core_host PUBLIC PkgConfig::MBEDCRYPTO)
target_compile_options(noise_core_host PRIVATE -fno-exceptions -fno-rtti)

add_library(muse_link_core STATIC
    ${ML}/src/core/ml_ws.cpp
    ${ML}/src/core/ml_proto.cpp
    ${ML}/src/core/ml_session.cpp
    ${ML}/src/core/ml_service.cpp
    ${ML}/host_test/ml_platform_host.cpp
)
target_include_directories(muse_link_core PUBLIC ${ML}/include ${ML}/src/core)
target_compile_definitions(muse_link_core PUBLIC ML_DEV_INSECURE=1)
target_link_libraries(muse_link_core PUBLIC noise_core_host PkgConfig::CJSON)

add_library(minimp3_host STATIC ${REPO}/components/minimp3/minimp3.c)
target_include_directories(minimp3_host PUBLIC ${REPO}/components/minimp3)
target_compile_definitions(minimp3_host PUBLIC MINIMP3_ONLY_MP3 MINIMP3_NO_SIMD MINIMP3_NO_STDIO)

add_executable(chat_test chat_test.cpp stubs.cpp ${REPO}/main/business/muse/muse_chat.cc)
# 桩目录排在 main 前面：muse_chat.cc 的依赖都换成桩，muse_chat.h 用真的
target_include_directories(chat_test PRIVATE ${CMAKE_CURRENT_LIST_DIR}/stubs ${REPO}/main)
target_compile_options(chat_test PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(chat_test PRIVATE muse_link_core minimp3_host PkgConfig::CJSON PkgConfig::MBEDCRYPTO)
