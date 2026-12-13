#!/bin/sh
# 在主机上编译并运行个人热点 TCP MSS 钳制单测（需要 c++17 编译器）。
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/metalio_hotspot_test
EXTRA=""
# 部分 macOS 命令行工具缺 libc++ 头文件目录，改用 SDK 里的那份
if [ "$(uname)" = "Darwin" ] && ! echo '#include <string>' | ${CXX:-c++} -std=c++17 -x c++ -fsyntax-only - 2>/dev/null; then
    EXTRA="-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"
fi
${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I"$ROOT/main" $EXTRA \
    "$ROOT/tools/tests/hotspot/test_mss.cc" "$ROOT/main/business/network/hotspot_mss.cc" -o "$OUT"
"$OUT"
