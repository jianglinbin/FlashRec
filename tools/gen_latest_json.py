#!/usr/bin/env python3
"""生成 Release 的 latest.json（自动更新清单，AUTO_UPDATE_PLAN §4.2）。

两种用法：

1) CI 内（推荐，d667）：Release 还没建出来，用本地 dist/ 的 SHA256SUMS.txt 离线生成，
   由 softprops 随四件安装包一起上传 —— 全程无人工步骤。
     python3 tools/gen_latest_json.py --tag v0.7.2 --notes dist/RELEASE_NOTES.md \
         --sums dist/SHA256SUMS.txt --no-upload --out dist/latest.json

2) 本地补传（历史版本缺清单时）：按 Release 已上传的 SHA256SUMS.txt 生成并覆盖上传。
     python tools/gen_latest_json.py --tag v0.7.2 --notes RELEASE_NOTES-v0.7.2.md

说明来源：RELEASE_NOTES 文件按制度不进公开仓，所以 CI 从 **tag 注解**取正文
（发布时 `git tag -a vX.Y.Z -F RELEASE_NOTES-vX.Y.Z.md --cleanup=verbatim`）。
应用端以本清单为权威（release_info.cpp:295-300），缺它更新弹窗只有版本号没有说明。
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

API = "https://api.github.com/repos/{repo}"
UPLOADS = "https://uploads.github.com/repos/{repo}/releases/{rid}/assets?name=latest.json"
NOTES_LIMIT = 1980  # 应用端 kMaxNotesBytes=2048，留余量避免截断半句
ASSET_NAMES = {
    "windows_setup": "FlashRec-{v}-win64-setup.exe",
    "windows_zip": "FlashRec-{v}-win64.zip",
    "linux_appimage": "FlashRec-{v}-x86_64.AppImage",
    "linux_deb": "flashrec_{v}_amd64.deb",
}


def token_load() -> str:
    tok = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if tok:
        return tok.strip()
    p = Path(os.environ.get("APPDATA", "")) / "github-publish" / "token"
    if p.is_file():
        return p.read_text(encoding="utf-8").strip()
    sys.exit("找不到 GitHub token（环境变量 GITHUB_TOKEN 或 %APPDATA%\\github-publish\\token）")


def call(tok: str, method: str, url: str, payload=None):
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(url, data=data, method=method, headers={
        "Authorization": f"Bearer {tok}", "Accept": "application/vnd.github+json",
        "Content-Type": "application/json; charset=utf-8", "User-Agent": "flashrec-publish"})
    with urllib.request.urlopen(req, timeout=60) as r:
        raw = r.read().decode("utf-8")
        return json.loads(raw) if raw.strip() else {}


def fetch(url: str, tok: str) -> bytes:
    req = urllib.request.Request(url, headers={"Authorization": f"Bearer {tok}",
                                               "User-Agent": "flashrec-publish"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()


def pick_items(text: str, limit: int = NOTES_LIMIT) -> str:
    """markdown 列表 → 纯文本条目；续行并入同一条，累计到字节上限为止。"""
    items, cur = [], None
    for ln in text.splitlines():
        s = ln.strip()
        if s.startswith("- "):
            if cur:
                items.append(cur)
            cur = s[2:]
        elif not s or s.startswith("#") or s == "---":
            if cur:
                items.append(cur)
                cur = None
        elif cur:
            cur += " " + s
    if cur:
        items.append(cur)
    out, used = [], 0
    for it in items:
        b = len(it.encode("utf-8")) + 3
        if used + b > limit:
            break
        out.append("- " + it)
        used += b
    return "\n".join(out)


def split_bilingual(md: str, tag: str):
    zh, en = md, ""
    marker = f"# FlashRec {tag} (English)"
    if marker in md:
        zh, en = md.split(marker, 1)
    return zh, en


def parse_sums(path: Path) -> dict[str, str]:
    sums: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if len(parts) == 2:
            sums[parts[1].lstrip("*")] = parts[0]
    return sums


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", required=True, help="版本 tag，如 v0.7.2")
    ap.add_argument("--notes", required=True, help="发布说明 markdown 路径（CI 内是 tag 注解导出的文件）")
    ap.add_argument("--repo", default="jianglinbin/FlashRec")
    ap.add_argument("--sums", default="", help="本地 SHA256SUMS.txt（离线/CI 模式，给出则不走 API）")
    ap.add_argument("--out", default="", help="清单输出路径（默认临时目录）")
    ap.add_argument("--published-at", default="", help="离线模式的发布时间（默认当前 UTC）")
    ap.add_argument("--no-upload", action="store_true", help="只生成，不上传（CI 里随 softprops 一起传）")
    ap.add_argument("--dry-run", action="store_true", help="同 --no-upload（旧参数，保留兼容）")
    args = ap.parse_args()

    ver = args.tag.lstrip("v")
    md = Path(args.notes).read_text(encoding="utf-8")
    zh, en = split_bilingual(md, args.tag)

    rel = None
    tok = ""
    if args.sums:
        sums_path = Path(args.sums)
        if not sums_path.is_file():
            sys.exit(f"SHA256SUMS 文件不存在：{sums_path}")
        sums = parse_sums(sums_path)
        base_dir = sums_path.parent
        sizes = {n: (base_dir / n).stat().st_size for n in sums if (base_dir / n).is_file()}
        published_at = args.published_at or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        release_url = f"https://github.com/{args.repo}/releases/tag/{args.tag}"
    else:
        tok = token_load()
        base = API.format(repo=args.repo)
        rel = call(tok, "GET", f"{base}/releases/tags/{args.tag}")
        sums = {}
        for a in rel["assets"]:
            if a["name"] == "SHA256SUMS.txt":
                text = fetch(a["browser_download_url"], tok).decode("utf-8")
                for line in text.splitlines():
                    parts = line.split()
                    if len(parts) == 2:
                        sums[parts[1].lstrip("*")] = parts[0]
        sizes = {a["name"]: a["size"] for a in rel["assets"]}
        published_at = rel["published_at"]
        release_url = rel["html_url"]

    if len(sums) < 4:
        print(f"警告：SHA256SUMS 只有 {len(sums)} 条（应 4 条）", file=sys.stderr)

    manifest = {
        "schema": 1,
        "version": ver,
        "published_at": published_at,
        "release_url": release_url,
        "notes": pick_items(zh),
        "notes_en": pick_items(en),
        "assets": {k: {"name": n.format(v=ver)} for k, n in ASSET_NAMES.items()},
    }
    for key, v in manifest["assets"].items():
        n = v["name"]
        if n not in sums:
            sys.exit(f"资产缺少哈希：{n}（SHA256SUMS 未包含）")
        v["size"] = sizes.get(n, 0)
        v["sha256"] = sums[n]

    out = Path(args.out or (Path(os.environ.get("TEMP", ".")) / f"latest_{ver.replace('.', '')}.json"))
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(manifest, ensure_ascii=False, indent=1), encoding="utf-8")
    print(f"已生成 {out}")
    print(f"  version={ver}  notes={len(manifest['notes'].encode())}B  "
          f"notes_en={len(manifest['notes_en'].encode())}B")
    for k, v in manifest["assets"].items():
        print(f"  {k}: {v['name']} {v['size']}B {v['sha256'][:12]}…")

    if args.no_upload or args.dry_run:
        print("跳过上传（--no-upload/--dry-run）")
        return 0

    base = API.format(repo=args.repo)
    for a in rel["assets"]:
        if a["name"] == "latest.json":
            call(tok, "DELETE", f"{base}/releases/assets/{a['id']}")
            print("已删除同名旧资产（幂等重跑）")

    url = UPLOADS.format(repo=args.repo, rid=rel["id"])
    req = urllib.request.Request(url, data=out.read_bytes(), method="POST", headers={
        "Authorization": f"Bearer {tok}", "Accept": "application/vnd.github+json",
        "Content-Type": "application/json", "User-Agent": "flashrec-publish"})
    with urllib.request.urlopen(req, timeout=120) as r:
        asset = json.loads(r.read().decode("utf-8"))
    print(f"已上传 latest.json（{asset['size']}B）→ {args.tag}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
