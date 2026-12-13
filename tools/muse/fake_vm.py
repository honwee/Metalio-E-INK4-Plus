#!/usr/bin/env python3
# 假 Muse 服务：在局域网里模拟 Muse 的设备 API 和一台 VM，用来在没有真实凭据时
# 测试固件的 muse_link 组件（components/muse_link）。
#
# 协议实现全部复用 muse-gadget-sdk（Apache-2.0）的 Python 代码：Noise 握手、分帧、
# service 编解码来自 linux/src/musegadget/noise，假 VM 夹具 FakeVm 来自
# linux/tests/test_link_client.py。本文件不复制 SDK 源码，只通过 sys.path 引用。
# SPDX-License-Identifier: Apache-2.0
"""假 Muse 服务（仅调试用，明文 http/ws，绝不要暴露到公网）。

提供：
  http://<host>:<api-port>/fetch_vms             GET，Bearer access token
  http://<host>:<api-port>/device_token/refresh  POST，Bearer hatch_refresh:<refresh>
  ws://<host>:<noise-port>/v1/noise?vm_id=…      Noise XX 握手 + /api/gadget/control

运行（依赖 cryptography、websockets、pytest；不要装进系统 Python）：
  uv run --with cryptography --with websockets --with pytest \\
      tools/muse/fake_vm.py --host 0.0.0.0

设备端：打开 Kconfig MUSE_LINK_DEV_INSECURE，api_url 设为 http://<Mac 的 IP>:8780，
noise_host 设为 ws://<Mac 的 IP>:8781，凭据写成本脚本启动时打印的 access/refresh token。

设备注册后，在标准输入里敲命令（或用 --do 预先排好）：
  invoke <命令名> [JSON 参数]     发一次 link.invoke 并打印 link.result
  invoke-big <命令名> <字节数>    参数 {"text": "x"*N}，用来测大消息/多帧重组
  unpair                          发 link.unpaired（设备应清除凭据）
  close                           断开当前连接（设备应重连）
  （--max-frame N：设备发来的单条 WebSocket 消息超过 N 字节时以 1009 关闭连接）
  expect-request <路径> [秒]      等设备主动发来一个该路径的请求（如 /chat/stream）
  wait-register [秒]              等下一次 link.register
  expect-subscribe [秒]           等设备打开 /chat/subscribe（流式）
  expect-unsubscribe [秒]         等设备关掉（Reset）订阅
  chat-event <JSON>               往所有打开的订阅推一行聊天事件（NDJSON）
  remote-turn <文字>              模拟手机上的一轮：推 message.user 与流式回复

聊天相关（设备主动请求）：
  POST /chat/subscribe      200，响应体不结束，之后按行推事件（NDJSON）
  POST /chat/stream         回 {"ok":true,"result":{"message_id":…}}；有订阅时随后推一轮假回复
                            （agent.status → message.user → delta.* → message.assistant → task.status）
  GET  /chat/history?limit=&session_id=&channel=
                            {"ok":true,"result":{"channel":…,"chat_events":[…]}}：形状照真机 GET /chat/history?limit=1
                            的返回（chat_context.chat_id / chat_kind / originating_channel、display_text、role、
                            event_name、message_id、created_at）；默认跨全部会话，session_id / channel=main 过滤
  POST /chat/subscribe {"session_id":X}  只推这个会话的事件；没有的旁聊回 404（同 SDK open_side_chat）
  POST /chat/stream {"session_id":X}     没见过的 X 由这条消息创建旁聊；确认带 session_id 与 is_thread
  GET  /api/voice/tts-stream?message_id=…  分三块回假字节；给了 --tts-file 时回那个 MP3 文件
预置三个会话：主聊天（main-session-1）、旁聊 trip-123、旁聊 notes-456，各有两条历史。
  sleep <秒>
  quit
"""

from __future__ import annotations

import argparse
import asyncio
import http.server
import json
import os
import secrets
import sys
import threading
import urllib.parse
from http import HTTPStatus

DEFAULT_SDK = "/Users/honwee/Metalio/work/muse-gadget-sdk"


