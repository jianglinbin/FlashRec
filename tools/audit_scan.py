#!/usr/bin/env python3
"""FlashRec 代码审计扫描器（第二轮，入库版）。

信号：
  1. 函数定义 / 全仓引用计数（死代码候选）
  2. 6 行归一化重复块（跨文件 / 文件内）
  3. 函数体长度 Top（可维护性）
  4. 热路径可疑模式计数（getenv / regex / snprintf / 临时 string / 锁 / 堆分配）
  5. 重复字符串字面量（跨文件）
  6. TODO/FIXME/HACK 清单
用法：python tools/audit_scan.py [--root src] [--win 6]
退出码恒 0；仅用于审计，不作为门禁。
"""
import argparse
import collections
import hashlib
import os
import re
import sys

DEFAULT_ROOT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src")


def rel(p, root):
    return os.path.relpath(p, os.path.dirname(root))


def load(root):
    texts = {}
    for dp, _dn, fn in os.walk(root):
        for f in fn:
            if f.endswith((".cpp", ".h", ".c", ".cc", ".hpp")):
                p = os.path.join(dp, f)
                try:
                    texts[p] = open(p, encoding="utf-8", errors="replace").read()
                except OSError:
                    pass
    return texts


FUNC_RE = re.compile(
    r"^[ \t]*(?:static\s+)?(?:inline\s+)?(?:const\s+)?[A-Za-z_][\w:<>,\s\*&]*?[\s\*&]([A-Za-z_]\w*)\s*"
    r"\([^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?\{",
    re.M,
)
KEYWORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "else"}


def scan_dead(texts, root):
    defs = []
    for p, t in texts.items():
        for m in FUNC_RE.finditer(t):
            name = m.group(1)
            if name in KEYWORDS:
                continue
            line = t[: m.start()].count("\n") + 1
            defs.append((name, p, line))
    all_text = "\n".join(texts.values())
    out = []
    for name, p, line in defs:
        refs = len(re.findall(r"\b" + re.escape(name) + r"\b", all_text))
        if refs <= 1:
            out.append((rel(p, root), line, name, refs))
    return sorted(out)


def norm_lines(t):
    out = []
    for i, line in enumerate(t.splitlines(), 1):
        s = line.strip()
        if not s or s.startswith("//") or s.startswith("/*") or s.startswith("*"):
            continue
        s = re.sub(r"\s+", " ", s)
        out.append((i, s))
    return out


def scan_blocks(texts, root, win=6):
    cross = collections.defaultdict(list)
    inner = {}
    for p, t in texts.items():
        ls = norm_lines(t)
        local = collections.Counter()
        local_where = collections.defaultdict(list)
        for i in range(len(ls) - win + 1):
            chunk = "\n".join(x[1] for x in ls[i : i + win])
            if len(chunk) < win * 22:
                continue
            if chunk.count("{") + chunk.count("}") > win * 0.7:
                continue
            h = hashlib.sha1(chunk.encode("utf-8", "replace")).hexdigest()
            cross[h].append((p, ls[i][0], chunk))
            local[h] += 1
            local_where[h].append(ls[i][0])
        reps = [(h, c) for h, c in local.items() if c >= 2]
        if reps:
            inner[p] = (reps, local_where, ls)
    cross_out = {}
    for h, v in cross.items():
        fileset = {p for p, _, _ in v}
        if len(fileset) >= 2:
            cross_out[h] = v
    return cross_out, inner


PATTERNS = {
    "getenv": r"\bgetenv\s*\(",
    "regex": r"std::regex|std::smatch|std::regex_search",
    "snprintf": r"\b(sn)?printf\s*\(",
    "string_ctor": r"std::string\s+\w+\s*=",
    "mutex": r"std::mutex|lock_guard|unique_lock",
    "new": r"\bnew\s+[A-Za-z_]",
    "malloc": r"\b(malloc|calloc|realloc)\s*\(",
    "memcpy": r"\bmemcpy\s*\(",
    "strcpy": r"\bstrcpy|\bstrcat|\bsprintf",
    "c_str": r"\.c_str\s*\(\s*\)",
    "find_map": r"\.find\s*\(",
}


def scan_patterns(texts, root):
    out = []
    for p, t in texts.items():
        row = {k: len(re.findall(v, t)) for k, v in PATTERNS.items()}
        if sum(row.values()):
            out.append((rel(p, root), row))
    return out


