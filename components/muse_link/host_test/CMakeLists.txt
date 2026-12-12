# muse_link 的主机自测（不经 ESP-IDF）：编译 src/core 与 noise_core 的主机路径
#（MbedtlsCryptoBackend），连 tools/muse/fake_vm.py。见 run.sh。
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(muse_link_host_test CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

# 有些 Mac 的 Command Line Tools 里残留着一个不完整的 usr/include/c++/v1，
# 它排在 SDK 自带的 libc++ 头之前，导致 <cstddef> 都找不到。检测到就改用 SDK 里的那份。
if(APPLE)
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("#include <cstddef>\nint main() { return 0; }" ML_HAVE_LIBCXX_HEADERS)
    if(NOT ML_HAVE_LIBCXX_HEADERS)
        execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE ML_SDK OUTPUT_STRIP_TRAILING_WHITESPACE)
        message(STATUS "using libc++ headers from ${ML_SDK}")
        add_compile_options(-nostdinc++ -isystem ${ML_SDK}/usr/include/c++/v1)
    endif()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(CJSON REQUIRED IMPORTED_TARGET libcjson)
pkg_check_modules(MBEDCRYPTO REQUIRED IMPORTED_TARGET mbedcrypto)

# 同样的测试再用 AddressSanitizer/UBSan 跑一遍：cmake -DML_SANITIZE=ON
option(ML_SANITIZE "Build with ASan and UBSan" OFF)
if(ML_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(ML ${CMAKE_CURRENT_LIST_DIR}/..)
set(NOISE ${ML}/../noise_core)

# noise_core 原样编译（不改它的源码）；主机上用 mbedTLS 后端，不开 secure_random。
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
)
target_include_directories(muse_link_core PUBLIC ${ML}/include ${ML}/src/core)
target_compile_definitions(muse_link_core PUBLIC ML_DEV_INSECURE=1)
target_compile_options(muse_link_core PRIVATE -Wall -Wextra -Werror)
target_link_libraries(muse_link_core PUBLIC noise_core_host PkgConfig::CJSON)

add_executable(unit_test unit_test.cpp)
target_link_libraries(unit_test PRIVATE muse_link_core)

add_executable(e2e_test e2e_test.cpp ml_platform_host.cpp)
target_link_libraries(e2e_test PRIVATE muse_link_core)

