#!/bin/sh
# 主机上编译并运行简报解析、断行、农历与天气解析的单测（不需要 ESP-IDF 环境，只要 c++ 编译器）。
set -e
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
out="${TMPDIR:-/tmp}/muse_brief_host_test"
mkdir -p "$out"
cjson="$root/managed_components/espressif__cjson/cJSON"
# 部分 macOS 的命令行工具里有一份残缺的 libc++ 头排在 SDK 之前（<cstddef> 都找不到）：改用 SDK 里的那份
stdinc=""
if [ "$(uname)" = Darwin ]; then
    sdk="$(xcrun --show-sdk-path 2>/dev/null || true)"
    [ -d "$sdk/usr/include/c++/v1" ] && stdinc="-nostdinc++ -isystem $sdk/usr/include/c++/v1"
fi
cc -c -O1 -I"$cjson" "$cjson/cJSON.c" -o "$out/cJSON.o"
c++ -std=c++20 -O1 -Wall -Wextra $stdinc -I"$root/main" -I"$cjson" \
    "$here/test_brief.cpp" "$root/main/business/muse/muse_brief.cc" \
    "$root/main/business/weather/lunar_calendar.cc" "$root/main/business/weather/open_meteo.cc" "$out/cJSON.o" -o "$out/test_brief"
"$out/test_brief" "$here"
