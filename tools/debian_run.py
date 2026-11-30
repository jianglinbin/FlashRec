#!/usr/bin/env python3
"""测试机远程执行/传文件工具（paramiko 密码认证，多机注册表）。

用法:
  python tools/debian_run.py --list                      # 列出已登记的测试机
  python tools/debian_run.py "命令"                       # 默认机（vm1）
  python tools/debian_run.py --host vm2 "命令"            # 按注册名选机
  python tools/debian_run.py --host 192.168.2.105 "命令"  # 裸 IP 也可
  python tools/debian_run.py --user someone "命令"        # 临时换 SSH 用户
  python tools/debian_run.py --put 本地路径 远程路径       # 上传
  python tools/debian_run.py --get 远程路径 本地路径       # 下载

密码：环境变量 `FR_DEBIAN_PASS` 优先；未设置时用 DEFAULT_PASS 兜底
（2026-09-17 用户指令「直接写死在脚本里」—— 只为局域网测试虚拟机便利；
仓库若要外发/公开，先清掉 DEFAULT_PASS）。

注意：本文件 / 环境里跑的是 **Windows 侧 python**（托管 3.13 里没装 paramiko，
要用 `C:/Users/ben/.workbuddy/binaries/python/envs/default/Scripts/python.exe`）。
"""
import os
import sys

# paramiko 只在真正连机时才需要 —— 惰性导入，好让 `--list` 这类纯查表操作
# 用任何 python 都能跑（托管 3.13 里没装 paramiko，只有 venv 里有）。

# ---- 测试机注册表 ----------------------------------------------------------
# 名字 → (host, SSH 用户, 备注)。两台测机共用同一个密码。
HOSTS = {
    "vm3": ("192.168.2.31", "root",
            "编译环境机（2026-10-19 接入；Ubuntu 26.04.1 + GNOME/Wayland + 全套工具链）"),
    "vm4": ("192.168.2.32", "root",
            "安装环境机 / 模拟用户使用（2026-10-19 用户指定；未开机，纯净原则只装运行时依赖）"),
}
DEFAULT_HOST = "vm3"

DEFAULT_PASS = "Ee313185710"        # 局域网测试虚拟机（用户指定写死，两台共用）


def passwd() -> str:
    return os.environ.get("FR_DEBIAN_PASS") or DEFAULT_PASS


def resolve(spec=None):
    """把「注册名 / 裸 IP / None」解析成 (host, user, name)。

    None → 默认机；裸 IP 若已登记则沿用其用户名，否则沿用默认机的用户名。
    """
    if not spec:
        h, u, _ = HOSTS[DEFAULT_HOST]
        return h, u, DEFAULT_HOST
    if spec in HOSTS:
        h, u, _ = HOSTS[spec]
        return h, u, spec
    for name, (h, u, _) in HOSTS.items():
        if h == spec:
            return h, u, name
    return spec, HOSTS[DEFAULT_HOST][1], "%s(未登记)" % spec


def client(spec=None, user=None):
    """建立到目标机的 SSH 连接。

    同时读环境变量 FR_DEBIAN_HOST（这样 .workbuddy/sync_debian.py 之类的调用方
    不必改动即可切机）。`user` 显式给出时覆盖注册表里的用户名。
    """
    import paramiko  # 惰性导入，见文件头说明

    host, u, _name = resolve(spec or os.environ.get("FR_DEBIAN_HOST"))
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(host, username=(user or u), password=passwd(), timeout=10)
    return c


def _pop_opt(args, name):
    """从 args 里摘掉 `--name value` 并返回 value（没有则返回 None）。"""
    if name in args:
        i = args.index(name)
        val = args[i + 1] if i + 1 < len(args) else ""
        del args[i:i + 2]
        return val
    return None


def main() -> int:
    args = sys.argv[1:]

    if "--list" in args or "-l" in args:
        print("已登记的测试机（默认 = %s）：" % DEFAULT_HOST)
        for n, (h, u, note) in HOSTS.items():
            mark = "  ←默认" if n == DEFAULT_HOST else ""
            print("  %-5s %-16s %-6s %s%s" % (n, h, u, note, mark))
        return 0

    spec = _pop_opt(args, "--host")
    usr = _pop_opt(args, "--user")
    # 命令行没给就落到环境变量；这一步必须和 client() 里读的是同一个 spec，
    # 否则会出现"打印的是 vm1、实际连的是 vm2"这种误导（踩过）。
    if not spec:
        spec = os.environ.get("FR_DEBIAN_HOST") or None

    if not args:
        print(__doc__.strip())
        return 2

    host, user, name = resolve(spec)
    if usr:
        user = usr
    print("[%s] %s@%s" % (name, user, host))

    c = client(spec, usr)
    try:
        if args[0] == "--put":
            if len(args) < 3:
                print("usage: --put <本地路径> <远程路径>")
                return 2
            s = c.open_sftp()
            s.put(args[1], args[2])
            s.close()
            print("PUT %s -> %s OK" % (args[1], args[2]))
            return 0
        if args[0] == "--get":
            if len(args) < 3:
                print("usage: --get <远程路径> <本地路径>")
                return 2
            s = c.open_sftp()
            s.get(args[1], args[2])
            s.close()
            print("GET %s -> %s OK" % (args[1], args[2]))
            return 0

        _, out, err = c.exec_command(" ".join(args) if len(args) > 1 else args[0],
                                     timeout=600)
        o = out.read().decode("utf-8", "replace")
        e = err.read().decode("utf-8", "replace")
        rc = out.channel.recv_exit_status()
        if o:
            print(o, end="" if o.endswith("\n") else "\n")
        if e:
            print("[stderr]", e, end="" if e.endswith("\n") else "\n")
        print("[rc=%d]" % rc)
        return rc
    finally:
        c.close()


if __name__ == "__main__":
    sys.exit(main())
