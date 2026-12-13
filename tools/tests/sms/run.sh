#!/bin/sh
# 在主机上编译并运行短信模块单测（需要 c++17 编译器）。
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/metalio_sms_test
SRC="$ROOT/main/business/telephony"
EXTRA=""
# 部分 macOS 命令行工具缺 libc++ 头文件目录，改用 SDK 里的那份
if [ "$(uname)" = "Darwin" ] && ! echo '#include <string>' | ${CXX:-c++} -std=c++17 -x c++ -fsyntax-only - 2>/dev/null; then
    EXTRA="-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"
fi
${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I"$ROOT/main" $EXTRA \
    "$ROOT/tools/tests/sms/test_sms.cc" "$SRC/sms_pdu.cc" "$SRC/sms_model.cc" "$SRC/sms_at_policy.cc" -o "$OUT"
"$OUT"
