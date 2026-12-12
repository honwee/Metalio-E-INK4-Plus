#!/usr/bin/env python3
# muse_pair 主机自测：用 muse-gadget-sdk 自带的独立手机端（xplat/mg_link_setup/tests/phone.py）
# 驱动 sim_pair（muse_pair_core.c + 原样的配对核心），检查胶水层与 NimBLE 无关的逻辑：
# device_info 字段、广播字节、「设备已联网」的 Wi-Fi 步骤、token-only、确认/取消、落盘失败、
# 重新配对、事件与状态。token 全是合成的。
# SPDX-License-Identifier: Apache-2.0
import os
import sys
import unittest
from urllib.parse import unquote

SDK_ROOT = os.environ.get("MUSE_GADGET_SDK", "/Users/honwee/Metalio/work/muse-gadget-sdk")
sys.path.insert(0, os.path.join(SDK_ROOT, "xplat", "mg_link_setup", "tests"))
from phone import Phone, Sim, proof_key  # noqa: E402

SIM = os.environ["MUSE_PAIR_SIM"]
BENCH = os.environ.get("MUSE_PAIR_SIM_BENCH", "")
ACCESS = "A" * 403   # 真实 token 的量级（上游实测 403 B / 1396 B）
REFRESH = "R" * 1396
HOSTS = {"username": "someone@example.com", "api_url": "https://hatch-api.meta.ai",
         "api_url_v2": "https://api.muse.ai", "noise_host": "hatch.metaaivm.com"}
NET = {"ssid": "home net", "password": "pw 1234"}
SERVICE_LE = bytes.fromhex("7FDD3D1C38EA46CF8B46314ECF5F240C")[::-1]
# muse_pair_state_t
ADVERTISING, CONNECTED, PAIRING, AWAIT, CONFIRMED, PROVISIONED = 2, 3, 4, 5, 6, 7


def fields(line: str) -> dict:
    return {k: unquote(v) for k, v in (kv.split("=", 1) for kv in line.split("|")[1:])}


class Base(unittest.TestCase):
    exe = SIM
    args: tuple = ()

    def setUp(self):
        self.sim = Sim(self.exe, *self.args)

    def tearDown(self):
        self.sim.close()
        self.assertEqual(self.sim.problems, [])

    def phone(self, mtu=256) -> Phone:
        p = Phone(self.sim, mtu)
        p.connect()
        return p

    def status(self) -> dict:
        line = next(x for x in self.sim.cmd("status") if x.startswith("S "))
        return dict(kv.split("=", 1) for kv in line[2:].split())

    def state(self) -> int:
        return int(self.status()["state"])

    def adv(self) -> tuple:
        out = self.sim.cmd("adv")
        get = lambda tag: bytes.fromhex(next(x for x in out if x.startswith(tag + " "))[2:])
        return get("A"), get("B"), get("G")

    def commits(self) -> list:
        return [fields(x) for x in self.sim.lines if x.startswith("C|")]

    def to_prompt(self, p: Phone):
        """hello -> pairing_ready -> client_finished -> confirm_required，确认界面已出现。"""
        p.write(p.hello())
        p.accept_ready(p.recv())
        self.assertEqual(self.state(), PAIRING)
        p.write(p.seal({"action": "pairing_client_finished"}))
        self.assertEqual(p.status(), {"type": "status", "status": "confirm_required"})
        p.poll()
        self.assertIn("confirm_request none", self.sim.events)
        self.assertEqual(self.state(), AWAIT)

    def pair(self, p: Phone) -> dict:
        self.to_prompt(p)
        self.sim.cmd("confirm")
        p.poll()
        st = p.status()
        self.assertEqual(st["status"], "pairing_confirmed")
        self.assertIn("confirmed none", self.sim.events)
        self.assertEqual(self.state(), CONFIRMED)
        return st


class DeviceInfo(Base):
    def test_fields(self):
        p = self.phone()
        info = p.get_device_info()
        self.assertEqual(info["node_id"], "gadget-000001")
        self.assertEqual(info["model"], "hatch_link")
        self.assertEqual(info["pairing_policy"], "confirm_press")
        self.assertEqual(info["pairing_protocol"], 5)
        self.assertEqual(info["wifi"], "optional")
        self.assertEqual(info["wifi_auth"], ["open", "owe", "psk", "sae"])
        self.assertNotIn("mgcommands", info)   # 不提供 musegadgets 服务
        self.assertEqual(info["version"], "9.9.9-host")
        self.assertEqual(info["mac"], "02:00:00:00:00:01")
        self.assertEqual(self.sim.events, ["connected none"])
        self.assertEqual(self.state(), CONNECTED)


