#!/usr/bin/env python3
"""独立于固件 C++ 实现的 PDU 生成器，用来产生单测里的期望值（交叉验证）。
运行：python3 tools/tests/sms/gen_vectors.py"""
import calendar

GSM = ("@£$¥èéùìòÇ\nØø\rÅåΔ_ΦΓΛΩΠΨΣΘΞ\x1bÆæßÉ !\"#¤%&'()*+,-./0123456789:;<=>?"
       "¡ABCDEFGHIJKLMNOPQRSTUVWXYZÄÖÑÜ§¿abcdefghijklmnopqrstuvwxyzäöñüà")
EXT = {"\f": 0x0A, "^": 0x14, "{": 0x28, "}": 0x29, "\\": 0x2F, "[": 0x3C, "~": 0x3D, "]": 0x3E, "|": 0x40, "€": 0x65}
assert len(GSM) == 128


def septets(text):
    out = []
    for ch in text:
        if ch in EXT:
            out += [0x1B, EXT[ch]]
        else:
            out.append(GSM.index(ch))
    return out


def pack(sep, start_bit=0, prefix=b""):
    bits = start_bit + 7 * len(sep)
    buf = bytearray(prefix) + bytearray((bits + 7) // 8 - len(prefix))
    acc = int.from_bytes(bytes(buf), "little")
    for i, s in enumerate(sep):
        acc |= s << (start_bit + 7 * i)
    return acc.to_bytes(len(buf), "little")


def bcd_addr(number):
    intl = number.startswith("+")
    d = number.lstrip("+")
    s = d + ("F" if len(d) % 2 else "")
    sw = "".join(s[i + 1] + s[i] for i in range(0, len(s), 2))
    return f"{len(d):02X}{'91' if intl else '81'}{sw}"


def scts(y, mo, d, h, mi, s, tzq):
    def sw(v):
        t = f"{v:02d}"
        return t[1] + t[0]
    tz = f"{abs(tzq):02d}"
    tzb = int(tz[1] + tz[0], 16) | (0x08 if tzq < 0 else 0)
    return sw(y % 100) + sw(mo) + sw(d) + sw(h) + sw(mi) + sw(s) + f"{tzb:02X}"


def deliver(oa_field, dcs, ts, ud_hex, udl, udhi=False, smsc="07914477790706520"[:0]):
    first = 0x04 | (0x40 if udhi else 0)
    return "00" + f"{first:02X}" + oa_field + "00" + f"{dcs:02X}" + ts + f"{udl:02X}" + ud_hex


def alnum_oa(name):
    sep = septets(name)
    packed = pack(sep)
    return f"{len(packed) * 2:02X}D0" + packed.hex().upper()


def gsm_ud(text, udh=b""):
    sep = septets(text)
    if udh:
        hs = (len(udh) * 8 + 6) // 7
        data = pack(sep, hs * 7, udh)
        return data.hex().upper(), hs + len(sep)
    data = pack(sep)
    return data.hex().upper(), len(sep)


def ucs2_ud(text, udh=b""):
    data = udh + text.encode("utf-16-be")
    return data.hex().upper(), len(data)


TS = scts(24, 5, 6, 7, 8, 9, 4)   # 2024-05-06 07:08:09 +01:00
print("ts_epoch", calendar.timegm((2024, 5, 6, 6, 8, 9)))
print("dreamfabric_epoch", calendar.timegm((1999, 3, 29, 13, 16, 59)))

ud, n = ucs2_ud("你好，世界")
print("ucs2_cn", deliver(bcd_addr("+8613800138000"), 0x08, TS, ud, n))

ud, n = gsm_ud("Your balance is £5.00 [EUR €]")
print("alnum_gsm", deliver(alnum_oa("CTExcel"), 0x00, TS, ud, n))

ud, n = gsm_ud("Hi from UK")
print("uk_gsm", deliver(bcd_addr("+447700900123"), 0x00, TS, ud, n))

parts = ["A" * 153, "B" * 153, "tail-3"]
for i, p in enumerate(parts, 1):
    ud, n = gsm_ud(p, bytes([5, 0, 3, 0x42, 3, i]))
    print(f"concat8_{i}", deliver(alnum_oa("CTExcel"), 0x00, TS, ud, n, udhi=True))

parts = ["第一段内容", "第二段", "第三段完"]
for i, p in enumerate(parts, 1):
    ud, n = ucs2_ud(p, bytes([6, 8, 4, 0x12, 0x34, 3, i]))
    print(f"concat16_{i}", deliver(bcd_addr("+8613800138000"), 0x08, TS, ud, n, udhi=True))

# SMS-SUBMIT 期望值（VP=AA，MR=00，默认 SMSC）
def submit(number, ud, udl, dcs, udhi=False):
    first = 0x11 | (0x40 if udhi else 0)
    t = f"{first:02X}00" + bcd_addr(number) + "00" + f"{dcs:02X}" + "AA" + f"{udl:02X}" + ud
    return "00" + t, len(t) // 2

ud, n = ucs2_ud("你好")
print("submit_ucs2_cn", *submit("+8613800138000", ud, n, 0x08))
ud, n = gsm_ud("hello")
print("submit_uk", *submit("+447700900123", ud, n, 0x00))
text = "x" * 160 + "yz"
p1, p2 = text[:153], text[153:]
for i, p in enumerate([p1, p2], 1):
    ud, n = gsm_ud(p, bytes([5, 0, 3, 0x7F, 2, i]))
    print(f"submit_long_{i}", *submit("+447700900123", ud, n, 0x00, True))
