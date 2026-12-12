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
  expect-request <路径> [秒]      等设备主动发来一个该路径的请求（如 /chat/stream）
  wait-register [秒]              等下一次 link.register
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
        from musegadget.noise.envelope import ServiceType
        from test_link_client import FakeVm
    except ImportError as exc:
        sys.exit(f"缺少依赖（{exc}）。请用：uv run --with cryptography --with websockets "
                 "--with pytest tools/muse/fake_vm.py …")
    return FakeVm, ServiceFrame, ApplicationResponse, ServiceType, encode_message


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


class Hub:
    """当前会话与命令执行。"""

    def __init__(self, sdk, state: State, args) -> None:
        self.FakeVm, self.ServiceFrame, self.ApplicationResponse, self.ServiceType, self.encode_message = sdk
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
        vm = self.FakeVm(Fragmenting(ws) if self.args.fragment else ws)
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
                    say(f"[vm] 设备取消了 stream {frame.stream_id}")
        except Exception as exc:
            say(f"[vm] 连接结束：{type(exc).__name__}")
        finally:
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
        if request.path == "/chat/stream" and request.verb == "POST":
            try:
                text = json.loads(bytes(body)).get("message")
            except Exception:
                text = None
            say(f"       message={text!r}")
            status, reply = 200, {"ok": True, "message_id": f"fake-msg-{len(self.requests_seen) + 1}"}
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
                     compression=None, max_size=1 << 20):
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