class Advertising(Base):
    def test_wifi_device_flags_and_name(self):
        adv, rsp, ref = self.adv()
        self.assertEqual(adv, bytes([2, 1, 6, 0x11, 7]) + SERVICE_LE + bytes([4, 0xFF, 0xFF, 0xFF, 0x00]))
        self.assertEqual(len(adv), 26)
        self.assertEqual(adv[:-1], ref[:-1])     # 除标志字节外与上游 mgls_adv_build() 一致
        self.assertEqual(ref[-1], 0x02)
        self.assertEqual(rsp, bytes([18, 9]) + b"MuseGadget-000001")
        st = self.status()
        self.assertEqual((st["name"], st["node"], st["set_up"]), ("MuseGadget-000001", "gadget-000001", "0"))
        # 配对成功后标志变 0x01
        p = self.phone()
        self.pair(p)
        self.assertEqual(p.provision(ACCESS, REFRESH)["status"], "auth_ok")
        self.assertEqual(self.adv()[0][-1], 0x01)
        # 解除配对后回到 0x00（新会话：已消耗的会话不再接受命令）
        self.sim.cmd("disconnect")
        p = self.phone()
        self.pair(p)
        p.write(p.seal({"action": "unpair"}))
        self.assertEqual(p.status()["status"], "unpaired")
        self.assertIn("unpaired none", self.sim.events)
        self.assertEqual(self.adv()[0][-1], 0x00)


class AdvertisingGadget(Base):
    args = ("--adv", "gadget", "--name-style", "plain", "--addr", "1c2904d7dff0")

    def test_gadget_flags_equal_upstream(self):
        adv, rsp, ref = self.adv()
        self.assertEqual(adv, ref)               # ble_gadget 模式与上游 mgls_adv_build() 逐字节相同
        self.assertEqual(adv[-1], 0x02)
        self.assertEqual(rsp[2:], b"MuseGadgetD7DFF0")
        self.assertEqual(self.status()["node"], "gadget-d7dff0")
        self.sim.cmd("setup 1")
        # set_up 只在 init、配对成功、解除配对时更新：宿主中途改存储不影响广播缓存
        self.assertEqual(self.adv()[0][-1], 0x02)


class AdvertisingSetUp(Base):
    args = ("--adv", "gadget", "--setup", "1", "--name", "Muse-Ink")

    def test_set_up_at_start(self):
        adv, rsp, ref = self.adv()
        self.assertEqual(adv, ref)
        self.assertEqual(adv[-1], 0x03)
        self.assertEqual(rsp, bytes([9, 9]) + b"Muse-Ink")


