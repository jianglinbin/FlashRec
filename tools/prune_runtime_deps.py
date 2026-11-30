#!/usr/bin/env python3
"""按 PE 依赖闭包裁剪暂存目录里的 DLL（Windows 打包用）。

背景：GStreamer 官方 MSVC SDK 的 bin/ 有 150MB+ 的 DLL（全量 ffmpeg 编解码器、
cairo、bz2、dav1d……），而我们只用到其中一部分。把整目录塞进发布包，包体积
会从预期的 +50MB 涨到 +150MB。这里用 dumpbin /dependents 从 exe 出发做闭包，
只保留真正会被加载的 DLL。

规则：
  * 种子 = 命令行给的 exe/dll（默认 flashrec.exe、flashrec_swap.exe）
  * 只处理暂存目录**根层**的 *.dll；子目录（lib/gstreamer-1.0 插件）不动
  * 依赖名在暂存根里找不到 ⇒ 视为系统 DLL（kernel32/ucrt/...），不追
  * 未被闭包覆盖的根层 DLL 删除，并打印清单与省下的体积

用法：
  python tools/prune_runtime_deps.py --root dist/.winpkg/FlashRec-x-win64 \
      --dumpbin "C:/.../dumpbin.exe" [--seed flashrec.exe] [--dry-run]
"""

import argparse
import os
import re
import subprocess
import sys

# dumpbin /dependents 的输出里，依赖行形如：
#     "    KERNEL32.dll"
# 头部 "Image has the following dependencies:" 之后才是列表，到空行结束。
_DEP_RE = re.compile(r"^\s{2,}([A-Za-z0-9_.\-]+\.dll)\s*$", re.IGNORECASE)


def dependents(dumpbin, path):
    """返回 PE 的依赖名列表（含 delay-load 段）。

    dumpbin 有**两段**依赖表：普通的 "Image has the following dependencies:" 和
    "Image has the following delay load dependencies:"。只读第一段会漏掉 openssl /
    libsoup 这类被延迟加载的库 —— 打包时被当垃圾删掉，运行期直接 "找不到模块"。
    所以这里把任何 "... dependencies:" 段都收进来，遇到 "Summary" 收尾。
    """
    try:
        out = subprocess.run(
            [dumpbin, "/nologo", "/dependents", path],
            capture_output=True, text=True, errors="replace", timeout=120,
        ).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    deps, in_list = [], False
    for line in out.splitlines():
        low = line.strip().lower()
        if low.startswith("summary"):
            break
        if low.endswith("dependencies:"):
            in_list = True
            continue
        if not in_list:
            continue
        m = _DEP_RE.match(line)
        if m:
            deps.append(m.group(1))
    return deps


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="cmake --install 暂存目录")
    ap.add_argument("--dumpbin", required=True)
    ap.add_argument("--seed", action="append", default=None,
                    help="闭包种子（相对暂存根）；默认 flashrec.exe、flashrec_swap.exe")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        print(f"[prune] 暂存目录不存在：{root}", file=sys.stderr)
        return 1

    present = {}
    for name in os.listdir(root):
        full = os.path.join(root, name)
        if os.path.isfile(full) and name.lower().endswith(".dll"):
            present[name.lower()] = full

    seeds = args.seed or ["flashrec.exe", "flashrec_swap.exe"]
    queue = [os.path.join(root, s) for s in seeds if os.path.exists(os.path.join(root, s))]
    # 插件（lib/gstreamer-1.0/*.dll）也是种子：它们由 GstRegistry dlopen 加载，
    # 不在 exe 的 import 表里，但它们的依赖（avcodec/libsoup/libcrypto…）同样必须随包。
    for dirpath, _dirnames, filenames in os.walk(root):
        if os.path.abspath(dirpath) == root:
            continue
        for name in filenames:
            if name.lower().endswith(".dll"):
                queue.append(os.path.join(dirpath, name))
    if not queue:
        print("[prune] 找不到种子文件，放弃裁剪（保持原样）", file=sys.stderr)
        return 0

    keep = set()
    while queue:
        cur = queue.pop()
        for dep in dependents(args.dumpbin, cur):
            key = dep.lower()
            if key in keep:
                continue
            full = present.get(key)
            if not full:
                continue  # 系统 DLL / 未随包的
            keep.add(key)
            queue.append(full)

    removed, freed = [], 0
    for key, full in sorted(present.items()):
        if key in keep:
            continue
        removed.append(os.path.basename(full))
        freed += os.path.getsize(full)
        if not args.dry_run:
            os.remove(full)

    total_keep = sum(os.path.getsize(present[k]) for k in keep)
    print(f"[prune] 保留 {len(keep)} 个 DLL（{total_keep / 1048576:.1f} MB），"
          f"删除 {len(removed)} 个（省 {freed / 1048576:.1f} MB）"
          f"{'（dry-run）' if args.dry_run else ''}")
    if removed:
        print("[prune] 删除：" + ", ".join(removed))
    return 0


if __name__ == "__main__":
    sys.exit(main())
