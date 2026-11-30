# tools/gst_spike —— GStreamer 播放栈 M0 红线测量

对应规格：`GSTREAMER_PLAYER_PLAN.md` §5.1 / §八（结论与数据都记在规格里，本目录只放可复现工具）。
**与产品构建无关**：不进 `src/`、不进产品 CMake，产物落 `build/gst_spike/`（已 gitignore）。

## 1. 装 GStreamer（不写系统注册表）

用官方 MSI 的管理式安装（`/a`）只解包，避免污染本机：

```powershell
msiexec /a runtime.msi /qn TARGETDIR=D:\dev\FlashRec\build\gst_spike\gst
msiexec /a devel.msi   /qn TARGETDIR=D:\dev\FlashRec\build\gst_spike\gst
# 实际根目录：build\gst_spike\gst\PFiles64\gstreamer\1.0\msvc_x86_64
```

运行时环境变量（**每个新 shell 都要重设**）：

```powershell
$root='D:\dev\FlashRec\build\gst_spike\gst\PFiles64\gstreamer\1.0\msvc_x86_64'
$env:PATH="$root\bin;$env:PATH"
$env:GST_PLUGIN_SYSTEM_PATH_1_0="$root\lib\gstreamer-1.0"
$env:GST_PLUGIN_PATH_1_0="$root\lib\gstreamer-1.0"
$env:GST_REGISTRY='D:\dev\FlashRec\build\gst_spike\registry.bin'
```

## 2. 编译

```powershell
$vc='C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
cmd /c "`"$vc`" && cmake -S tools\gst_spike -B build\gst_spike\out -G Ninja -DCMAKE_BUILD_TYPE=Release -DGST_ROOT=D:/dev/FlashRec/build/gst_spike/gst/PFiles64/gstreamer/1.0/msvc_x86_64"
cmd /c "`"$vc`" && ninja -C build\gst_spike\out"
```

`mpv_baseline` 单独用 cl 编（需要 `libmpv-2.dll` 同目录）：

```powershell
cl /nologo /utf-8 /EHsc /O2 /std:c++17 /I third_party/mpv/include tools/gst_spike/src/mpv_baseline.cpp `
   /Fo:build/gst_spike/out/ /Fe:build/gst_spike/out/mpv_baseline.exe /link user32.lib
Copy-Item build/bin/libmpv-2.dll build/gst_spike/out/ -Force
```

## 3. 生成测试素材

```powershell
pwsh -File tools/gst_spike/gen_media.ps1
```

> **坑（本次踩过，记下来）**：`gst-launch` 的 `location=D:\...` 经 PowerShell → cmd 传递时反斜杠会被吞，
> 表现为「编码成功、EOS 正常、但文件不存在且无 ERROR」。**所有 `location` 一律用正斜杠**。

## 4. 跑测量

```powershell
$exe='D:\dev\FlashRec\build\gst_spike\out\gst_spike.exe'
& $exe synth  3840 2160 60 --seconds 12 --path gl      # G-1 主路径（零拷贝）
& $exe synth  3840 2160 30 --seconds 12 --path cpu     # G-1 兜底路径（系统内存 RGBA）
& $exe decode media\v2160.mp4 --dec d3d12h264dec --path gl   # 真实码流 + 硬解 + 零拷贝
& $exe live   media\live.ts --bps 5000000               # G-2 积压/起播/到达→显示
& $exe file   media\v1080.mp4                          # G-3/G-4（playbin3）
& $exe decode media\v1080.mp4 --path cpu               # G-3 对照（显式管线，不经 playbin3）
& build\gst_spike\out\mpv_baseline.exe media\v1080.mp4 build\gst_spike\mpvframes --timeout 8   # mpv 基线
```

输出是一行一条 `[SPIKE] k=v` / `[MPVBASE] k=v`，可直接 grep 断言。

## 5. 参数含义（别误读）

| 字段 | 含义 |
|---|---|
| `cost_*_ms` | **应用侧每帧成本**：`cpu` 路径 = `gst_buffer_map` + 逐行 `memcpy`（≈`glTexSubImage2D` 上传）；`gl/d3d11` 零拷贝 ≈0（只拿句柄） |
| `drift_*_ms` | 媒体 running-time 增量 − 墙钟增量（首帧为基准）；>0 = 应用落后于时钟 |
| `av_skew_*_ms` | 同一墙钟时刻「视频 drift − 音频 drift」 |
| `display_lat_*_ms` | live 专用：显示时刻 − 该帧数据按 `--bps` 应到达的墙钟时刻 |
| `state_ready_ms` | 异步状态切换（含 preroll）耗时；`playbin3` 的起播开销全在这一项 |
| `achieved_fps` | 实测帧率，低于 `target_fps` 即为掉帧 |

## 6. 已知边界

- `live` 模式只接视频 pad，音频链路未接（真机 M2 另测）。
- `decode` 的 `qtdemux` 是写死的（验 mp4）；TS/HLS 用 `live`/`file` 覆盖。
- 零拷贝路径跑在 **GstGL 自建上下文**里，产品复用 GLFW 上下文的可行性**尚未验证**（见规格 §8.7 前置条件 2）。
  → **已由 §7 `glshare` 验证通过（d546）**。

## 7. `glshare` —— M1a 硬门禁探针（复用产品 GLFW 上下文）

回答一个问题：GstGL 产出的解码帧，能不能作为**同一命名空间的纹理**被产品自绘 UI 的
GLFW/HGLRC 上下文直接采样（零拷贝），而不经过 CPU 回读。

```powershell
$root='D:\dev\FlashRec\build\gst_spike\gst\PFiles64\gstreamer\1.0\msvc_x86_64'
$env:PATH="$root\bin;$env:PATH"
$env:GST_PLUGIN_SYSTEM_PATH_1_0="$root\lib\gstreamer-1.0"
$env:GST_REGISTRY='D:\dev\FlashRec\build\gst_spike\registry.bin'
# 注意正斜杠：filesrc location 的反斜杠会被吞
build\gst_spike\out-m1a\glshare.exe media/v1080.mp4 --dec d3d11h264dec --frames 90 --readback-every 30
```

判据：`tex_bad==0` + `var_max>1`（回读方差，证明是真像素）+ `app_cost_avg_ms<=2`。
数据与结论记在规格 §5.1 / 附录 C。

### 三条踩过的坑（改代码前先看）

1. **先 activate 再 fill_info**：`gst_gl_context_fill_info` 断言 `active_thread == g_thread_self()`，
   不 `gst_gl_context_activate(ctx, TRUE)` 会直接失败。
2. **建链前必须放开 WGL current**：`wglShareLists` 要求两个上下文都不在任何线程 current，
   否则 `ERROR_BUSY(0xaa)` → glupload/glcolorconvert `not-linked` → 0 帧。
   GstGL 的 `activate(FALSE)` 只改自己的簿记，**不会**替 GLFW 释放；必须
   `glfwMakeContextCurrent(nullptr)`。
3. **同 share group 不能双线程同时 current**：应用侧只在取帧那一小段占 GL，取完立刻放开。
