#!/usr/bin/env bash
# 第三方依赖预取：把依赖预克隆到 third_party/（CMake 检测到就用，缺失时 FetchContent 兜底），
# 下载 GStreamer MSVC SDK（播放内核，d560）、vcpkg 的 libplist（AirPlay 用），并离线生成 glad。
# 用法: bash tools/fetch_deps.sh   （可重复执行，已存在自动跳过；日志 third_party/_fetch.log）
set -u
cd "$(dirname "$0")/.."
mkdir -p third_party
LOG=third_party/_fetch.log
: > "$LOG"

# python 解释器（CI 友好：优先 FR_PYTHON，其次 PATH 上的 python/python3）
PY="${FR_PYTHON:-$(command -v python || command -v python3 || true)}"

clone() {
  local dir=$1 url=$2 tag=$3
  if [ -d "third_party/$dir/.git" ]; then echo "[skip] $dir 已存在" | tee -a "$LOG"; return 0; fi
  local args=(--depth 1 --single-branch)
  [ -n "$tag" ] && args+=(--branch "$tag")
  echo "[clone] $dir <- $url (tag:$tag)" | tee -a "$LOG"
  if git clone "${args[@]}" "$url" "third_party/$dir" >>"$LOG" 2>&1; then
    echo "[ok] $dir" | tee -a "$LOG"
  else
    rm -rf "third_party/$dir"
    echo "[FAIL] $dir" | tee -a "$LOG"
  fi
}

clone glfw   https://github.com/glfw/glfw.git        3.4 &
clone nanovg https://github.com/memononen/nanovg.git "" &
clone spdlog https://github.com/gabime/spdlog.git    v1.14.1 &
clone pupnp  https://github.com/pupnp/pupnp.git      branch-1.14.x &
clone curl   https://github.com/curl/curl.git        curl-8_23_0 &
wait

# ---- UxPlay（v0.6.0 AirPlay 线 / d336）：pin 57ea834 ----
# pin 是 SHA 不是 tag，clone() 的 --depth 1 --branch 装不下 SHA ⇒ 专用全量 clone（仓库小）+ detach。
if [ -d third_party/uxplay/.git ]; then
  echo "[skip] uxplay 已存在" | tee -a "$LOG"
else
  echo "[clone] uxplay <- https://github.com/FDH2/UxPlay.git (pin:57ea834)" | tee -a "$LOG"
  if git clone -q https://github.com/FDH2/UxPlay.git third_party/uxplay >>"$LOG" 2>&1 \
     && git -C third_party/uxplay checkout -q --detach 57ea834 >>"$LOG" 2>&1; then
    echo "[ok] uxplay" | tee -a "$LOG"
  else
    rm -rf third_party/uxplay
    echo "[FAIL] uxplay" | tee -a "$LOG"
  fi
fi