STR_RE = re.compile(r'"((?:[^"\\]|\\.){6,})"')


def scan_literals(texts, root):
    m = collections.defaultdict(list)
    for p, t in texts.items():
        for s in STR_RE.findall(t):
            if s.startswith(("%", "http", "\\n")):
                continue
            m[s].append((rel(p, root), t[: t.find(s)].count("\n") + 1))
    return {k: v for k, v in m.items() if len({x[0] for x in v}) >= 2}


def scan_todos(texts, root):
    out = []
    for p, t in texts.items():
        for i, line in enumerate(t.splitlines(), 1):
            if re.search(r"\b(TODO|FIXME|HACK|XXX)\b", line):
                out.append((rel(p, root), i, line.strip()[:120]))
    return out


def func_lengths(texts, root):
    rows = []
    for p, t in texts.items():
        lines = t.splitlines()
        for m in FUNC_RE.finditer(t):
            start_line = t[: m.start()].count("\n")
            # 从 { 起找匹配的 }（带字符串/注释剥离的简化实现）
            depth = 0
            end = start_line
            in_str = None
            for i in range(start_line, len(lines)):
                line = re.sub(r"//.*$", "", lines[i])
                j = 0
                while j < len(line):
                    c = line[j]
                    if in_str:
                        if c == "\\":
                            j += 2
                            continue
                        if c == in_str:
                            in_str = None
                    elif c in "\"'":
                        in_str = c
                    elif c == "{":
                        depth += 1
                    elif c == "}":
                        depth -= 1
                        if depth == 0:
                            end = i
                            break
                    j += 1
                if depth == 0 and i > start_line:
                    break
            rows.append((end - start_line + 1, rel(p, root), start_line + 1, m.group(1)))
    return sorted(rows, reverse=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=DEFAULT_ROOT)
    ap.add_argument("--win", type=int, default=6)
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()
    root = os.path.abspath(args.root)
    texts = load(root)
    print(f"文件数 {len(texts)}，总行数 {sum(t.count(chr(10)) + 1 for t in texts.values())}")

    print("\n=== 1) 死代码候选（定义后全仓零引用）===")
    dead = scan_dead(texts, root)
    for p, ln, name, refs in dead:
        print(f"{p}:{ln}  {name}  refs={refs}")
    if not dead:
        print("(无)")

    print(f"\n=== 2) {args.win} 行重复块 ===")
    cross, inner = scan_blocks(texts, root, args.win)
    print(f"[跨文件] {len(cross)} 组")
    shown = 0
    for h, v in sorted(cross.items(), key=lambda kv: -len(kv[1])):
        files = sorted({rel(p, root) for p, _, _ in v})
        if shown >= args.top:
            break
        shown += 1
        print(f"--- {' , '.join(files)}")
        for p, ln, chunk in v[:3]:
            print(f"    {rel(p, root)}:{ln}  {chunk.splitlines()[0][:90]}")
    print(f"[文件内] {len(inner)} 个文件有重复")
    for p, (reps, where, ls) in sorted(inner.items(), key=lambda kv: -len(kv[1][0]))[:15]:
        print(f"{rel(p, root)}: {len(reps)} 组  x{max(c for _, c in reps)} @ {where[reps[0][0]][:6]}")

    print("\n=== 3) 函数体长度 Top ===")
    for n, p, ln, name in func_lengths(texts, root)[: args.top]:
        if n >= 60:
            print(f"{n:5d}  {p}:{ln}  {name}")

    print("\n=== 4) 热路径/风险模式（仅列命中）===")
    for p, row in scan_patterns(texts, root):
        hits = " ".join(f"{k}={v}" for k, v in row.items() if v)
        print(f"{p}: {hits}")

    print("\n=== 5) 跨文件重复字符串字面量 ===")
    lits = scan_literals(texts, root)
    for s, locs in sorted(lits.items(), key=lambda kv: -len(kv[1]))[: args.top]:
        print(f'"{s[:70]}"  x{len(locs)}  {locs[:4]}')

    print("\n=== 6) TODO/FIXME/HACK ===")
    for p, ln, line in scan_todos(texts, root):
        print(f"{p}:{ln}  {line}")


if __name__ == "__main__":
    sys.exit(main())
