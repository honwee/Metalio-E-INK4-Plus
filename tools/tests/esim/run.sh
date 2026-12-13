#!/bin/sh
# 在主机上编译并运行 eSIM（ES10 编解码、APDU 通道、探测流程）单测（需要 c++17 编译器）。
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/metalio_esim_test
SRC="$ROOT/main/business/esim"
EXTRA=""
# 部分 macOS 命令行工具缺 libc++ 头文件目录，改用 SDK 里的那份
if [ "$(uname)" = "Darwin" ] && ! echo '#include <string>' | ${CXX:-c++} -std=c++17 -x c++ -fsyntax-only - 2>/dev/null; then
    EXTRA="-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"
fi
${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I"$ROOT/main" $EXTRA \
    "$ROOT/tools/tests/esim/test_esim.cc" "$SRC/esim_codec.cc" "$SRC/esim_apdu.cc" "$SRC/esim_euicc.cc" "$ROOT/main/business/uicc/uicc_apdu.cc" -o "$OUT"
"$OUT"