def import_sdk(sdk_root: str):
    """把 SDK 的 linux/src 与 linux/tests 加进 sys.path 并导入要用的东西。"""
    src = os.path.join(sdk_root, "linux", "src")
    tests = os.path.join(sdk_root, "linux", "tests")
    if not os.path.isdir(src) or not os.path.isdir(tests):
        sys.exit(f"找不到 muse-gadget-sdk：{sdk_root}（用 --sdk 或环境变量 MUSE_GADGET_SDK 指定）")
    sys.path[:0] = [src, tests]
    try:
        import websockets  # noqa: F401
        from musegadget.link_client import encode_message
        from musegadget.noise import ApplicationResponse, ServiceFrame
        from musegadget.noise.envelope import BodyChunk, ServiceType
        from test_link_client import FakeVm
    except ImportError as exc:
        sys.exit(f"缺少依赖（{exc}）。请用：uv run --with cryptography --with websockets "
                 "--with pytest tools/muse/fake_vm.py …")
    return FakeVm, ServiceFrame, ApplicationResponse, ServiceType, encode_message, BodyChunk


def say(text: str) -> None:
    print(text, flush=True)


def short(token: str) -> str:
    return token if len(token) <= 24 else token[:12] + "…" + token[-4:]


class State:
    """设备 API 与 VM 共用的状态；HTTP 线程和 asyncio 线程都会碰，用锁保护。"""

    def __init__(self, args) -> None:
        self.lock = threading.Lock()
        self.access = args.access_token
        self.refresh = args.refresh_token
        self.vm_id = args.vm_id
        self.vm_token = args.vm_token
        self.stale_access = args.stale_access
        self.reject_upgrades = args.reject_upgrades
        self.payload_wrap = args.payload_wrap
        self.revoked = args.revoked
        self.rotations = 0
        self.fetches = 0


def make_api_handler(state: State):
    class Api(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *a):  # 自己打日志，不要默认的 stderr 行
            pass

        def reply(self, status: int, obj) -> None:
            body = json.dumps(obj).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)
            self.close_connection = True

        def do_GET(self):
            if self.path != "/fetch_vms":
                return self.reply(404, {"error": "not found"})
            auth = self.headers.get("Authorization", "")
            if self.headers.get("X-API-Version") != "1.0.0":
                say(f"[api] fetch_vms 缺少 X-API-Version: 1.0.0 → 400（UA={self.headers.get('User-Agent')}）")
                return self.reply(400, {"error": "missing X-API-Version"})
            with state.lock:
                state.fetches += 1
                good = auth == f"Bearer {state.access}" and not state.stale_access and not state.revoked
                vm = {"vm_id": state.vm_id, "vm_name": "Fake Muse", "vm_url": f"wss://{state.vm_id}.example/",
                      "vm_auth_token": state.vm_token, "default": True}
            if not good:
                say("[api] fetch_vms → 401（access token 不对或已过期）")
                return self.reply(401, {"error": "unauthorized"})
            say(f"[api] fetch_vms → 200（UA={self.headers.get('User-Agent')}）")
            # 再放一台没有 vm_id、也不是默认的 VM，检验设备的选择规则。
            other = {"vm_name": "Other", "vm_url": "wss://other-vm.example/", "vm_auth_token": "other-token"}
            self.reply(200, {"vm_list": [other, vm]})

        def do_POST(self):
            length = int(self.headers.get("Content-Length") or 0)
            raw = self.rfile.read(length) if length else b""
            if self.path != "/device_token/refresh":
                return self.reply(404, {"error": "not found"})
            auth = self.headers.get("Authorization", "")
            try:
                body = json.loads(raw)
            except ValueError:
                body = None
            with state.lock:
                good = auth == f"Bearer hatch_refresh:{state.refresh}" and not state.revoked
                if good and isinstance(body, dict) and body.get("device_id"):
                    state.rotations += 1
                    state.access = f"fake-access-{state.rotations}-{secrets.token_hex(8)}"
                    state.refresh = f"fake-refresh-{state.rotations}-{secrets.token_hex(8)}"
                    state.stale_access = False
                    tokens = {"access_token": state.access, "refresh_token": state.refresh}
                else:
                    tokens = None
            if not good:
                say("[api] refresh → 401（refresh token 不对，或配对已失效）")
                return self.reply(401, {"error": "unauthorized"})
            if tokens is None:
                say(f"[api] refresh → 400（body 不对：{raw[:80]!r}）")
                return self.reply(400, {"error": "bad body"})
            say(f"[api] refresh → 200，device_id={body.get('device_id')} "
                f"sdk_token={'有' if body.get('sdk_token') else '无'}，新 access={short(tokens['access_token'])}")
            self.reply(200, {"payload": tokens} if state.payload_wrap else tokens)

    return Api