# ---- 运行期依赖：GStreamer SDK + AirPlay 的 libplist（d560 重写）----
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*)
    # 1) GStreamer MSVC SDK —— 播放内核的唯一来源。devel MSI 解包即用（含 bin DLL +
    #    lib/gstreamer-1.0 插件 + include），落地 third_party/gstreamer/msvc_x86_64，
    #    正好是 cmake/gstreamer.cmake 的 GST_ROOT 约定。CI/新开发机不再手工装 MSI。
    if [ -z "$PY" ]; then
      echo "[FAIL] 找不到 python，无法下载 GStreamer SDK（可设 FR_PYTHON）" | tee -a "$LOG"
      exit 1
    fi
    if "$PY" tools/fetch_gst.py >>"$LOG" 2>&1; then
      echo "[ok] GStreamer SDK" | tee -a "$LOG"
    else
      # SDK 是硬依赖：失败必须让 CI 停在本步，不能拖到 CMake 配置才暴露。
      echo "[FAIL] GStreamer SDK，日志尾部：" | tee -a "$LOG"; tail -25 "$LOG"
      exit 1
    fi

    # 2) libplist（AirPlay 的 plist 解析）——仍走 vcpkg；OpenSSL 不再走 vcpkg
    #    （复用 GStreamer SDK 自带的 3.5.0，见 cmake/uxplay.cmake 双来源分支）。
    if [ -f third_party/vcpkg/installed/x64-windows/lib/plist-2.0.lib ]; then
      echo "[skip] vcpkg libplist 已存在" | tee -a "$LOG"
    else
      VK="$(command -v vcpkg || true)"
      [ -z "$VK" ] && [ -n "${VCPKG_INSTALLATION_ROOT:-}" ] && VK="$VCPKG_INSTALLATION_ROOT/vcpkg"
      if [ -z "$VK" ] || [ ! -x "$VK" ]; then
        echo "[FAIL] 找不到 vcpkg（PATH 或 VCPKG_INSTALLATION_ROOT），无法装 libplist" | tee -a "$LOG"
      else
        VROOT="$(cd "$(dirname "$VK")" && pwd)"
        echo "[vcpkg] $VK install libplist (x64-windows)" | tee -a "$LOG"
        "$VK" install libplist:x64-windows --no-print-usage >>"$LOG" 2>&1
        SRCI="$VROOT/installed/x64-windows"
        if [ -f "$SRCI/lib/plist-2.0.lib" ]; then
          mkdir -p third_party/vcpkg/installed/x64-windows
          cp -r "$SRCI/include" "$SRCI/lib" "$SRCI/bin" third_party/vcpkg/installed/x64-windows/ 2>>"$LOG"
          echo "[ok] vcpkg libplist" | tee -a "$LOG"
        else
          echo "[FAIL] vcpkg 装完仍缺 plist-2.0.lib，日志尾部：" | tee -a "$LOG"; tail -25 "$LOG"
        fi
      fi
    fi

    # 3) OPENSSL_Applink 源文件（编进 exe，缺了启动即崩）——仓库内自带，不再依赖 vcpkg 源码树。
    if [ -f third_party/openssl-applink/applink.c ]; then
      echo "[ok] openssl applink.c（仓库内）" | tee -a "$LOG"
    else
      echo "[FAIL] 缺 third_party/openssl-applink/applink.c" | tee -a "$LOG"
    fi
    ;;
  *)
    # Linux：全部走系统包（workflow「Install build deps」/ 发行版包管理器负责）
    if pkg-config --exists libplist-2.0 2>/dev/null && pkg-config --exists openssl 2>/dev/null; then
      echo "[ok] 系统 openssl+libplist 在位" | tee -a "$LOG"
    else
      echo "[FAIL] 缺 libplist-dev / libssl-dev（Linux 由 workflow apt 装）" | tee -a "$LOG"
    fi
    if pkg-config --exists gstreamer-1.0 2>/dev/null \
       && pkg-config --exists gstreamer-gl-1.0 2>/dev/null; then
      echo "[ok] 系统 gstreamer+gl 在位" | tee -a "$LOG"
    else
      echo "[FAIL] 缺 libgstreamer1.0-dev / libgstreamer-plugins-base1.0-dev（Linux 由 workflow apt 装）" | tee -a "$LOG"
    fi
    ;;
esac

# glad：GL 3.3 核心加载器（pip 装生成器后离线生成）
# d187：python 不再写死 —— 优先 FR_PYTHON，其次 PATH 上的 python/python3（CI 友好）。
export PYTHONIOENCODING=utf-8  # d188：避免 CI 非 UTF-8 控制台打印中文崩溃
# 默认走官方 PyPI（CI 在境外；本机可用 FR_PIP_INDEX 覆盖为清华镜像）
PIP_INDEX="${FR_PIP_INDEX:-https://pypi.org/simple}"
if [ -f "third_party/glad/include/glad/gl.h" ]; then
  echo "[skip] glad 已存在" | tee -a "$LOG"
elif [ -z "$PY" ]; then
  echo "[FAIL] 找不到 python（可设 FR_PYTHON）" | tee -a "$LOG"
else
  VENV="${FR_VENV:-third_party/.pyvenv}"
  VP="$VENV/Scripts/python.exe"; [ -x "$VP" ] || VP="$VENV/bin/python"
  if [ ! -x "$VP" ]; then
    "$PY" -m venv "$VENV" >>"$LOG" 2>&1 && { VP="$VENV/Scripts/python.exe"; [ -x "$VP" ] || VP="$VENV/bin/python"; }
  fi
  [ -x "$VP" ] || VP="$PY"
  if "$VP" -m pip install -q --disable-pip-version-check -i "$PIP_INDEX" glad2 >>"$LOG" 2>&1 \
     || "$VP" -m pip install -q --disable-pip-version-check glad2 >>"$LOG" 2>&1; then
    # glad2 用**子命令** `c`（不是 glad1 的 --generator c）；两种语法都试，兼容新旧。
    if "$VP" -m glad --api 'gl:core=3.3' --out-path third_party/glad c >>"$LOG" 2>&1 \
       || "$VP" -m glad --generator c --api 'gl:core=3.3' --out-path third_party/glad >>"$LOG" 2>&1; then
      echo "[ok] glad" | tee -a "$LOG"
    else
      echo "[FAIL] glad 生成失败，日志尾部：" | tee -a "$LOG"; tail -25 "$LOG"
    fi
  else
    echo "[FAIL] glad2 安装失败，日志尾部：" | tee -a "$LOG"; tail -20 "$LOG"
  fi
fi

echo "done" | tee -a "$LOG"
