#!/bin/sh
# 主机版执行器（hostdev）与 Go 版 simrelay 的真实对接：明文 ws 走本机回环，令牌与设备表都是临时生成的，
# 不连任何外网、不碰真卡。由 run.sh --interop 调用，也可单独跑：interop.sh <hostdev 路径>
#   VOHIVE_SRC   vohive 源码（含 cmd/simrelay），默认 ~/Documents/Codex/2026-08-08/https-github-com-wlzh-dji-4g/vohive-remote-sim-wt
#   VOWIFI_GO    vowifi-go 源码（replace 用），默认同目录下的 vowifi-go-remote-sim-wt
set -e
HOSTDEV=${1:?用法: interop.sh <hostdev>}
BASE="$HOME/Documents/Codex/2026-08-08/https-github-com-wlzh-dji-4g"
VOHIVE_SRC=${VOHIVE_SRC:-$BASE/vohive-remote-sim-wt}
VOWIFI_GO=${VOWIFI_GO:-$BASE/vowifi-go-remote-sim-wt}
WORK=$(mktemp -d /tmp/vwi.XXXXXX)
PORT=${PORT:-27580}
DEV=metalio-test
cleanup() {
    [ -n "$RELAY_PID" ] && kill "$RELAY_PID" 2>/dev/null || true
    [ -n "$HTTP_PID" ] && kill "$HTTP_PID" 2>/dev/null || true
    [ -n "$DEV_PID" ] && kill "$DEV_PID" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT
if lsof -nP -iTCP:"$PORT" -sTCP:LISTEN >/dev/null 2>&1 || lsof -nP -iTCP:"$((PORT + 1))" -sTCP:LISTEN >/dev/null 2>&1; then
    echo "端口 $PORT/$((PORT + 1)) 已被占用，用 PORT=<其他端口> 重跑"
    exit 1
fi

printf 'go 1.26.3\n\nuse %s\n\nreplace github.com/1239t/vowifi-go => %s\n' "$VOHIVE_SRC" "$VOWIFI_GO" > "$WORK/go.work"
(cd "$VOHIVE_SRC" && GOWORK="$WORK/go.work" GOFLAGS=-buildvcs=false go build -o "$WORK/simrelay" ./cmd/simrelay)

# 假的 vohive-mac 状态接口（只读 GET /api/status）
mkdir -p "$WORK/www/api"
echo '{"vowifi":{"running":true,"ims":true,"registration":{"state":"registered"}}}' > "$WORK/www/api/status"
HTTP_PORT=$((PORT + 1))
python3 -m http.server "$HTTP_PORT" --bind 127.0.0.1 --directory "$WORK/www" >/dev/null 2>&1 &
HTTP_PID=$!

TOKEN=$("$WORK/simrelay" -devices "$WORK/devices.json" -log-salt "$WORK/salt" -add-device "$DEV" 2>/dev/null)
"$WORK/simrelay" -devices "$WORK/devices.json" -log-salt "$WORK/salt" -listen "127.0.0.1:$PORT" \
    -sock "$WORK/r.sock" -audit "$WORK/audit.log" -vohive-status "http://127.0.0.1:$HTTP_PORT/api/status" \
    -status-every 1s > "$WORK/relay.log" 2>&1 &
RELAY_PID=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -S "$WORK/r.sock" ] && break
    sleep 0.3
done
if [ ! -S "$WORK/r.sock" ]; then
    echo "simrelay 没起来："
    cat "$WORK/relay.log"
    exit 1
fi

VOWIFI_TOKEN=$TOKEN "$HOSTDEV" -url "ws://127.0.0.1:$PORT/sim" -device "$DEV" -seconds 12 > "$WORK/dev.log" 2>&1 &
DEV_PID=$!

python3 - "$WORK/r.sock" "$DEV" <<'PY'
import json, os, socket, sys, time
sock_path, dev = sys.argv[1], sys.argv[2]
def call(s, f, req):
    s.sendall((json.dumps(req) + "\n").encode())
    return json.loads(f.readline())
s = socket.socket(socket.AF_UNIX); s.connect(sock_path); f = s.makefile()
for _ in range(50):
    st = call(s, f, {"id": 1, "op": "status", "device": dev})
    if st.get("online"):
        break
    time.sleep(0.2)
assert st.get("online"), st
sess = st["session"]
fails = []
def expect(name, cond, resp):
    print(("ok   " if cond else "FAIL ") + name, "" if cond else resp)
    if not cond:
        fails.append(name)
