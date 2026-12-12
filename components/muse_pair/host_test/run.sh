#!/bin/bash
# muse_pair 主机自测：编译 sim_pair（胶水层的平台无关部分 + 原样的配对核心 + SDK 的内置加密后端），
# 用 SDK 的独立手机端 phone.py 跑端到端场景。不碰蓝牙、串口和网络。
# 用法：components/muse_pair/host_test/run.sh
# 依赖：cc、uv（cryptography 装在 uv 的临时环境里，不动系统 Python）、muse-gadget-sdk 检出目录。
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
COMP="$(cd "$HERE/.." && pwd)"
CORE="$(cd "$COMP/../mg_link_setup" && pwd)"
SDK="${MUSE_GADGET_SDK:-/Users/honwee/Metalio/work/muse-gadget-sdk}"
BUILD="${MUSE_PAIR_HOST_BUILD:-/tmp/muse_pair_host_build}"
UP="$SDK/xplat/mg_link_setup"
mkdir -p "$BUILD"

# 固件里用 PSA 后端；主机上用 SDK 的内置后端（micro-ecc），协议核心与胶水是同一份源码。
SRCS=("$HERE/sim_pair.c" "$COMP/src/muse_pair_core.c"
      "$CORE/src/mg_link_setup.c" "$CORE/src/mgls_util.c" "$CORE/src/mg_token_proof.c"
      "$UP/src/crypto/mgls_crypto_builtin.c" "$UP/src/crypto/mgls_uecc.c")
INC=(-I"$COMP/include" -I"$COMP/src" -I"$CORE/include" -I"$CORE/src" -I"$CORE/protocols" -I"$UP/src/crypto")
FLAGS=(-std=c11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all
       -DMGLS_ENABLE_WIFI=1 -DMGLS_ENABLE_LOG=1)

echo "== vendored core is byte-identical to the SDK checkout"
for f in include/mg_link_setup.h include/mg_token_proof.h include/mgls_config.h include/mgls_crypto.h \
         src/mg_link_setup.c src/mg_token_proof.c src/mgls_util.c src/mgls_util.h src/crypto/mgls_crypto_psa.c; do
    cmp "$UP/$f" "$CORE/$f"
done
cmp "$SDK/protocols/mgcommands.h" "$CORE/protocols/mgcommands.h"

echo "== build (release, then bench with the simulated press)"
cc "${FLAGS[@]}" "${INC[@]}" "${SRCS[@]}" -o "$BUILD/sim_pair"
cc "${FLAGS[@]}" -DMGLS_ENABLE_SIMULATED_PRESS "${INC[@]}" "${SRCS[@]}" -o "$BUILD/sim_pair_bench"

echo "== end to end against the SDK's phone"
MUSE_GADGET_SDK="$SDK" MUSE_PAIR_SIM="$BUILD/sim_pair" MUSE_PAIR_SIM_BENCH="$BUILD/sim_pair_bench" \
    uv run --quiet --with cryptography python3 "$HERE/test_pair.py"