class Setup(Base):
    def test_with_network_online(self):
        p = self.phone()
        self.pair(p)
        extra = dict(HOSTS, **NET, preferred_vm_id="vm-123", auth="psk")
        self.assertEqual(p.provision(ACCESS, REFRESH, extra)["status"], "wifi_connecting")
        p.poll()
        self.assertEqual(p.status()["status"], "wifi_connected")
        p.poll()
        self.assertEqual(p.status(), {"type": "status", "status": "auth_ok"})
        p.poll()
        c = self.commits()
        self.assertEqual(len(c), 1)
        self.assertEqual(c[0]["access"], ACCESS)
        self.assertEqual(c[0]["refresh"], REFRESH)
        self.assertEqual(c[0]["node"], "gadget-000001")
        self.assertEqual(c[0]["vm"], "vm-123")
        self.assertEqual(c[0]["api_url_v2"], "https://api.muse.ai")
        self.assertEqual(c[0]["api_url"], "https://hatch-api.meta.ai")
        self.assertEqual(c[0]["noise_host"], "hatch.metaaivm.com")
        self.assertEqual(c[0]["username"], "someone@example.com")
        self.assertEqual(c[0]["wifi_skipped"], "0")
        self.assertEqual(bytes.fromhex(c[0]["k"]), proof_key(ACCESS, "gadget-000001"))
        # 手机发来的网络不出现在任何输出里（日志、commit）
        joined = "\n".join(self.sim.lines)
        self.assertNotIn("home net", joined)
        self.assertNotIn("pw 1234", joined)
        self.assertNotIn(ACCESS, "\n".join(self.sim.logs))
        self.assertNotIn(REFRESH, "\n".join(self.sim.logs))
        ev = self.sim.events
        self.assertEqual(ev, ["connected none", "confirm_request none", "confirmed none", "no_sdk_token none",
                              "provisioned none", "complete none"])
        self.assertEqual(self.state(), PROVISIONED)
        self.sim.cmd("disconnect")
        self.assertEqual(self.sim.events[-1], "disconnected none")   # 成功的会话断开时不报 session_ended
        self.assertEqual(self.state(), ADVERTISING)

    def test_with_network_offline_then_retry(self):
        self.sim.cmd("online 0")
        p = self.phone()
        self.pair(p)
        self.assertEqual(p.provision(ACCESS, REFRESH, NET)["status"], "wifi_connecting")
        p.poll()
        self.assertEqual(p.status(), {"type": "status", "status": "wifi_failed", "reason": "timeout"})
        self.assertIn("failed offline", self.sim.events)
        self.assertEqual(self.commits(), [])
        self.assertEqual(self.status()["fail"], "4")
        # 会话还在：设备联网后手机重试成功
        self.sim.cmd("online 1")
        p.poll()
        self.assertEqual(p.provision(ACCESS, REFRESH, NET)["status"], "wifi_connecting")
        p.poll()
        self.assertEqual(p.status()["status"], "wifi_connected")
        p.poll()
        self.assertEqual(p.status()["status"], "auth_ok")
        self.assertEqual(len(self.commits()), 1)

    def test_token_only_even_offline(self):
        self.sim.cmd("online 0")
        p = self.phone()
        self.pair(p)
        self.assertEqual(p.provision(ACCESS, REFRESH, HOSTS), {"type": "status", "status": "auth_ok"})
        c = self.commits()[0]
        self.assertEqual(c["wifi_skipped"], "1")
        self.assertEqual(c["api_url_v2"], "https://api.muse.ai")
        self.assertNotIn("vm", c)                # 没带 preferred_vm_id：NULL（宿主清掉已存的）

    def test_bare_token_only_like_bench_client(self):
        """esp32/tools/mg_ble_client.py setup 发的 provision_v2：只有两个 token。"""
        p = self.phone(mtu=183)
        self.pair(p)
        self.assertEqual(p.provision("fake-access-0", "fake-refresh-0")["status"], "auth_ok")
        c = self.commits()[0]
        self.assertEqual((c["access"], c["refresh"]), ("fake-access-0", "fake-refresh-0"))
        for key in ("api_url_v2", "api_url", "noise_host", "username", "vm"):
            self.assertNotIn(key, c)

    def test_other_host_refused(self):
        p = self.phone()
        self.pair(p)
        st = p.provision(ACCESS, REFRESH, dict(HOSTS, api_url_v2="http://192.168.1.2:8780"))
        self.assertEqual(st["status"], "error_invalid_host")
        self.assertEqual(self.commits(), [])

    def test_commit_failure(self):
        self.sim.cmd("commitfail 1")
        p = self.phone()
        self.pair(p)
        self.assertEqual(p.provision(ACCESS, REFRESH)["status"], "error_storage")
        self.assertIn("failed storage", self.sim.events)
        self.assertNotIn("provisioned none", self.sim.events)
        self.assertEqual(self.adv()[0][-1], 0x00)
        # 同一会话重试：这次落盘成功
        self.assertEqual(p.provision(ACCESS, REFRESH)["status"], "auth_ok")
        self.assertIn("provisioned none", self.sim.events)

    def test_complete_waits_for_auth_ok_to_leave(self):
        p = self.phone()
        self.pair(p)
        self.sim.cmd("again 3")                  # 协议栈暂时没有缓冲：auth_ok 还没发出去
        p.write(p.seal({"action": "provision_v2", "access_token": ACCESS, "refresh_token": REFRESH,
                        "token_type": "device"}), poll=False)
        p.poll()
        self.assertIn("provisioned none", self.sim.events)
        self.assertNotIn("complete none", self.sim.events)
        for _ in range(4):
            p.poll()
        self.assertIn("complete none", self.sim.events)
        self.assertEqual(p.status()["status"], "auth_ok")