r = call(s, f, {"id": 2, "op": "at", "device": dev, "args": {"cmd": "AT+CIMI"}})
expect("AT+CIMI", r.get("ok") and "001010000000001" in r.get("resp", ""), r)
r = call(s, f, {"id": 3, "op": "at", "device": dev, "args": {"cmd": "AT+CRSM=178,12032,1,4,0"}})
expect("EF_DIR 第 1 条", r.get("ok") and "+CRSM: 144" in r.get("resp", ""), r)
r = call(s, f, {"id": 4, "op": "open", "device": dev, "session": sess, "args": {"aid": "A0000000871002FF44FF128900000100"}})
expect("打开 USIM 通道", r.get("ok") and r.get("ch", 0) >= 1, r)
ch = r.get("ch", 1)
apdu = "0088008122" + "10" + os.urandom(16).hex().upper() + "10" + os.urandom(16).hex().upper()
r = call(s, f, {"id": 5, "op": "apdu", "device": dev, "session": sess, "args": {"ch": ch, "apdu": apdu}})
expect("AUTHENTICATE（随机挑战 → 9862）", r.get("ok") and r.get("sw") == "9862", r)
r = call(s, f, {"id": 6, "op": "apdu", "device": dev, "session": sess, "args": {"ch": ch + 4, "apdu": "00C0000010"}})
expect("设备拒绝不属于本会话的通道", r.get("err") == "forbidden", r)
r = call(s, f, {"id": 7, "op": "close", "device": dev, "session": sess, "args": {"ch": ch}})
expect("关闭通道", r.get("ok"), r)
r = call(s, f, {"id": 8, "op": "at", "device": dev, "args": {"cmd": "AT+CFUN=0"}})
expect("中继拒绝白名单外 AT", r.get("err") == "forbidden", r)

# 通话通道（§11）：另开一条本地连接挂 call_attach，发来电与媒体，hostdev 作回声设备。
# 旧版中继不认识 call_attach 时跳过。
import struct
c = socket.socket(socket.AF_UNIX); c.connect(sock_path); cf = c.makefile("rb")
c.sendall((json.dumps({"op": "call_attach", "device": dev}) + "\n").encode())
att = json.loads(cf.readline())
def read_frame():
    hdr = cf.read(3)
    kind, n = hdr[0:1], struct.unpack(">H", hdr[1:3])[0]
    return kind, cf.read(n)
def send_frame(kind, payload):
    c.sendall(kind + struct.pack(">H", len(payload)) + payload)
if not att.get("ok"):
    print("skip 通话通道（中继不支持 call_attach）")
else:
    k, p = read_frame()
    expect("call_link 在线", k == b"J" and json.loads(p).get("online") is True, p)
    send_frame(b"J", json.dumps({"type": "call_invite", "call": 321, "from": "+10000000000"}).encode())
    k, p = read_frame()
    m = json.loads(p) if k == b"J" else {}
    expect("设备接听（call_answer）", m.get("type") == "call_answer" and m.get("call") == 321, p)
    send_frame(b"J", json.dumps({"type": "call_state", "call": 321, "state": "connected", "codec": "PCMA"}).encode())
    sent = []
    for i in range(5):
        fr = bytes([1, 8]) + struct.pack(">HHI", 321, 1000 + i, 160 * i) + bytes([0x10 + i]) * 160
        sent.append(fr)
        send_frame(b"M", fr)
    got = []
    while len(got) < 5:
        k, p = read_frame()
        if k == b"M":
            got.append(p)
    expect("媒体帧经设备回送、字节不变", got == sent, len(got))
sys.exit(1 if fails else 0)
PY
wait "$DEV_PID" || true
DEV_PID=
echo "--- hostdev 输出"
cat "$WORK/dev.log"
grep -q '^ready ping=15' "$WORK/dev.log"
grep -q '^status registered' "$WORK/dev.log"
grep -q '^req AUTHENTICATE ok=1 sw=9862' "$WORK/dev.log"
grep -q '^end stopped open_after_close=0' "$WORK/dev.log"
if grep -q '^call invite' "$WORK/dev.log"; then
    grep -q '^call state connected' "$WORK/dev.log"
    grep -q '^media echoed 5' "$WORK/dev.log"
fi

# 错误令牌：中继拒绝，设备认出 auth_rejected 并按 60 s 退避
VOWIFI_TOKEN=$(echo "$TOKEN" | tr '0-9a-f' '1-9a-f0') "$HOSTDEV" -url "ws://127.0.0.1:$PORT/sim" -device "$DEV" -seconds 3 \
    > "$WORK/bad.log" 2>&1 || true
cat "$WORK/bad.log"
grep -q '^end auth_rejected' "$WORK/bad.log"

echo "--- 审计（只应有类别、SW、耗时，不应有 IMSI 或 APDU）"
cat "$WORK/audit.log"
grep -q '"event":"connect"' "$WORK/audit.log"
grep -q '"event":"auth_fail"' "$WORK/audit.log"
if grep -q '001010000000001\|0088008122\|10000000000' "$WORK/audit.log"; then
    echo "FAIL 审计里出现了敏感内容"
    exit 1
fi
echo "interop: PASS"
