#!/bin/bash
# muse_link 主机自测：单元测试 + 连假 VM 的端到端测试。
# 用法：components/muse_link/host_test/run.sh [--asan]
# 依赖：cmake、brew 的 mbedtls 与 cjson、uv（Python 依赖装在 uv 的临时环境里，不动系统 Python）。
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
SDK="${MUSE_GADGET_SDK:-/Users/honwee/Metalio/work/muse-gadget-sdk}"
BUILD="${ML_HOST_BUILD:-/tmp/muse_link_host_build}"
SAN=OFF
[ "${1:-}" = "--asan" ] && SAN=ON && BUILD="$BUILD-asan"
API_PORT="${ML_API_PORT:-18780}"
NOISE_PORT="${ML_NOISE_PORT:-18781}"
FAKE=(uv run --quiet --with cryptography --with websockets --with pytest "$REPO/tools/muse/fake_vm.py"
      --sdk "$SDK" --host 127.0.0.1 --api-port "$API_PORT" --noise-port "$NOISE_PORT")
API="http://127.0.0.1:$API_PORT"
NOISE="ws://127.0.0.1:$NOISE_PORT"
fail=0

cmake -S "$HERE" -B "$BUILD" -DML_SANITIZE=$SAN >/dev/null && cmake --build "$BUILD" -j8 2>&1 | grep -E "error|warning|Error" 
[ -x "$BUILD/unit_test" ] && [ -x "$BUILD/e2e_test" ] || { echo "BUILD FAILED"; exit 1; }

echo "== unit_test"
"$BUILD/unit_test" "$SDK/protocols/test-vectors/vm-select-v1.json" || fail=1

wait_port() {  # 等假服务开始监听
  for _ in $(seq 1 100); do nc -z 127.0.0.1 "$1" 2>/dev/null && return 0; sleep 0.1; done
  echo "fake_vm did not start"; return 1
}

scenario() {  # scenario <名字> <e2e 模式> <fake_vm 的参数…>
  local name="$1" mode="$2"; shift 2
  local log="$BUILD/fake_vm.$name.log"
  echo "== e2e: $name"
  "${FAKE[@]}" "$@" >"$log" 2>&1 &
  local pid=$!
  wait_port "$NOISE_PORT" && wait_port "$API_PORT" || { cat "$log"; kill $pid 2>/dev/null; fail=1; return; }
  "$BUILD/e2e_test" "$API" "$NOISE" "$mode" 2>"$BUILD/device.$name.log" || fail=1
  local fake_rc=0
  if [ "$mode" = main ] || [ "$mode" = stream ]; then wait $pid; fake_rc=$?; else kill $pid 2>/dev/null; wait $pid 2>/dev/null; fi
  sed 's/^/  fake_vm| /' "$log"
  [ $fake_rc -eq 0 ] || { echo "fake_vm exited with $fake_rc"; fail=1; }
  LAST_LOG="$log"
}

expect() {  # expect <说明> <假服务日志里应出现的固定字符串>
  grep -qF -- "$2" "$LAST_LOG" || { echo "MISSING in fake_vm log ($1): $2"; fail=1; }
}

scenario main main --stale-access --reject-upgrades 1 --fragment --payload-wrap --exit-when-done \
  --do 'expect-request /chat/stream' \
  --do 'invoke device.guide' \
  --do 'invoke intel.show {"text":"每小时情报：第一条\n第二条"}' \
  --do 'invoke-big intel.show 150000' \
  --do 'invoke test.fail' \
  --do 'invoke test.silent' \
  --do 'invoke test.badjson' \
  --do 'invoke nope.unknown' \
  --do 'expect-request /requests-done' \
  --do 'close' \
  --do 'wait-register 60' \
  --do 'invoke intel.show {"text":"after reconnect"}' \
  --do 'unpair'
expect "refresh carried the stripped refresh token and sdk token" "refresh → 200，device_id=gadget-e2e001 sdk_token=有"
expect "register fields" "node_id=gadget-e2e001 family=gadget platform=esp32 model_id=metalio-ink4-plus model_name=Metalio E-Ink4 Plus version=0.0.0-hosttest"
expect "register lists intel.show" "命令 intel.show: required=['text'] optional=[] timeout_ms=60000"
expect "register lists device.guide" "命令 device.guide: required=[] optional=[] timeout_ms=None"
expect "heartbeat after registration" "收到 link.heartbeat"
expect "device.guide result" '"ok": true, "payload": {"format": "markdown", "guide": "# Host test\n\nA test device."}'
expect "intel.show result" '{"method": "link.result", "id": "inv-2", "ok": true, "payload": {"shown": true, "params_bytes": 49}}'
expect "big invoke result" '"id": "inv-3", "ok": true, "payload": {"shown": true, "params_bytes": 150011}'
expect "handler error" '"id": "inv-4", "ok": false, "error": "boom"'
expect "handler without a reply" '"id": "inv-5", "ok": false, "error": "command handler did not return a result"'
expect "handler with broken JSON" '"id": "inv-6", "ok": false, "error": "command returned a payload that is not JSON"'
expect "unknown command" '"id": "inv-7", "ok": false, "error": "unsupported command: nope.unknown"'
expect "chat request" "message='hello from the host test'"
expect "chat request headers" "设备请求 POST /chat/stream（service=SERVICE_DAEMON，body 91 字节，x-app-id=musegadget，content-type=application/json）"
expect "chunked upload" "设备请求 POST /echo（service=SERVICE_DAEMON，body 20000 字节"
expect "request cancel" "设备取消了 stream"
expect "after reconnect" '"id": "inv-8", "ok": true'

scenario stream stream --exit-when-done \
  --do 'expect-subscribe 30' \
  --do 'expect-request /chat/stream' \
  --do 'expect-request /api/voice/tts-stream?message_id=r-fake-msg-1' \
  --do 'expect-unsubscribe 20' \
  --do 'expect-request /stream-phase-2' \
  --do 'close' \
  --do 'wait-register 60' \
  --do 'expect-request /stream-done'
expect "subscribe accept header" "订阅已打开（stream"
expect "subscribe accept value" "accept=application/x-ndjson"
expect "fake reply pushed" "假回复已推完（r-fake-msg-1"
expect "tts accept" "accept=audio/mpeg"
expect "device closed the subscription" "设备关闭了订阅 stream"
expect "hang stream cancelled" "设备取消了 stream"

scenario revoked revoked --revoked
expect "refresh rejected" "refresh → 401"

scenario reject reject --reject-register
expect "register seen" "link.register（"

# 上行分块：单条 WebSocket 消息限 9000 字节时，700 KB 的上传（≈15 秒语音便签的 base64）照常成功。
scenario bigupload bigupload --max-frame 9000
expect "700 KB upload arrived" "设备请求 POST /echo（service=SERVICE_DAEMON，body 700000 字节"
expect "streamed upload arrived" "设备请求 POST /echo（service=SERVICE_DAEMON，body 300000 字节"

# 超大帧：单条消息限 4096 字节，设备发 8 KB 的帧 → 假服务以 1009 关闭，设备记下关闭码。
scenario toobig toobig --max-frame 4096
expect "fake closed with 1009" "我方关闭码 sent=1009"

# 任何 token 都不许进日志（假服务用的 token 都以 fake- 开头）。
if grep -l "fake-access\|fake-refresh\|fake-vm-token\|mgst_fake" "$BUILD"/device.*.log; then
  echo "TOKEN LEAKED into the device log"; fail=1
fi
echo "== device log (main)"; sed 's/^/  device| /' "$BUILD/device.main.log"

[ $fail -eq 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $fail