class Scan(Base):
    def scan(self, p) -> dict:
        p.write(p.seal({"action": "wifi_scan"}))
        return p.status()

    def test_current_connection(self):
        p = self.phone()
        self.pair(p)
        self.assertEqual(self.scan(p), {"type": "wifi_scan_result", "networks": [
            {"ssid": "Current connection", "rssi": -40, "secure": False}]})
        self.sim.cmd("netname " + "办公室 Wi-Fi".encode().hex())
        self.assertEqual(self.scan(p)["networks"], [{"ssid": "办公室 Wi-Fi", "rssi": -40, "secure": False}])
        self.sim.cmd("netname " + (b"x" * 40).hex())     # 超过 32 字节：退回默认名
        self.assertEqual(self.scan(p)["networks"][0]["ssid"], "Current connection")
        self.sim.cmd("online 0")
        self.assertEqual(self.scan(p), {"type": "wifi_scan_result", "networks": []})

    def test_before_confirm_refused(self):
        p = self.phone()
        self.to_prompt(p)
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.status()["status"], "error_pairing_confirm_required")


class Confirm(Base):
    def test_dismiss(self):
        p = self.phone()
        self.to_prompt(p)
        self.sim.cmd("dismiss")
        p.poll()
        self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
        self.assertIn("failed dismissed", self.sim.events)
        p.poll(600)
        self.assertEqual(self.sim.disconnects, 1)
        self.assertEqual(self.sim.events[-1], "disconnected none")
        self.assertEqual(self.state(), ADVERTISING)

    def test_confirm_before_prompt_does_nothing(self):
        p = self.phone()
        p.write(p.hello())
        p.accept_ready(p.recv())
        self.sim.cmd("confirm")                  # 确认界面还没出现
        p.poll()
        p.write(p.seal({"action": "pairing_client_finished"}))
        self.assertEqual(p.status()["status"], "confirm_required")
        p.poll()
        self.assertEqual(self.state(), AWAIT)    # 之前的确认没有被记住
        self.assertNotIn("confirmed none", self.sim.events)

    def test_no_provision_times_out(self):
        p = self.phone()
        self.pair(p)
        p.poll(120_000 + 10)
        self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
        self.assertIn("failed timeout", self.sim.events)

    def test_disconnect_at_prompt_ends_session(self):
        p = self.phone()
        self.to_prompt(p)
        self.sim.cmd("disconnect")
        self.assertEqual(self.sim.events[-2:], ["session_ended none", "disconnected none"])
        self.assertEqual(self.state(), ADVERTISING)

    def test_sdk_token(self):
        p = self.phone()
        self.assertNotIn("sdk_token", self.pair(p))
        self.assertIn("no_sdk_token none", self.sim.events)
        self.sim.cmd("disconnect")
        self.sim.cmd("sdk mgst_" + "T" * 43)
        p = self.phone()
        self.assertEqual(self.pair(p)["sdk_token"], "mgst_" + "T" * 43)
        self.assertNotIn("mgst_", "\n".join(self.sim.logs))

    def test_release_build_has_no_simulated_press(self):
        p = self.phone()
        self.to_prompt(p)
        self.sim.cmd("simpress")
        p.poll()
        self.assertEqual(self.state(), AWAIT)


class Resetup(Base):
    args = ("--setup", "1")

    def test_resetup_needs_confirm_and_replaces(self):
        p = self.phone()
        self.pair(p)                             # 屏幕确认（mgls_confirm_gesture）可以确认重新配对
        self.assertEqual(p.provision(ACCESS, REFRESH)["status"], "auth_ok")
        self.assertEqual(len(self.commits()), 1)

    def test_prompt_rate_after_dismiss(self):
        p = self.phone()
        self.to_prompt(p)
        self.sim.cmd("dismiss")
        p.poll()
        self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
        # 同一连接上 10 秒内再来的 hello 不再弹确认（may_prompt）
        p2 = Phone(self.sim, 256, t0=p.t)
        p2.write(p2.hello())
        self.assertEqual(p2.recv(), "error_operation_in_progress")


@unittest.skipUnless(BENCH, "no bench build")
class Bench(Base):
    exe = BENCH

    def test_simulated_press_confirms(self):
        p = self.phone()
        self.to_prompt(p)
        self.sim.cmd("simpress")
        p.poll()
        self.assertEqual(p.status()["status"], "pairing_confirmed")


if __name__ == "__main__":
    unittest.main(verbosity=1)
