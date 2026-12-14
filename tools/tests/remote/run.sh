#!/bin/sh
# 在主机上编译并运行「Mac 遥控器」纯逻辑单测（按键预设、HID 报告、设备身份、触控板、副屏分片协议、计时、JSON）。
set -e
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/metalio_remote_test
SRC="$ROOT/main/business/remote"
CJSON="$ROOT/managed_components/espressif__cjson/cJSON"
EXTRA=""
# 部分 macOS 命令行工具缺 libc++ 头文件目录，改用 SDK 里的那份
if [ "$(uname)" = "Darwin" ] && ! echo '#include <string>' | ${CXX:-c++} -std=c++17 -x c++ -fsyntax-only - 2>/dev/null; then
    EXTRA="-nostdinc++ -isystem $(xcrun --show-sdk-path)/usr/include/c++/v1"
fi
if [ ! -f "$CJSON/cJSON.c" ]; then
    echo "缺少 $CJSON/cJSON.c：先编译一次固件让组件管理器拉取 espressif__cjson" >&2
    exit 1
fi
${CC:-cc} -w -O1 -g -fsanitize=address,undefined -c "$CJSON/cJSON.c" -o "$OUT.cjson.o"
${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -I"$ROOT/main" -I"$CJSON" $EXTRA \
    "$ROOT/tools/tests/remote/test_remote.cc" "$SRC/remote_proto.cc" "$SRC/remote_touchpad.cc" "$SRC/remote_presenter_json.cc" \
    "$OUT.cjson.o" -o "$OUT"
"$OUT"
