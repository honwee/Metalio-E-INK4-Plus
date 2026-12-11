#!/usr/bin/env python3
"""在 macOS/Linux 上构建 ELF 应用（build_app.ps1 的等价移植，另生成本地安装用 manifest.json）。

用法（先激活 ESP-IDF 6.1 环境）:
  build_elf_app.py <应用目录> [--target esp32s31|esp32s3] [--out DIR]
                   [--version 0.1.0] [--name 显示名] [--install [SD卷路径]]

产物: <out>/<应用名>.elf 与 <out>/manifest.json（本地安装清单，size/sha256 每次重新计算）。
--install 会把这两个文件复制到 SD 的 metalio/e-ink/apps/<应用名>/（设备需处于虚拟 U 盘模式）。
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ARCH = {
    "esp32s31": ("riscv32-esp-elf-", ["-mabi=ilp32f",
                 "-march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv"], "470"),
    "esp32s3": ("xtensa-esp32s3-elf-", ["-mlongcalls", "-mtext-section-literals"], "397"),
}
COMMON_FLAGS = ["-nostdlib", "-nostartfiles", "-ffreestanding", "-fPIC", "-shared",
                "-fdata-sections", "-ffunction-sections",
                "-Wl,--gc-sections,-e,app_main,--strip-all", "-fvisibility=hidden", "-Os"]


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], check=True, **kw)


def find_sd():
    for vol in sorted(Path("/Volumes").glob("*")):
        if (vol / "metalio" / "e-ink").is_dir():
            return vol
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("app_dir", type=Path)
    ap.add_argument("--target", choices=ARCH, default="esp32s31")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--repo", type=Path, default=Path(os.environ.get(
        "METALIO_REPO", Path(__file__).resolve().parents[2])))
    ap.add_argument("--version", default="0.1.0")
    ap.add_argument("--name", help="中文显示名，默认用目录名")
    ap.add_argument("--name-en", help="英文显示名，默认用目录名")
    ap.add_argument("--description", default="Local build")
    ap.add_argument("--install", nargs="?", const="auto", help="复制到 SD 卡（可指定卷路径）")
    args = ap.parse_args()

    app = args.app_dir.resolve()
    name = app.name
    if not re.fullmatch(r"[a-z][a-z0-9_-]{0,47}", name):
        sys.exit(f"应用目录名即 appId，须小写字母开头且仅含小写字母/数字/_/-: {name}")
    if not re.fullmatch(r"(0|[1-9]\d{0,5})(\.(0|[1-9]\d{0,5})){2}", args.version):
        sys.exit("版本须为 主.次.修订 三段非负整数")
    prefix, arch_flags, model = ARCH[args.target]
    sdk = args.repo / "main/business/app_store"
    common = args.repo / "tools/elf_app/common"
    if not (sdk / "app_api.h").is_file():
        sys.exit(f"找不到 {sdk}/app_api.h，用 --repo 或 METALIO_REPO 指定固件仓库")
    gcc = shutil.which(prefix + "gcc")
    if not gcc:
        sys.exit(f"PATH 中没有 {prefix}gcc，先激活 ESP-IDF 环境")

    source = app / f"{name}.c"
    variant = app / f"{name}_397.c"
    if args.target == "esp32s3" and variant.is_file():
        source = variant
    if not source.is_file():
        sys.exit(f"缺少主源文件 {source}（脚本只编译 <目录名>.c）")

    out = (args.out or app / "build" / model).resolve()
    out.mkdir(parents=True, exist_ok=True)
    elf = out / f"{name}.elf"

    prepare = app / "build_content.py"
    if prepare.is_file():
        run([sys.executable, prepare], cwd=app, env={**os.environ, "XZ_APP_TARGET": args.target})
    if not (app / "icon.pbm").is_file():
        sys.exit("缺少 icon.pbm（128x128 二进制 PBM/P4），可先复制 tools/elf_app/calculator/icon.pbm")

    extra_src, extra_link = [], []
    if args.target == "esp32s3":
        extra_src, extra_link = [common / "rodata_align.c"], ["-Wl,--undefined=xz_rodata_align"]
    run([gcc, *arch_flags, *COMMON_FLAGS, *extra_link, f"-I{sdk}", f"-I{common}",
         source, *extra_src, "-o", elf])

    # 只允许宿主登记过的运行时导入
    allowed = set(re.findall(r"^XZ_APP_RUNTIME_MATH\((\w+),",
                             (sdk / "app_runtime_math.def").read_text(encoding="utf-8"), re.M))
    syms = run([shutil.which(prefix + "readelf"), "--dyn-syms", "--wide", elf],
               capture_output=True, text=True).stdout
    bad = sorted({m.group(1) for m in re.finditer(r"\bUND\s+(\S+)\s*$", syms, re.M)} - allowed)
    if bad:
        elf.unlink()
        sys.exit("存在未登记的运行时导入（不能用 libc/IDF/LVGL 符号，自行实现或改写代码）: " + ", ".join(bad))

    objcopy = shutil.which(prefix + "objcopy")
    with tempfile.TemporaryDirectory() as tmp:
        icon = Path(tmp) / "icon.bin"
        run([sys.executable, args.repo / "tools/elf_app/build_icon.py", app / "icon.pbm", icon])
        run([objcopy, "--add-section", f".xz.app.icon={icon}",
             "--set-section-flags", ".xz.app.icon=readonly,contents", elf])
    assets = app / "assets.bin"
    if assets.is_file():
        run([objcopy, "--add-section", f".xz.app.assets={assets}",
             "--set-section-flags", ".xz.app.assets=readonly,contents", elf])

    data = elf.read_bytes()
    manifest = {
        "id": hashlib.md5(name.encode()).hexdigest(),
        "appId": name,
        "name": args.name or name,
        "nameEn": args.name_en or name,
        "description": args.description,
        "descriptionEn": args.description,
        "installedName": name,
        "version": args.version,
        "target": args.target,
        "abiVersion": 1,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    (out / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"[elf] {elf}  {len(data)} bytes  sha256={manifest['sha256'][:16]}…")

    if args.install:
        sd = find_sd() if args.install == "auto" else Path(args.install)
        if not sd or not (sd / "metalio/e-ink").is_dir():
            sys.exit("没找到含 metalio/e-ink 的 SD 卷：设备上先开启虚拟 U 盘，或显式给出卷路径")
        dest = sd / "metalio/e-ink/apps" / name
        dest.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(elf, dest / elf.name)
        shutil.copyfile(out / "manifest.json", dest / "manifest.json")
        print(f"[elf] 已安装到 {dest}；请在 Finder 安全弹出后再在设备上关闭 U 盘")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as e:
        sys.exit(e.returncode)