class Fragmenting:
    """包一层 WebSocket：发出的每条消息拆成两个分片帧，检验设备的分片重组。"""

    def __init__(self, ws) -> None:
        self._ws = ws

    async def send(self, data) -> None:
        data = bytes(data)
        if len(data) < 2:
            await self._ws.send(data)
        else:
            cut = max(1, len(data) // 3)
            await self._ws.send([data[:cut], data[cut:]])

    async def recv(self):
        return await self._ws.recv()

    async def close(self) -> None:
        await self._ws.close()


class Measuring:
    """包一层 WebSocket：记下设备发来的最大一条消息（检验设备上行的单帧大小）。"""

    def __init__(self, ws, hub) -> None:
        self._ws = ws
        self._hub = hub

    async def send(self, data) -> None:
        await self._ws.send(data)

    async def recv(self):
        data = await self._ws.recv()
        size = len(data)
        if size > self._hub.max_rx:
            self._hub.max_rx = size
        return data

    async def close(self) -> None:
        await self._ws.close()


class Hub:
    """当前会话与命令执行。"""

    def __init__(self, sdk, state: State, args) -> None:
        (self.FakeVm, self.ServiceFrame, self.ApplicationResponse, self.ServiceType, self.encode_message,
         self.BodyChunk) = sdk
        self.state = state
        self.args = args
        self.vm = None
        self.ws = None
        self.send_lock = asyncio.Lock()
        self.registered = asyncio.Event()
        self.registrations = 0
        self.results: dict[str, asyncio.Future] = {}
        self.requests_seen: list[str] = []
        self.request_event = asyncio.Event()
        self.invoke_seq = 0
        self.failed = False
        self.subs: dict[int, tuple] = {}        # stream_id -> (vm, 会话 key)（打开着的 /chat/subscribe）
        self.main_key = "main-session-1"
        self.chats: dict[str, list] = {}         # 会话 key -> 历史事件（chat_events 的元素）
        self.history_seq = 0
        self.seed_history()
        self.subscribes = 0
        self.unsubscribes = 0
        self.chat_seq = 0
        self.turn_seq = 0
        self.tasks: set = set()
        self.expected: dict[str, int] = {}
        self.texts_seen: list[str] = []
        self.max_rx = 0                          # 设备发来的最大一条 WebSocket 消息（字节）

    # ---- WebSocket 升级前的检查 ------------------------------------------------

    def process_request(self, connection, request):
        url = urllib.parse.urlsplit(request.path)
        query = urllib.parse.parse_qs(url.query)
        auth = request.headers.get("Authorization", "")
        with self.state.lock:
            reject = self.state.reject_upgrades > 0
            if reject:
                self.state.reject_upgrades -= 1
            good = (url.path == "/v1/noise" and query.get("vm_id") == [self.state.vm_id]
                    and auth == f"Bearer {self.state.vm_token}")
        if reject:
            say("[vm] 升级 → 401（--reject-upgrades）")
            return connection.respond(HTTPStatus.UNAUTHORIZED, "rejected\n")
        if not good:
            say(f"[vm] 升级 → 401（path={url.path} vm_id={query.get('vm_id')}，或 VM token 不对）")
            return connection.respond(HTTPStatus.UNAUTHORIZED, "unauthorized\n")
        return None

    # ---- 一条连接 --------------------------------------------------------------

    async def handle(self, ws) -> None:
        say(f"[vm] 连接来自 {ws.remote_address[0]}，开始 Noise 握手")
        self.max_rx = 0
        vm = self.FakeVm(Measuring(Fragmenting(ws) if self.args.fragment else ws, self))
        try:
            await asyncio.wait_for(vm.handshake(), 20)
        except Exception as exc:
            say(f"[vm] 握手失败：{type(exc).__name__}: {exc}")
            return
        say("[vm] Noise 握手完成")
        pending: dict[int, tuple] = {}
        try:
            while True:
                service, frame = await vm.next_request()
                if frame.kind == "request":
                    request = frame.value
                    if request.path == "/api/gadget/control" and request.verb == "POST":
                        if service != self.ServiceType.SERVICE_GADGET or request.end_body:
                            say(f"[vm] 控制流开得不对：service={service!r} end_body={request.end_body}")
                            self.failed = True
                        vm.stream_id = frame.stream_id
                        self.vm, self.ws = vm, ws
                        await self.send_frame(vm, self.ServiceFrame.response(
                            frame.stream_id, self.ApplicationResponse(status=200, end_body=False)))
                        say(f"[vm] 控制流已打开（stream {frame.stream_id}）")
                    else:
                        pending[frame.stream_id] = (service, request, bytearray(request.body))
                        if request.end_body:
                            await self.answer(vm, frame.stream_id, *pending.pop(frame.stream_id))
                elif frame.kind == "body_chunk":
                    if frame.stream_id == vm.stream_id:
                        for message in vm.messages.feed(frame.value.data):
                            await self.on_message(vm, message)
                    elif frame.stream_id in pending:
                        pending[frame.stream_id][2].extend(frame.value.data)
                        if frame.value.end_body:
                            await self.answer(vm, frame.stream_id, *pending.pop(frame.stream_id))
                elif frame.kind == "reset":
                    pending.pop(frame.stream_id, None)
                    if self.subs.pop(frame.stream_id, None) is not None:
                        self.unsubscribes += 1
                        self.request_event.set()
                        say(f"[vm] 设备关闭了订阅 stream {frame.stream_id}")
                    say(f"[vm] 设备取消了 stream {frame.stream_id}")
        except Exception as exc:
            # websockets 的 ConnectionClosed 带着双方的关闭帧：超过 --max-frame 时我们发的是 1009
            sent = getattr(exc, "sent", None)
            rcvd = getattr(exc, "rcvd", None)
            say(f"[vm] 连接结束：{type(exc).__name__}（我方关闭码 sent={getattr(sent, 'code', None)}，"
                f"设备关闭码 rcvd={getattr(rcvd, 'code', None)}）")
        finally:
            say(f"[vm] 本连接设备发来的最大 WebSocket 消息：{self.max_rx} 字节（上限 {self.args.max_frame}）")
            for stream_id in [k for k, v in self.subs.items() if v[0] is vm]:
                self.subs.pop(stream_id, None)
            if self.vm is vm:
                self.vm = self.ws = None
                self.registered.clear()
                for future in self.results.values():
                    if not future.done():
                        future.set_exception(ConnectionError("连接断了"))

    async def send_frame(self, vm, frame) -> None:
        async with self.send_lock:   # 加密会推进 nonce：发送必须串行
            await vm.send_frame(frame)

    async def send_message(self, vm, message: dict) -> None:
        async with self.send_lock:
            await vm.send_message(message)

    async def on_message(self, vm, message: dict) -> None:
        method = message.get("method")
        if method == "link.register":
            params = message.get("params") or {}
            raw = len(json.dumps(message, separators=(",", ":")).encode())
            say(f"[vm] link.register（{raw} 字节）：node_id={params.get('node_id')} "
                f"family={params.get('device_family')} platform={params.get('platform')} "
                f"model_id={params.get('model_id')} model_name={(params.get('metadata') or {}).get('model_name')} "
                f"version={params.get('version')}")
            for name, spec in (params.get("commands_v2") or {}).items():
                say(f"       命令 {name}: required={list((spec.get('required') or {}))} "
                    f"optional={list((spec.get('optional') or {}))} timeout_ms={spec.get('timeout_ms')}")
            if self.args.print_register:
                say(json.dumps(message, ensure_ascii=False, indent=2))
            if self.args.reject_register:
                await self.send_message(vm, {"type": "res", "id": message.get("id"), "ok": False,
                                             "error": {"code": "refused", "message": "fake refusal"}})
                return
            await self.send_message(vm, {"type": "res", "id": message.get("id"), "ok": True,
                                         "result": {"status": "registered"}})
            self.registrations += 1
            self.registered.set()
        elif method == "link.result":
            future = self.results.pop(message.get("id"), None)
            if future is not None and not future.done():
                future.set_result(message)
            else:
                say(f"[vm] 没人等的 link.result：{json.dumps(message, ensure_ascii=False)[:200]}")
        elif method == "link.heartbeat":
            say("[vm] 收到 link.heartbeat")
        else:
            say(f"[vm] 其他控制消息：{json.dumps(message, ensure_ascii=False)[:200]}")

    async def answer(self, vm, stream_id: int, service, request, body: bytearray) -> None:
        headers = {h.key.lower(): h.value for h in request.headers}
        say(f"[vm] 设备请求 {request.verb} {request.path}（service={service.name}，body {len(body)} 字节，"
            f"x-app-id={headers.get('x-app-id')}，content-type={headers.get('content-type')}）")
        if request.path == "/hang":   # 故意不应答，用来测设备端的请求超时
            self.requests_seen.append(request.path)
            self.request_event.set()
            return
        if request.path == "/chat/subscribe" and request.verb == "POST":
            accept = headers.get("accept")
            try:
                key = (json.loads(bytes(body) or b"{}") or {}).get("session_id") or self.main_key
            except Exception:
                key = self.main_key
            self.requests_seen.append(request.path)
            self.request_event.set()
            if key not in self.chats:
                say(f"[vm] 订阅旁聊 {key}：不存在 → 404")
                await self.send_frame(vm, self.ServiceFrame.response(stream_id, self.ApplicationResponse(
                    status=404, body=b'{"ok":false}', end_body=True)))
                return
            await self.send_frame(vm, self.ServiceFrame.response(stream_id, self.ApplicationResponse(
                status=200, body=b'{"type":"subscribed","ok":true}\n', end_body=False)))
            self.subs[stream_id] = (vm, key)
            self.subscribes += 1
            say(f"[vm] 订阅已打开（stream {stream_id}，accept={accept}，会话={'main' if key == self.main_key else key}）")
            await self.push_event({"event": "agent.status", "payload": {
                "session_id": key, "is_thread": key != self.main_key, "activity_code": "online"}}, key)
            return
        if request.path.startswith("/api/voice/tts-stream") and request.verb == "GET":
            say(f"[vm] TTS 请求：{request.path}，accept={headers.get('accept')}")
            await self.send_frame(vm, self.ServiceFrame.response(stream_id, self.ApplicationResponse(
                status=200, body=b"", end_body=False)))
            if self.args.tts_file:
                data = open(self.args.tts_file, "rb").read()
                parts = [data[i:i + 3000] for i in range(0, len(data), 3000)]
            else:
                parts = [bytes([0x41 + i]) * 5000 for i in range(3)]
            for i, part in enumerate(parts):
                await asyncio.sleep(0.05)
                await self.send_frame(vm, self.ServiceFrame.body_chunk(stream_id, self.BodyChunk(
                    data=part, end_body=i == len(parts) - 1)))
            self.requests_seen.append(request.path)
            self.request_event.set()
            return
        if request.path == "/hang-stream":   # 回响应头后什么都不发，测设备端主动关闭
            await self.send_frame(vm, self.ServiceFrame.response(stream_id, self.ApplicationResponse(
                status=200, body=b"", end_body=False)))
            self.requests_seen.append(request.path)
            self.request_event.set()
            return
        if request.path.startswith("/chat/history") and request.verb == "GET":
            query = urllib.parse.parse_qs(urllib.parse.urlsplit(request.path).query)
            limit = int((query.get("limit") or ["20"])[0])
            session = (query.get("session_id") or [None])[0]
            channel = (query.get("channel") or ["all"])[0]
            if session:
                rows = list(self.chats.get(session, []))
            elif channel == "main":
                rows = list(self.chats.get(self.main_key, []))
            else:
                rows = sorted((e for chat in self.chats.values() for e in chat), key=lambda e: e["created_at"])
            rows = rows[-limit:]
            say(f"[vm] 历史：limit={limit} session={'有' if session else '无'} channel={channel} → {len(rows)} 条")
            status, reply = 200, {"ok": True, "result": {"channel": channel, "chat_events": rows}}
        elif request.path == "/chat/stream" and request.verb == "POST":
            try:
                parsed = json.loads(bytes(body))
            except Exception:
                parsed = {}
            text = parsed.get("message")
            if text:
                self.texts_seen.append(text)
            items = parsed.get("items") or []
            voice = None
            for item in items:
                if isinstance(item, dict) and item.get("mime_type") == "audio/wav":
                    import base64 as _b64
                    raw = _b64.b64decode(item.get("data_base64") or "")
                    rate = int.from_bytes(raw[24:28], "little") if len(raw) >= 44 else 0
                    voice = len(raw)
                    say(f"       voice note: wav {len(raw)} 字节，RIFF={raw[:4]!r} rate={rate} "
                        f"pcm≈{max(0, len(raw) - 44) / 32000:.1f}s device={parsed.get('device')}")
            key = parsed.get("session_id") or self.main_key
            created = key not in self.chats
            if created:
                self.chats[key] = []
            say(f"       message={text!r} output_modality={parsed.get('output_modality')} "
                f"device_id={parsed.get('device_id')} items={len(items)} "
                f"session={'main' if key == self.main_key else key}{'（新建旁聊）' if created else ''}")
            self.turn_seq += 1
            message_id = f"fake-msg-{self.turn_seq}"
            thread = key != self.main_key
            status, reply = 200, {"ok": True, "result": {"message_id": message_id, "session_id": key,
                                                         "is_thread": thread},
                                  "message_id": message_id}
            user_text = text if text else ("（语音转写）今天天气怎么样" if voice else "")
            task = asyncio.get_running_loop().create_task(self.fake_turn(message_id, user_text, key=key))
            self.tasks.add(task)
            task.add_done_callback(self.tasks.discard)
        elif request.path == "/api/gadget/me":
            status, reply = 200, {"ok": True, "result": {"api_version": 1, "muse_name": "Fake Muse"}}
        elif request.path == "/echo":
            status, reply = 200, {"ok": True, "bytes": len(body)}
        else:
            status, reply = 404, {"ok": False}
        await self.send_frame(vm, self.ServiceFrame.response(stream_id, self.ApplicationResponse(
            status=status, body=json.dumps(reply).encode(), end_body=True)))
        self.requests_seen.append(request.path)
        self.request_event.set()

    # ---- 聊天订阅 ----------------------------------------------------------------

    def seed_history(self) -> None:
        for key, pairs in ((self.main_key, [("今天有什么安排", "好的，我来帮你整理今天的重点。")]),
                           ("trip-123", [("帮我规划一个上海三日旅行计划吧", "好的。下面是一份上海三日旅行计划。")]),
                           ("notes-456", [("读书笔记：总结一下这本书", "这本书的核心观点是保持独立思考。")])):
            self.chats[key] = []
            for user, answer in pairs:
                uid = f"h-{key}-u"
                self.add_history(key, "user", uid, user)
                self.add_history(key, "assistant", f"h-{key}-a", answer, parent=uid)

    def add_history(self, key: str, role: str, message_id: str, text: str, parent: str | None = None) -> None:
        self.history_seq += 1
        row = {"agent_id": None,
               "chat_context": {"chat_id": key, "chat_kind": "direct" if key == self.main_key else "thread",
                                "event_kind": "message", "originating_channel": "main",
                                "require_mention": False},
               "display_text": text, "role": role, "event_name": f"message.{role}", "message_id": message_id,
               "created_at": f"2026-12-13T{8 + self.history_seq // 60:02d}:{self.history_seq % 60:02d}:00Z"}
        if parent:
            row["reply_to_message_id"] = parent
        self.chats.setdefault(key, []).append(row)

    async def push_event(self, event: dict, key: str | None = None) -> None:
        """往订阅了这个会话（默认主聊天）的订阅推一行事件。"""
        key = key or self.main_key
        self.chat_seq += 1
        line = {"type": "event", "seq": self.chat_seq, **event}
        data = (json.dumps(line, ensure_ascii=False) + "\n").encode()
        for stream_id, (vm, sub_key) in list(self.subs.items()):
            if sub_key != key:
                continue
            try:
                await self.send_frame(vm, self.ServiceFrame.body_chunk(stream_id, self.BodyChunk(data=data)))
            except Exception as exc:
                say(f"[vm] 推送事件失败：{type(exc).__name__}")

    async def fake_turn(self, user_id: str, user_text: str, delay: float = 0.3, key: str | None = None) -> None:
        """一轮假回复：思考中 → 用户消息 → 分几块流式回复 → 完成；同时记进历史。"""
        key = key or self.main_key
        reply_id = f"r-{user_id}"
        pieces = ["好的，", "这是假 Muse 的", "流式回复，", "第二句话在这里。"]
        if user_text:
            self.add_history(key, "user", user_id, user_text)
        self.add_history(key, "assistant", reply_id, "".join(pieces), parent=user_id)
        await asyncio.sleep(0.1)
        main = {"session_id": key, "is_thread": key != self.main_key}
        push = self.push_event

        async def send(event):
            await push(event, key)
        await send({"event": "agent.status", "payload": {**main, "activity_code": "thinking",
                                                                   "activity_text": "正在思考"}})
        if user_text:
            await send({"event": "message.user", "payload": {**main, "message_id": user_id,
                                                                       "role": "user", "content": user_text}})
        await send({"event": "delta.message_start", "payload": {
            **main, "message_id": reply_id, "reply_to_message_id": user_id, "role": "assistant"}})
        for piece in pieces:
            await asyncio.sleep(delay)
            await send({"event": "delta.text_append", "payload": {
                **main, "message_id": reply_id, "reply_to_message_id": user_id, "text": piece}})
        full = "".join(pieces)
        await send({"event": "delta.message_done", "payload": {
            **main, "message_id": reply_id, "reply_to_message_id": user_id, "content": full}})
        await send({"event": "message.assistant", "payload": {
            **main, "message_id": reply_id, "reply_to_message_id": user_id, "role": "assistant",
            "display_text": full}})
        await send({"event": "agent.status", "payload": {**main, "activity_code": "online"}})
        await send({"event": "task.status", "payload": {**main, "status": "completed"}})
        say(f"[vm] 假回复已推完（{reply_id}，{len(full)} 字符）")

    # ---- 命令 ------------------------------------------------------------------

    async def run_command(self, line: str) -> bool:
        """执行一条命令；返回 False 表示失败（--do 模式下计入退出码）。"""
        parts = line.strip().split(None, 2)
        if not parts:
            return True
        name = parts[0]
        if name == "sleep":
            await asyncio.sleep(float(parts[1]))
            return True
        if name == "wait-register":
            before = self.registrations
            timeout = float(parts[1]) if len(parts) > 1 else 60
            try:
                await asyncio.wait_for(self._wait(lambda: self.registrations > before), timeout)
            except asyncio.TimeoutError:
                say("[cmd] wait-register 超时")
                return False
            return True
        if name in ("expect-subscribe", "expect-unsubscribe"):
            # 按计数消费：每条 expect 等「比上一次 expect 时多一次」，事件先于命令发生也不会漏
            timeout = float(parts[1]) if len(parts) > 1 else 30
            attr = "subscribes" if name == "expect-subscribe" else "unsubscribes"
            consumed = self.expected.get(attr, 0)
            try:
                await asyncio.wait_for(self._wait(lambda: getattr(self, attr) > consumed), timeout)
            except asyncio.TimeoutError:
                say(f"[cmd] {name} 超时")
                return False
            self.expected[attr] = consumed + 1
            say(f"[cmd] {name} 完成")
            return True
        if name == "chat-event":
            try:
                event = json.loads(line.strip().split(None, 1)[1])
            except (IndexError, ValueError) as exc:
                say(f"[cmd] chat-event 需要一个 JSON 对象：{exc}")
                return False
            event.pop("type", None)
            await self.push_event(event)
            say(f"[cmd] 已推送事件（{len(self.subs)} 个订阅）")
            return True
        if name == "remote-turn":
            text = line.strip().split(None, 1)[1] if len(parts) > 1 else "手机上的一句话"
            self.turn_seq += 1
            await self.fake_turn(f"phone-{self.turn_seq}", text)
            return True
        if name == "expect-text":   # 等设备发来一条含这段文字的消息（看 /chat/stream 的 message）
            want = line.strip().split(None, 1)[1]
            try:
                await asyncio.wait_for(self._wait(lambda: any(want in t for t in self.texts_seen)), 60)
            except asyncio.TimeoutError:
                say(f"[cmd] 没等到设备发「{want}」")
                return False
            return True
        if name == "expect-request":
            path = parts[1]
            timeout = float(parts[2]) if len(parts) > 2 else 30
            try:
                await asyncio.wait_for(self._wait(lambda: path in self.requests_seen), timeout)
            except asyncio.TimeoutError:
                say(f"[cmd] 没等到设备请求 {path}")
                return False
            say(f"[cmd] 设备请求 {path} 已收到")
            return True
        try:
            await asyncio.wait_for(self.registered.wait(), 60)
        except asyncio.TimeoutError:
            say("[cmd] 没有已注册的设备")
            return False
        vm, ws = self.vm, self.ws
        if name == "unpair":
            await self.send_message(vm, {"type": "event", "event": "link.unpaired"})
            say("[cmd] 已发 link.unpaired")
            return True
        if name == "close":
            self.registered.clear()
            await ws.close()
            say("[cmd] 已断开连接")
            return True
        if name in ("invoke", "invoke-big"):
            if len(parts) < 2:
                say("[cmd] 用法：invoke <命令名> [JSON 参数]")
                return False
            if name == "invoke-big":
                params = {"text": "x" * int(parts[2])}
            else:
                try:
                    params = json.loads(parts[2]) if len(parts) > 2 else {}
                except ValueError as exc:
                    say(f"[cmd] 参数不是 JSON：{exc}")
                    return False
            self.invoke_seq += 1
            invoke_id = f"inv-{self.invoke_seq}"
            future = asyncio.get_running_loop().create_future()
            self.results[invoke_id] = future
            await self.send_message(vm, {"method": "link.invoke", "id": invoke_id, "command": parts[1],
                                         "params": params, "timeout_ms": 30000})
            try:
                result = await asyncio.wait_for(future, 35)
            except Exception as exc:
                self.results.pop(invoke_id, None)
                say(f"[cmd] {parts[1]} 没有结果：{type(exc).__name__}")
                return False
            text = json.dumps(result, ensure_ascii=False)
            say(f"[cmd] link.result: {text if len(text) <= 600 else text[:600] + '…（共 %d 字符）' % len(text)}")
            return True
        say(f"[cmd] 不认识的命令：{name}")
        return False

    async def _wait(self, condition) -> None:
        while not condition():
            self.request_event.clear()
            try:
                await asyncio.wait_for(self.request_event.wait(), 0.2)
            except asyncio.TimeoutError:
                pass


async def main_async(args, sdk) -> int:
    from websockets.asyncio.server import serve

    state = State(args)
    hub = Hub(sdk, state, args)
    api = http.server.ThreadingHTTPServer((args.host, args.api_port), make_api_handler(state))
    threading.Thread(target=api.serve_forever, daemon=True).start()
    async with serve(hub.handle, args.host, args.noise_port, process_request=hub.process_request,
                     compression=None, max_size=args.max_frame):
        shown = "<本机局域网 IP>" if args.host in ("0.0.0.0", "::") else args.host
        say(f"假 Muse 服务已启动（仅调试用，明文）：\n"
            f"  api_url    = http://{shown}:{args.api_port}\n"
            f"  noise_host = ws://{shown}:{args.noise_port}\n"
            f"  access_token  = {state.access}\n"
            f"  refresh_token = {state.refresh}\n"
            f"  vm_id = {state.vm_id}"
            + ("\n  （--stale-access：初始 access token 视为过期，设备须先刷新）" if args.stale_access else ""))
        ok = True
        for line in args.do:
            say(f"[do] {line}")
            if not await hub.run_command(line):
                ok = False
                break
        if args.do and args.exit_when_done:
            await asyncio.sleep(0.5)   # 让最后发出的帧送达
            api.shutdown()
            return 0 if ok and not hub.failed else 1
        loop = asyncio.get_running_loop()
        while True:
            line = await loop.run_in_executor(None, sys.stdin.readline)
            if not line:
                # 标准输入已关闭（后台运行）：继续提供服务，直到被杀掉。
                await asyncio.Event().wait()
            if line.strip() == "quit":
                break
            await hub.run_command(line)
        api.shutdown()
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description="假 Muse 服务（仅调试用）")
    parser.add_argument("--sdk", default=os.environ.get("MUSE_GADGET_SDK", DEFAULT_SDK),
                        help="muse-gadget-sdk 的路径")
    parser.add_argument("--host", default="127.0.0.1", help="监听地址；给设备用时设 0.0.0.0")
    parser.add_argument("--api-port", type=int, default=8780)
    parser.add_argument("--noise-port", type=int, default=8781)
    parser.add_argument("--access-token", default="fake-access-0")
    parser.add_argument("--refresh-token", default="fake-refresh-0")
    parser.add_argument("--vm-id", default="vm-fake")
    parser.add_argument("--vm-token", default="fake-vm-token")
    parser.add_argument("--stale-access", action="store_true",
                        help="初始 access token 视为过期：fetch_vms 回 401，直到设备刷新")
    parser.add_argument("--revoked", action="store_true", help="配对已失效：fetch_vms 和刷新都回 401")
    parser.add_argument("--reject-upgrades", type=int, default=0, metavar="N",
                        help="前 N 次 WebSocket 升级回 401")
    parser.add_argument("--reject-register", action="store_true", help="拒绝 link.register")
    parser.add_argument("--payload-wrap", action="store_true", help="刷新响应包在 payload 里")
    parser.add_argument("--fragment", action="store_true", help="把发给设备的每条 WebSocket 消息拆成两个分片")
    parser.add_argument("--print-register", action="store_true", help="打印完整的 link.register")
    parser.add_argument("--max-frame", type=int, default=1 << 20, metavar="BYTES",
                        help="设备发来的单条 WebSocket 消息上限；超过时以关闭码 1009（Message Too Big）断开，"
                             "用来检验设备上行分块（默认 1 MiB）")
    parser.add_argument("--tts-file", help="TTS 请求回这个 MP3 文件（默认回假字节）")
    parser.add_argument("--do", action="append", default=[], metavar="CMD",
                        help="启动后依次执行的命令（可重复）")
    parser.add_argument("--exit-when-done", action="store_true",
                        help="--do 的命令都执行完就退出；全部成功退出码为 0")
    args = parser.parse_args()
    sdk = import_sdk(args.sdk)
    try:
        sys.exit(asyncio.run(main_async(args, sdk)))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
