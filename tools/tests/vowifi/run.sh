#!/bin/sh
# 在主机上编译并运行 VoWiFi 远程 SIM 执行器单测（白名单、HMAC 握手、编解码、执行器、会话、通话通道）。
# 需要 c++17 编译器，以及 pkg-config 能找到 mbedcrypto 与 libcjson（macOS：brew install mbedtls cjson）。
# 加 --interop 时再跑一遍与 Go 版 simrelay 的真实对接（需要 go 与 vohive 源码，见 interop.sh）。
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/metalio_vowifi
mkdir -p "$OUT"
EXTRA=""
# 部分 macOS 命令行工具缺 libc++ 头文件目录，改用 SDK 里的那份
if [ "$(uname)" = "Darwin" ] && ! echo '#include <string>' | ${CXX:-c++} -std=c++17 -x c++ -fsyntax-only - 2>/dev/null; then
    EXTRA="-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"
fi
DEPS="$(pkg-config --cflags --libs mbedcrypto libcjson)"
SRCS="$ROOT/main/business/vowifi/vowifi_core.cc $ROOT/main/business/vowifi/vowifi_session.cc \
      $ROOT/main/business/vowifi/vowifi_call_proto.cc \
      $ROOT/main/business/uicc/uicc_apdu.cc $ROOT/components/muse_link/src/core/ml_ws.cpp"
FLAGS="-std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I$ROOT/main \
       -I$ROOT/components/muse_link/include"
# shellcheck disable=SC2086
${CXX:-c++} $FLAGS $EXTRA "$ROOT/tools/tests/vowifi/test_vowifi.cc" $SRCS $DEPS -o "$OUT/test_vowifi"
# 通话通道纯逻辑：G.711、媒体帧、控制消息、抖动缓冲、重采样、回声抑制
# shellcheck disable=SC2086
${CXX:-c++} $FLAGS $EXTRA "$ROOT/tools/tests/vowifi/test_call.cc" $SRCS $DEPS -o "$OUT/test_call"
"$OUT/test_call"
"$OUT/test_vowifi"
# 主机版执行器（明文 ws://，只用于本机对接 simrelay）
# shellcheck disable=SC2086
${CXX:-c++} $FLAGS $EXTRA "$ROOT/tools/tests/vowifi/hostdev.cc" $SRCS $DEPS -o "$OUT/hostdev"
if [ "$1" = "--interop" ]; then
    sh "$ROOT/tools/tests/vowifi/interop.sh" "$OUT/hostdev"
fi
