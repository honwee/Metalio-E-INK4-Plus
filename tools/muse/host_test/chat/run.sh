#!/bin/bash
# muse_chat.cc（Muse 对话业务层）的主机端到端测试：起 tools/muse/fake_vm.py，跑 chat_test。
# 用法：tools/muse/host_test/chat/run.sh [--asan]
# 依赖：cmake、brew 的 mbedtls 与 cjson、uv（Python 依赖装在 uv 的临时环境里）。
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../../.." && pwd)"
SDK="${MUSE_GADGET_SDK:-/Users/honwee/Metalio/work/muse-gadget-sdk}"
BUILD="${MC_HOST_BUILD:-/tmp/muse_chat_host_test}"
SAN=OFF
[ "${1:-}" = "--asan" ] && SAN=ON && BUILD="$BUILD-asan"
API_PORT="${MC_API_PORT:-38780}"
NOISE_PORT="${MC_NOISE_PORT:-38781}"

cmake -S "$HERE" -B "$BUILD" -DMC_SANITIZE=$SAN >/dev/null && cmake --build "$BUILD" -j8 2>&1 | grep -E "error|warning"
[ -x "$BUILD/chat_test" ] || { echo "BUILD FAILED"; exit 1; }

LOG="$BUILD/fake_vm.log"
uv run --quiet --with cryptography --with websockets --with pytest "$REPO/tools/muse/fake_vm.py" \
  --sdk "$SDK" --host 127.0.0.1 --api-port "$API_PORT" --noise-port "$NOISE_PORT" \
  --tts-file "$HERE/tone.mp3" --exit-when-done \
  --do 'expect-text 第一句' \
  --do 'expect-request /chat-phase-remote 60' \
  --do 'remote-turn 手机上的一句话' \
  --do 'expect-request /chat-phase-watch 60' \
  --do 'remote-turn 主聊天的新消息' \
  --do 'expect-request /chat-done 180' >"$LOG" 2>&1 &
pid=$!
for _ in $(seq 1 100); do nc -z 127.0.0.1 "$NOISE_PORT" 2>/dev/null && break; sleep 0.1; done

fail=0
"$BUILD/chat_test" "http://127.0.0.1:$API_PORT" "ws://127.0.0.1:$NOISE_PORT" 2>"$BUILD/device.log" || fail=1
wait $pid || { echo "fake_vm exited with $?"; fail=1; }
sed 's/^/  fake_vm| /' "$LOG" | grep -v "Traceback\|File \"\|^  fake_vm|     \|EOFError\|InvalidMessage\|direct cause\|^  fake_vm| $\|opening handshake"

expect() {  # expect <说明> <假服务日志里应出现的固定字符串>
  grep -qF -- "$2" "$LOG" || { echo "MISSING in fake_vm log ($1): $2"; fail=1; }
}
expect "text body" "message='第一句：你好' output_modality=text device_id=gadget-chat01 items=0 session=main"
expect "subscribe main" "会话=main）"
expect "subscribe side" "会话=trip-123）"
expect "side chat body" "message='旁聊里问一句' output_modality=text device_id=gadget-chat01 items=0 session=trip-123"
expect "new side chat 404" "：不存在 → 404"
expect "new side chat created" "（新建旁聊）"
expect "history filtered by session" "session=有 channel=all"
expect "history across chats" "session=无 channel=all"
expect "voice note wav" "RIFF=b'RIFF' rate=16000"
expect "voice note device" "device=mcu-wearable"
expect "voice mode body" "message='讲个笑话' output_modality=voice"
expect "tts request" "TTS 请求：/api/voice/tts-stream?message_id=r-fake-msg-"

# 日志里不许有消息正文与 token
for secret in "你好" "旅行" "测试旁聊" "笑话" "转写" "fake-access" "fake-refresh" "fake-vm-token"; do
  if grep -qF "$secret" "$BUILD/device.log"; then echo "LEAKED into the device log: $secret"; fail=1; fi
done
echo "== device log"; sed 's/^/  device| /' "$BUILD/device.log" | head -80
[ $fail -eq 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $fail
