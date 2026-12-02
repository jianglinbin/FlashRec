#!/usr/bin/env python3
"""下载并解包 GStreamer MSVC SDK（devel MSI，含运行时 DLL + 插件 + 头文件）。

背景（d560）：播放内核换成 GStreamer 后，Windows CI 与全新开发机必须能一条命令拿到
SDK —— 以前是手工装 MSI、再从 PFiles64 里拷出来，构建不可复现、CI 直接缺 SDK 配置失败。
devel MSI 只带头文件与 import lib，运行时 DLL 与插件在 runtime MSI 里 —— 两个包都解到
同一个 TARGETDIR，合起来才是完整 SDK（只装 devel 会缺 gstreamer-1.0-0.dll，实测）。

用法：
  python tools/fetch_gst.py                       # 落到 third_party/gstreamer/msvc_x86_64
  python tools/fetch_gst.py --check               # 只检查是否已就位
  python tools/fetch_gst.py --version 1.26.11 --dest third_party/gstreamer

布局约定：<dest>/1.0/msvc_x86_64/{bin,lib,include}，正好是 cmake/gstreamer.cmake 的
GST_ROOT 候选路径（third_party/gstreamer/1.0/msvc_x86_64），CI 不必再传 -DGST_ROOT。
解包用 msiexec /a（管理安装，不需要管理员权限，也不写注册表/系统目录）。
"""

import argparse
import os
import shutil
import subprocess
import sys
import urllib.request

# d630：CI/Windows 控制台默认 cp1252，中文日志会 UnicodeEncodeError（v0.7.0 CI 实测）。
#   统一把标准输出改成 UTF-8 + replace，脚本在任何 locale 下都不会因打印而崩。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

URL_RUNTIME = ("https://gstreamer.freedesktop.org/data/pkg/windows/{ver}/msvc/"
               "gstreamer-1.0-msvc-x86_64-{ver}.msi")
URL_DEVEL = ("https://gstreamer.freedesktop.org/data/pkg/windows/{ver}/msvc/"
             "gstreamer-1.0-devel-msvc-x86_64-{ver}.msi")
DEFAULT_VER = "1.26.11"


def log(msg):
    print(f"[gst] {msg}", flush=True)


def sdk_ok(root):
    """SDK 是否可用：头 + 核心 DLL + 至少一个插件。"""
    checks = [
        os.path.join(root, "include", "gstreamer-1.0", "gst", "gst.h"),
        os.path.join(root, "bin", "gstreamer-1.0-0.dll"),
        os.path.join(root, "lib", "gstreamer-1.0", "gstcoreelements.dll"),
    ]
    return all(os.path.exists(p) for p in checks)


def download(url, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = dst + ".part"
    log(f"下载 {url}")
    with urllib.request.urlopen(url, timeout=120) as r, open(tmp, "wb") as f:
        total = int(r.headers.get("Content-Length") or 0)
        done = 0
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            done += len(chunk)
            if total and done % (32 << 20) < (1 << 20):
                log(f"  {done / 1048576:.0f}/{total / 1048576:.0f} MB")
    if total and os.path.getsize(tmp) != total:
        os.remove(tmp)
        raise RuntimeError(f"下载不完整：{os.path.getsize(tmp)}/{total}")
    os.replace(tmp, dst)
    log(f"下载完成 {os.path.getsize(dst) / 1048576:.0f} MB")


def extract(msi, work):
    """msiexec /a <msi> /qn TARGETDIR=<work>，返回 msvc_x86_64 目录。"""
    os.makedirs(work, exist_ok=True)
    log("解包（msiexec /a，管理安装，不需要管理员权限）")
    cmd = ["msiexec", "/a", os.path.abspath(msi), "/qn", f"TARGETDIR={os.path.abspath(work)}"]
    r = subprocess.run(cmd)
    if r.returncode != 0:
        raise RuntimeError(f"msiexec 返回 {r.returncode}")
    for dirpath, _dirnames, _files in os.walk(work):
        if os.path.basename(dirpath) == "msvc_x86_64" and os.path.isdir(os.path.join(dirpath, "bin")):
            return dirpath
    raise RuntimeError("解包后找不到 PFiles64/gstreamer/1.0/msvc_x86_64")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", default=DEFAULT_VER)
    ap.add_argument("--dest", default="third_party/gstreamer")
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    root = os.path.abspath(os.path.join(args.dest, "1.0", "msvc_x86_64"))
    if args.check:
        log(("已就位 " if sdk_ok(root) else "缺失 ") + root)
        return 0 if sdk_ok(root) else 1

    if os.name != "nt":
        # Linux 用系统包（apt: libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev ...）
        log("非 Windows：跳过 MSVC SDK（Linux 走系统 GStreamer）")
        return 0

    if sdk_ok(root):
        log(f"[skip] SDK 已就位 {root}")
        return 0

    # 两个包必须都装进同一个 TARGETDIR：runtime = bin/ 全部 DLL + lib/gstreamer-1.0 插件，
    # devel = 头文件 + import lib。只装 devel 会缺 gstreamer-1.0-0.dll 与插件（实测）。
    work = os.path.join(os.path.abspath(args.dest), "_unpack")
    shutil.rmtree(work, ignore_errors=True)
    # ★d642：机器级 MSI 缓存（~/.cache/flashrec-gst）。自托管 runner 的 HOME 固定，
    #   同机多次任务免去 freedesktop.org 的大包下载（国内链路慢且易挂死）。
    machine_cache = os.path.join(os.path.expanduser("~"), ".cache", "flashrec-gst")
    found = ""
    for name, url in (("runtime", URL_RUNTIME), ("devel", URL_DEVEL)):
        msi = os.path.join(os.path.abspath(args.dest), "_msi", f"{name}-{args.version}.msi")
        cached = os.path.join(machine_cache, f"{name}-{args.version}.msi")
        if os.path.exists(msi):
            log(f"[skip] MSI 已缓存 {msi}")
        elif os.path.exists(cached):
            log(f"[cache] 机器级缓存命中 {cached}")
            os.makedirs(os.path.dirname(msi), exist_ok=True)
            shutil.copyfile(cached, msi)
        else:
            download(url.format(ver=args.version), msi)
        found = extract(msi, work)

    shutil.rmtree(root, ignore_errors=True)
    os.makedirs(os.path.dirname(root), exist_ok=True)
    shutil.move(found, root)
    shutil.rmtree(work, ignore_errors=True)
    log(f"SDK 就位 {root}")
    return 0 if sdk_ok(root) else 1


if __name__ == "__main__":
    sys.exit(main())
