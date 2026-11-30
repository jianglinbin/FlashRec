#!/usr/bin/env bash
# 给「尚未安装 SSH」的测试机装并起 openssh-server（2026-09-17 为 vm2 = 192.168.2.105 写的）。
#
# ⚠️ 这台机器还没 SSH，所以**没有任何办法从别的机器远程执行它** —— 必须在它自己的
#    控制台 / 桌面终端里跑一次。两种跑法：
#      a) 打开终端，把本文件内容整段粘贴进去回车；
#      b) 把文件拷过去（U 盘 / 共享目录 / 桌面拖拽），然后  bash install_ssh_testbox.sh
#    装完这一次之后，后续一切都走 Windows 侧：
#      python tools/debian_run.py --host vm2 "命令"
#
# 为什么保持默认配置就够：测试机 + 局域网 + 单一用途 —— 密码认证 + 22 端口最省事。
# 想收紧看文件末尾「可选收紧」。
#
# 幂等：重复跑不会出问题（apt 会跳过已装的包，systemctl enable --now 也可重入）。

set -euo pipefail

SUDO=""
if [ "$(id -u)" -ne 0 ]; then
  if command -v sudo >/dev/null 2>&1; then
    SUDO="sudo"
  else
    echo "需要 root 或 sudo：请用 root 重新执行（或先装 sudo）" >&2
    exit 1
  fi
fi

echo "== 1/6 先看清楚这台是谁 =="
echo "  主机名：$(hostname)     当前用户：$(id -un)"
# shellcheck disable=SC1091
. /etc/os-release 2>/dev/null || true
echo "  发行版：${PRETTY_NAME:-未知}     内核：$(uname -r)"
echo "  架构：$(dpkg --print-architecture 2>/dev/null || uname -m)"
echo "  本机 IP：$(hostname -I 2>/dev/null | tr -s ' ' || echo '(取不到)')"
echo "  ⚠️ 先确认这里的 IP 里包含 192.168.2.105 —— 别把对的那台装错机器。"

echo "== 2/6 安装 openssh-server =="
if command -v apt-get >/dev/null 2>&1; then
  $SUDO apt-get update -qq
  # Ubuntu 最小镜像里 `ssh` 是空壳包，真正带 sshd 的是 openssh-server
  $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y openssh-server
elif command -v dnf >/dev/null 2>&1; then
  $SUDO dnf install -y openssh-server
elif command -v yum >/dev/null 2>&1; then
  $SUDO yum install -y openssh-server
else
  echo "认不出包管理器（没找到 apt/dnf/yum），请手动装 openssh-server" >&2
  exit 1
fi

echo "== 3/6 补齐主机密钥（幂等，包安装通常已自带）=="
$SUDO ssh-keygen -A

echo "== 4/6 起服务并设开机自启 =="
# Debian/Ubuntu 的 unit 叫 ssh，RHEL 系叫 sshd
if systemctl list-unit-files 2>/dev/null | grep -q '^ssh\.service'; then
  UNIT=ssh
else
  UNIT=sshd
fi
$SUDO systemctl enable --now "$UNIT"
echo "  unit = $UNIT"
$SUDO systemctl --no-pager --full status "$UNIT" | head -5

echo "== 5/6 防火墙放行 22 =="
if command -v ufw >/dev/null 2>&1 && $SUDO ufw status 2>/dev/null | grep -q 'Status: active'; then
  $SUDO ufw allow 22/tcp && echo "  ufw：已放行 22/tcp"
elif command -v firewall-cmd >/dev/null 2>&1 && $SUDO firewall-cmd --state 2>/dev/null | grep -q running; then
  $SUDO firewall-cmd --permanent --add-service=ssh >/dev/null && $SUDO firewall-cmd --reload >/dev/null
  echo "  firewalld：已放行 ssh"
else
  echo "  未检测到启用中的 ufw/firewalld —— 局域网直连即可，无需放行"
fi

echo "== 6/6 自检：22 在监听吗 =="
if ss -tln 2>/dev/null | grep -qE ':22\b'; then
  ss -tln | grep -E ':22\b' | sed 's/^/  /'
  echo "  ✅ sshd 已在 22 端口监听"
else
  echo "  ❌ 没看到 22 监听 —— 看上面 status 输出，或 journalctl -u $UNIT -n 40" >&2
  exit 1
fi

echo
echo "全部完成。回到 Windows 侧这样验："
echo "  python tools/debian_run.py --list"
echo "  python tools/debian_run.py --host vm2 'hostname; hostname -I; uname -r'"

# ---------------- 可选收紧（测试机一般不需要，留作备忘）----------------
# ① 只允许本机网段登录：
#      echo 'AllowUsers ben2@192.168.2.*' | sudo tee -a /etc/ssh/sshd_config
#      sudo systemctl reload ssh
# ② 关密码改用密钥（先把自己的公钥推上去，确认能免密登录后再关，否则会把自己锁在外面）：
#      ssh-copy-id ben2@192.168.2.105     # 从 Windows 侧 git-bash 或 Linux 侧执行
#      sudo sed -i 's/^#\?PasswordAuthentication.*/PasswordAuthentication no/' /etc/ssh/sshd_config
#      sudo systemctl reload ssh
# ③ 想改端口：改 /etc/ssh/sshd_config 的 Port，别忘了防火墙同步放行新端口。
