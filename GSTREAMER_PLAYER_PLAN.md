# GStreamer 播放栈全面替换方案（v2 · 定案）

> 状态：**已定案，开工**（2026-11-29 用户拍板：全面替换，不要折中方案）
> 前序：v1 分析稿（d543）、M0 四条红线实测（d544）
> 硬约束：自绘 UI 与合成链不动；`PlayerController` 仍是播放状态唯一真值；
> 媒体 API 只允许出现在 `src/player/`；平台宏只允许出现在 `src/platform/`。

---

## 〇、定案（先读这段）

**结论：全量替换成立，且是唯一正确解。** 不是"再加一个后端"，而是把播放内核整体换成
GStreamer，终态仓库里 **mpv 归零**：源码零引用、构建零链接、安装包零 DLL/so。

四条已定死、不再讨论的选择：

| # | 定案 | 含义 |
|---|---|---|
| D1 | **彻底去 mpv** | 主播放 / 缩略图 / 可播性探测三处全部换 GStreamer；不留"HDR 用 mpv""AirPlay 用 mpv"任何分支 |
| D2 | **主路径 GLMemory 零拷贝** | 解码帧以 GL 纹理进合成器，禁止"GPU→CPU 回读 RGBA"作为主路径；CPU 回读只做软件渲染兜底 |
| D3 | **VOD 用显式管线** | 禁用 `playbin3` / `uridecodebin3` 作为主播放前端（M0 实测 preroll 0.64–0.68s，10× 于 mpv） |
| D4 | **AirPlay 直送 appsrc** | 删除 TS 复用器、回环 TCP、静音填充、字节门探测；裸 H.264/AAC-ELD 直接进管线 |

**AirPlay 卡顿的定性（本次要解决的核心）**：卡顿不是单一 bug，而是现架构把一条实时流
串成了 **五段串联**，每一段都有自己的等待与复位机制：

```
iOS 突发发送(1.3–1.5×) → TS 复用(PCR/PSI/静音填充) → 回环 TCP(背压/重连/探测窗)
  → mpv demux/字节门/audio-pts 复位(d278 ≥5s) → mpv 渲染泵
```

GStreamer 方案不是"把第三段换个库"，而是 **砍掉中间两段半**：没有 TS、没有 socket、
没有字节门、没有静音填充；只剩「客户端突发 → appsrc → 解码 → 时钟同步 → 纹理」。
d278/d282/d285/d289/d311/d312/d314/d316/d317/d429/d430/d431/d537–d542 这一整串
补丁所对抗的机制，在新架构里 **不存在**。

**必须提前认账的三件事**（不是折中，是替换的工程边界）：

1. 画质能力要 **在 GStreamer 侧重造**：libplacebo 的高质量缩放与 HDR tone mapping 没有等价元素，
   方案是在自绘合成器里写 GLSL（PQ/HLG→SDR + BT.2020→BT.709 + 可选 Lanczos）。不做这件事
   就等于接受 4K HDR 发灰——**这属于 M1 交付项，不是"以后再说"**。
2. 包体必然变大：Windows 便携包 +45–70MB（解压），AppImage 预计 90–130MB。插件白名单
   与相对路径缓存是硬要求（便携"解压即用"不能破）。
3. 工期 6–8 周（单人，含真机回归）。M5 之前不封版；中途回退只认 git tag，**不做运行时双栈**。

---

## 一、代码级现状（证据，不是印象）

### 1.1 引用规模

`grep -E "mpv|Mpv|MPV|libmpv" src/` = **952 处 / 36 个文件**（d546 复测；d543 首测为 644/35，
差值是 d538–d542 时基线新增的诊断注释）。其中真正的
API 调用面集中在 8 个文件：

| 文件 | 行数 | mpv 相关命中 | 角色 |
|---|---:|---:|---|
| `src/player/mpv_bridge.cpp` | 745 | 186 | 唯一 mpv API 出入口（client + render） |
| `src/player/player_controller.cpp` | 996 | 124 | 状态机 + 全部 mpv 属性读写 |
| `src/app/render_loop.cpp` | 2298 | 50 | 渲染线程；mpv 渲染上下文 / 帧旗标 / SEH 兜底 |
| `src/player/thumb_preview.cpp` | 199 | 34 | 第二个 mpv 句柄（缩略图，落盘 jpg） |
| `src/player/url_probe.cpp` | 115 | 28 | 第三个 mpv 句柄（剪贴板可播性探测） |
| `src/cast/airplay/airplay_stream.cpp` | 815 | 26 | AirPlay 数据面（TS 复用 + 回环 TCP） |
| `src/main.cpp` | 2777 | 19 | 装配、`video_stats` 轮询、缩放/倍速/解码档转发 |
| `src/app/render_loop.h` | 395 | 11 | 渲染接口 |

### 1.2 三个 mpv 实例（必须逐一替换，不能只换主播放）

| 实例 | 初始化 | 关键配置 | 替换物 |
|---|---|---|---|
| 主播放 | `MpvBridge::init()` | `vo=libmpv`、`hwdec=auto-safe`、`vf-add=copy`（d521 花屏规避）、`demuxer-max-bytes=64MiB`、`cache-pause-wait=0.3` | `GstPlayer` + 显式管线 + GL 出帧 |
| 缩略图 | `ThumbPreview` 第二句柄 | `vo=image` 写 jpg 到磁盘（worker 无 GL 上下文） | worker 内 `appsink` 取 `GstSample`，内存编码，**不落盘** |
| 探测 | `UrlProbe` 第三句柄 | `vo=null/ao=null`、`pause=yes`，等 `FILE_LOADED` | `pipeline → PAUSED`，等 `ASYNC_DONE` + 音/视频 pad 出现 |

### 1.3 渲染链（G2 锚点：合成端只认"一张纹理"）

```
RenderLoop（独占 GL 上下文）
  frame():
    mpv_frame_pending_ ← video_needs_render()（MPV_RENDER_UPDATE_FRAME 门控）
    fbo_.ensure(stage)                     ← 容量=内容
    mpv_render_context_render → fbo        ← SEH guard 包住（驱动异常 →
                                               report_gl_crash → SW 后端）
    nvgCreateImageHandle(fbo.tex) → nanovg 合成 → blit → swap → report_swap()
  软件兜底: mpv SW 出 RGBA → glTexSubImage2D → 同一张纹理（d124/d125/d151）
```

**结论**：GStreamer 只要按同样的"新帧 → 纹理 → nanovg 句柄"节奏产出，UI 层零改动。
这是本方案可控的根本原因；也是 D2（零拷贝）必须成立的原因——4K 下 CPU 回读 12.9ms/帧
（M0 实测）会直接击穿渲染泵。

### 1.4 状态机依赖的 mpv 语义（12 项，逐项重建）

| 语义 | 现实现 | GStreamer 等价 | 风险 |
|---|---|---|---|
| 媒体就绪 | `file-loaded` | `ASYNC_DONE`（且非 `NO_PREROLL`） | 低 |
| EOF | `end-file(eof)` | `GST_MESSAGE_EOS` | 低 |
| 播放错误 | `end-file(error)` → R6 重连 | `GST_MESSAGE_ERROR`（domain/code 归一） | 中 |
| Seek 完成（R3） | `seeking` true→false | `seek` 后 `ASYNC_DONE` + 非阻塞 `get_state` | 中 |
| 时长 / 可 seek | `duration` / `seekable` | `GstQueryDuration` / `GstQuerySeeking` | 低 |
| 位置 | `time-pos` 属性事件 | `GstQueryPosition`；直播用 `clock − base_time` | 中 |
| 缓冲 | `paused-for-cache` | `GST_MESSAGE_BUFFERING` | 中 |
| 数据侧延迟（d302） | `demuxer-cache-time − time-pos` | queue `current-level-time` / appsrc 待发字节÷码率 | **高（自造）** |
| 断流（d299） | `audio-pts` 冻结 | 源侧 PTS 到达冻结（更直接） | 中 |
| 音画差（d541） | `avsync` | pad probe 自算 `audio_pts − video_pts` | **高（自造）** |
| 倍速 | `speed`（scaletempo2） | `seek(rate)` + `INSTANT_RATE_CHANGE` + `scaletempo` | 中 |
| 硬解档位 | `hwdec` 字符串 | 解码器工厂选择（见 §5.4） | 中 |
| 填充/缩放/平移 | `panscan`/`keepaspect`/`video-zoom`/`video-pan` | **删除**，改 `fit_math`（§6） | 低（净收益） |

### 1.5 遥测（16 项诊断 + 6 项观测）

`player_controller.cpp::tick()` 每秒 dump 一行 `[MPV] 延迟探针:`，字段含
`流经过 / time-pos / 接收端积压 / demuxer-cache / cache-dur / core-idle / 加载 / 开播排队 /
pause / vfps / vpts / apts / avsync / eof / vo-delayed / hwdec / 解码丢帧 / 显示丢帧 /
数据侧 / 墙钟侧 / 峰值`。

**这行日志是全部取证脚本的输入**：`tools/live_bench.py`、`tools/mirror_probe.py`、
`tests/hls_coldstart_probe.py`、`tests/seek_race_probe.py`。迁移必须先定义 `[GST] 延迟探针:`
同口径字段并同步脚本（§9），否则真机调参变盲调。

### 1.6 AirPlay 数据面（现状全链）

```
UxPlay 回调线程（Annex-B H.264 / 裸 AAC-ELD / ALAC 2/4/8）
  → AirplayStream::feed_video/feed_audio       （入 vq_/aq_，kQueueCap 丢最旧）
  → mux_thread_main（音频优先 drain → PTS → TsMuxer）
  → TsMuxer（PAT/PMT/PSI 周期 100ms、PCR 自产、音频前沿 980 tick/帧、
             静音 ELD 填充、视频落后 500ms 仅计数）
  → Channel::offer（127.0.0.1 TCP；4MiB 预缓冲；写停滞丢片；重连抑制窗）
  → mpv（demuxer-lavf-format=mpegts、cache=no、probesize 16384、
          readahead 2.0、audio-buffer 0.1）
```

这条链上有 **7 个必须靠补丁维持的不变量**：PSI 必须先于数据、探测窗 16384B、音频 PTS
单调、视频 PTS 亚帧步进、重连后等 IDR、对端不读不能判死、静音填充防 mpv ≥5s 复位。
每一条都是"因为中间有 TS 和 socket 才存在"。

---

## 二、AirPlay 卡顿：病灶链与消除对照

| 层 | 现机制 | 卡顿表现 | GStreamer 下 |
|---|---|---|---|
| 客户端 | iOS 以 1.3–1.5× 突发送 ELD/H.264 | 音频成批到达、视频帧距不均 | **保留**（源特性），但下游不再放大 |
| 复用 | TsMuxer 逐帧 PES + PCR pacing + 静音填充 | 填充与真实帧抢跑 → 音频被前推（d541/d542 棘轮） | **整层删除** |
| 传输 | 回环 TCP，写超时 250ms，4MiB 预缓冲 | 对端不读→写阻塞→主线程取锁→AppHang（d282）；重连→陈旧帧占探测窗（d430） | **整层删除** |
| 探测 | mpv lavf `probesize=16384` | PSI 不在窗内→轨道建不出→黑屏/无音（d285/d429） | **整层删除** |
| 解码/同步 | mpv 以音频为主钟；`correct_audio_pts()` 遇 ≥5s 空洞 `pts_reset` | 音频断流→播放复位→画面冻结（d278） | 音频 sink 以时钟渲染，**空洞=静音等待，不复位** |
| 渲染 | mpv render context + 帧旗标 | 4K 下 GL 上传/渲染泵过载 | GLMemory 直采，应用侧成本≈0（M0：0.002ms/帧） |

**结论**：新架构下"卡顿"只剩两个真实变量——**iOS 源突发** 与 **解码/显示吞吐**。
前者用 appsrc 水位 + 时钟同步吸收（不丢音频、不插假帧）；后者由硬解 + 零拷贝保证。

---

## 三、目标架构

### 3.1 模块与依赖

```
主线程
  DMR / AirPlay 控制面 ──► PlayerController（状态机唯一真值，不动）
                              │ IPlayerBackend（纯 C++，零媒体头）
                              ▼
                        GstPlayer（src/player/gst/）
                          ├ GstPipelineVod    显式 demux→parse→decode→GL
                          ├ GstPipelineLive   appsrc 双路（AirPlay）
                          ├ GstThumb         worker 内 appsink
                          ├ GstProbe         worker 内 PAUSED 判定
                          └ GstGlBridge      GLFW HGLRC ↔ GstGLContext

渲染线程（RenderLoop，独占 GL，接口不变）
  FrameRef{seq, GstSample*, texture_id, w, h} → nanovg 合成 → swap
```

### 3.2 目录与规则落点

| 新增 | 职责 |
|---|---|
| `src/player/player_backend.h` | 契约：事件/MediaCaps/Telemetry/FrameRef（不 include gst/mpv） |
| `src/player/gst/gst_player.{h,cpp}` | 后端实现、事件泵、状态映射 |
| `src/player/gst/gst_pipeline_vod.cpp` | 显式 VOD/HLS 管线与 pad-added 装配 |
| `src/player/gst/gst_pipeline_live.cpp` | AirPlay appsrc 双路、PTS 守卫、flush/IDR |
| `src/player/gst/gst_gl_bridge.{h,cpp}` | wrapped GL context / GLMemory 出帧 / CPU 兜底 |
| `src/player/gst/gst_media_probe.cpp` | 格式判定（URI + 首字节 + `GstTypeFind`） |
| `src/player/fit_math.h` | 纯函数：舞台/视频比例 → 四边形 |
| `src/app/media_sink.h` | cast 数据面接口（push_video/push_audio/flush），由 player 实现 |
| `cmake/gstreamer.cmake` | SDK 发现、插件白名单、运行期相对路径、打包变量 |

规则对照：`gst_*` 只出现在 `src/player/gst/`；`ui/dmr` 零 gst 头；`cast` 只依赖
`app/media_sink.h`；平台差异（WGL/EGL/HDC）只在 `src/platform/gst_gl_context_*`。

### 3.3 线程模型（严格对齐 AGENTS 规则 4）

| 线程 | 做什么 | 禁止 |
|---|---|---|
| 主线程 | `gst_bus_timed_pop_filtered(bus, 0, …)` 排空；状态转移；命令下发 | 不做阻塞 `pull_sample`、不做网络/哈希 |
| GStreamer streaming 线程 | 解码、转换、appsink `pull_sample` | 不碰 UI/状态机；只写帧槽（mutex + seq） |
| 渲染线程 | 取最新帧 → 绑定纹理 → 合成 | 不调 gst 元素方法（只读 sample/纹理） |
| UxPlay 回调线程 | `appsrc push-buffer`（`block=false`） | 不建/毁管线；PTS 守卫为每流单线程状态 |

**不建 bus watch 线程**：主线程 tick 里零超时排空，避免多一条生命周期线程。

---

## 四、五条管线

### P1 VOD / DLNA 直链（显式，不用 playbin3）

```
{curlhttpsrc | souphttpsrc | filesrc} → queue(2s)
  → {qtdemux | matroskademux | tsdemux | flvdemux | mp3parse…}   ← 由 MediaProbe 选定
  → pad-added: video/x-h264 → h264parse → decoder
               video/x-h265 → h265parse → decoder
               audio/*      → audioconvert → audioresample → sink
  → glupload → glcolorconvert → capsfilter(GLenum texture-id 的 GLMemory) → appsink
```

- HTTP 头在 `source-setup` 注入：`User-Agent`、`transferMode.dlna.org: Streaming`、
  `getcontentFeatures.dlna.org: 1`。
- 源选型：优先 `curlhttpsrc`（复用已链接 libcurl，TLS/代理/证书与更新模块一致）；
  header 能力不足则 `souphttpsrc` + 分发 glib-networking。
- 起播红线：SetURI→首帧 ≤ 现状 ×1.2（M0 显式管线 45.8ms vs mpv 54–62ms，有余量）。
- **R1 语义**：同源类型换片只 `set_state(READY)` 重配 demux/parse，不销毁整个管线；
  源类型变化才重建（≤150ms）。

### P2 HLS / 直播 URL

```
curlhttpsrc → hlsdemux → tsdemux → parse/decode → GL
                              └→ 音频 → sink
```

- `hlsdemux` 的 live playlist 判据：`duration == CLOCK_TIME_NONE` 或 `seekable=false`；
  与 d514 的"短片单复判"合并为新判据（5s 后重查 `GstQueryDuration`）。
- 起播红线 ≤3.0s；断流 3s 判死（源侧 PTS 不推进）。

### P3 AirPlay 镜像/音频（appsrc 双路）

```
video: appsrc(is-live=TRUE, format=time, stream-type=stream,
              caps=video/x-h264,stream-format=byte-stream,alignment=au[,profile=high])
        → h264parse → {d3d12h264dec|d3d11h264dec|vaapih264dec|nvh264dec|avdec_h264}
        → glupload → glcolorconvert → appsink        （零拷贝）

audio: appsrc(is-live=TRUE, format=time,
              caps=audio/mpeg,mpegversion=4,stream-format=raw,
                   codec_data=<ELD ASC f8e85000>,rate=44100,channels=2)
        → avdec_aac → audioconvert → audioresample → scaletempo → {wasapisink|pulsesink}
```

- **PTS**：沿用 d537「客户端 NTP 单偏移 + 共享零点」；`gst_segment_to_running_time`
  统一折到 running time。d542 的 250ms 分档重锚 **原样保留**，位置前移到 `push_buffer`
  之前（纯时间戳过滤器，不再有 PES/TS 概念）。
- **音频缺口**：不填假帧。GStreamer 音频 sink 按时间戳播放，缺口表现为静音等待。
- **flush（d599 修订，对齐 UxPlay）**：lib 的 `audio_flush` / `video_flush` 回调**不改动管线**，
  只记一条日志。`video_flush` 在任意一条连接销毁时都会触发（`raop.c:574`），不代表用户停止；
  UxPlay 的 `audio_renderer_flush()` / `video_renderer_flush()` 均为空函数。真实的停止
  （`conn_destroy` 到 0 / `conn_reset` / `video_reset`）仍走 `stop_streams` 拆会话。
  由此不再有"flush 后等 IDR"的闸门：iPhone 镜像流中途不发 IDR（d318），任何等 IDR 的
  闸门都是永久冻结；帧一律直送，参考链由 lib 的 IDR 与会话重建负责。
- **flush/重连**：`gst_app_src_set_flush` + 等 IDR 再送（保留 d316 语义），
  但不再有 PSI/探测窗/抑制窗。
- **延迟**：`pipeline latency` 目标 80–120ms；`appsrc max-bytes=1MiB`、
  `is-live`、`block=false`（满则丢最旧并计数）。M2 用"到达→显示"分布定档。
- **编码**：H.264 主线；HEVC 走 `h265parse` + 对应解码器（`video_set_codec` 已有事实来源）。

### P4 缩略图（worker，内存出帧）

```
uridecodebin3 → seek(FLUSH|ACCURATE) → videoconvert(RGBA) → appsink(pull one)
  → stb_image_write/jpegenc → 内存字节 → 主线程纹理
```
不落盘、不共享主管线；worker 线程独立 `GstPipeline`。

### P5 可播性探测（worker）

```
uridecodebin3 → PAUSED，等 ASYNC_DONE（≤12s）→ 判定"出现 ≥1 个音/视频 pad"
```
判定口径与现在一致（demux 成功 = 可播），错误归一后静默返回不可播。

---

## 五、关键实现

### 5.1 GL 上下文复用（M1a 已验证通过 · d546）

产品不能另开关联窗口，也不能让 GstGL 自建一个与 GLFW 无共享的上下文。**已实测跑通**，
落地顺序如下（每一步都是踩过坑之后的正确顺序，勿删改）：

1. `GstGLDisplay* display = gst_gl_display_new();`（Windows 下即为基础 display）。
2. `gst_gl_context_new_wrapped(display, (guintptr)HGLRC, GST_GL_PLATFORM_WGL,
   GST_GL_API_OPENGL)` —— 实测返回 `gl_api=opengl / gl_platform=wgl`，接受 GLFW 的 3.3 core 上下文。
   带 GL 上下文的对象在 GL 线程外构造时，HGLRC 必须已 current，否则 wrapped 建不出来。
3. **必须先 `gst_gl_context_activate(ctx, TRUE)` 再 `gst_gl_context_fill_info()`**：
   否则触发 `gst_gl_context_fill_info: assertion 'context->priv->active_thread == g_thread_self()'`，
   fill_info 直接失败（探针第一次就死在这里）。
4. 以 `gst_context_new("gst.gl.app_context")` + `gst_context_set_gl_display(GST_GL_DISPLAY_CONTEXT_TYPE)`
   两枚 context 注入管线（`gst_element_set_context`），glupload/glcolorconvert 才会复用我们的上下文。
5. **★WGL 硬约束（本次最大发现）**：`wglShareLists` 要求两个上下文都不在任何线程 current，
   否则返回 `ERROR_BUSY(0xaa)`；一旦失败，GstGL 在建流线程共享上下文时直接放弃，
   表现为 `glupload/glcolorconvert → not-linked`、**0 帧、无任何画面**。
   `gst_gl_context_activate(ctx, FALSE)` **不会**替 GLFW 释放 WGL current ——
   必须 `glfwMakeContextCurrent(nullptr)`（或 `wglMakeCurrent(NULL, NULL)`）显式放手，
   且在**管线进 PLAYING 之前**完成。结论：共享上下文建立期（首次 START）应用侧不得占 GL。
6. **★同 share group 串行约束**：同一 share group 的两个上下文不能同时在两个线程 current。
   常态安全，但实现必须遵守：应用侧只在「取帧 → 绑定 → 采样」这一小段占 GL，
   取完立即 `glfwMakeContextCurrent(nullptr)`；**禁止**把 HGLRC 长期挂在渲染线程上。
   M1b 若出现花屏/驱动异常，第一嫌疑就是这条（而非纹理格式）。
7. **★跨线程让出闸门（M2 实测补充，d548）**：直播链的首帧上传发生在**推流线程**，
   `glupload` 在那一刻才做 `wglShareLists`，主线程/控制线程无法预知具体时刻；
   仅靠渲染线程「每帧结束释放」仍会撞上 BUSY（实测直播 3 连败、VOD 却通过 —— 侥幸窗口）。
   落地：`platform::gl_yield_for_gst(true)` → 渲染线程在下一帧入口停绘并保持「不 current」，
   取帧线程收到首帧（或 1.5s 兜底超时）后清闸；直播建链前即置位（见 `gst_player.cpp` `build_live`）。

实测（`tools/gst_spike/src/glshare.cpp`，同机同 GLFW/同 GStreamer 1.26.11）：

| 解码器 | 分辨率 | 纹理有效 | 应用侧成本 avg / max | 说明 |
|---|---|---|---:|---|
| d3d11h264dec | 1080p | 90/90 | 0.101 / 0.347 ms | 硬解 + glupload 互操作 |
| avdec_h264 | 1080p | 90/90 | 0.071 / 1.882 ms | NV12 软解 + 着色器转色 |
| d3d12h264dec | 4K | 90/90 | 0.066 / 0.296 ms | 4K 硬解零拷贝 |
| avdec_h264 | 4K | 90/90 | 0.074 / 1.032 ms | 4K 软解兜底 |

像素真实性用 `glGetTexImage` 回读校验（非零方差，且随 `pattern=ball` 素材变化），
不是「拿到非 0 纹理 id 就算过」。**M1a 判据全部满足 → 硬门禁通过，可进入 M1b。**

### 5.2 帧交付

- appsink：`sync=true`、`max-buffers=2`、`drop=true`、`enable-last-sample=false`；
  `pull_sample` 阻塞在 sink 线程，只保留最新 sample（替换旧 ref）。
- 每帧写 `FrameRef{seq, sample, texture, w, h, pts}`；`RenderLoop` 只在 `seq` 变化时
  重绘视频层（等价 d50 门控）；暂停/无新帧直接复用 FBO 内容。
- 纹理朝向：GstGL 输出与 nanovg 采样约定需实测确认；必要时在合成四边形上翻 V，
  **不改** `NVG_IMAGE_FLIPY` 全局约定（d17/d18 教训）。

### 5.3 画面几何（删除全部 mpv 属性）

新增 `src/player/fit_math.h`：

```cpp
struct FitInput { int stage_w, stage_h, video_w, video_h; int mode; double zoom, pan_x, pan_y; };
struct FitRect  { float x, y, w, h; };
FitRect fit_rect(const FitInput&);   // cover/contain/stretch + 2^zoom + pan
```

- `FitMode::Auto` 的"谁宽听谁"判决从 `player_controller` 搬到 `render_loop`
  （只有它同时知道舞台与视频比例），顺带删除 d281 的 `set_stage_aspect` 跨层通道。
- 缩放/平移只改四边形，不再触发后端 reconfigure；d422/d425「属性跨 loadfile 残留」整类消失。
- 留边底色 = `Theme.stageBg`，由合成器清屏（d196 语义保留）。

### 5.4 解码器选择（零平台宏）

| 档位 | Windows | Linux |
|---|---|---|
| 0 软解 | `avdec_h264` / `avdec_h265` | 同 |
| 1 自动 | `d3d12h264dec` → `d3d11h264dec` → `avdec_h264` | `vaapih264dec` → `v4l2h264dec` → `avdec_h264` |
| 2 NVDEC | `nvh264dec` / `nvh265dec` | 同 |
| 3 DXVA2 | `dxva2h264dec` | n/a（自动回落并 WARN） |

用 `gst_element_factory_find()` 探测存在性，**不写 `#ifdef`**。选中工厂名即 `hw_name`，
徽章（d310）直接显示。硬解帧经 `glupload` 进 GL，不再需要 d521 的 `vf-add=copy`。

### 5.5 时基与同步

- 播放钟：`pipeline` 默认 `GstSystemClock`；有音频时由音频 sink 提供设备时钟。
- `av_skew`：音频 sink 的 sink-pad probe 记录最后入队 PTS；视频 appsink 记录显示 PTS；
  同一 running-time 域相减。缺失任一侧记 `n/a`，不猜。
- 直播位置：`clock_time − base_time`，不用 `GstQueryPosition`（后者在 live 上抖动大）。
- 倍速：`gst_element_seek(rate, FLUSH|ACCURATE|INSTANT_RATE_CHANGE)` + `scaletempo`；
  连续切档不 flush 解码器，3s 内 `av_skew` 收敛 ≤50ms。
- **直播追赶不再用倍速**：源侧 PTS 相对播放钟前移一个窗口（等价跳帧追赶，音频同步前移）。
  若 M2 证明 live 管线稳态不积压，整个追赶控制器删除。

### 5.6 错误与重连（R6）

`GST_MESSAGE_ERROR` → 归一为 `BackendError{domain, code, message, recoverable}`：

| GStreamer | 归一 | 动作 |
|---|---|---|
| `GST_RESOURCE_ERROR_NOT_FOUND / OPEN_READ` | Network/NotFound | R6 指数退避重连（保留现策略） |
| `GST_STREAM_ERROR_DECODE / DEMUX` | Media | 直接 STOPPED + `TransportState` 错误上报 |
| `GST_CORE_ERROR_MISSING_PLUGIN` | Fatal | 记 ERROR（打包缺插件，回归必拦） |
| `GST_RESOURCE_ERROR_READ`（直播） | Network | 重连 ≤3 次后 STOPPED |

---

## 六、逐文件改造清单（施工图）

### 6.1 新增

| 文件 | 内容 | 估行 |
|---|---|---:|
| `src/player/player_backend.h` | `IPlayerBackend` / `BackendEvent` / `MediaCaps` / `Telemetry` / `FrameRef` / `SourceHint` | 150 |
| `src/player/gst/gst_player.h/.cpp` | 生命周期、命令、bus 排空、事件映射、帧槽；**VOD / 直播 / uridecodebin 兜底三条装配函数与 GL 出帧同在此文件**（原计划拆 `gst_pipeline_*` / `gst_gl_bridge` / `gst_media_probe`，实测规模不足以拆：单文件 1100 行内、共享同一 `Impl` 状态，拆开只增跨文件样板，d550 决议合并） | 1100 |
| `src/player/fit_math.h` | 纯函数几何 | 90 |
| `src/app/media_sink.h` | `push_video/push_audio/live_flush/set_live_video_codec` 四方法（cast 数据面契约） | 40 |
| `src/platform/gst_gl_context.h/.cpp` | HGLRC/GLXContext 获取、让出/收回、跨线程让出闸门 `gl_yield_for_gst`（唯一平台宏） | 80 |
| `cmake/gstreamer.cmake` | SDK、`FR_GST_PLUGINS` 插件白名单、`fr_gst_deploy`（构建期拷贝）、`fr_gst_install`（install 期布局） | 170 |
| `tools/prune_runtime_deps.py` | `dumpbin /dependents` PE 依赖闭包裁剪（含 delay-load 段），种子 = exe + 全部插件 | 200 |
| `tools/fetch_gst.py` | 钉版下载/管理式解包（**未落地**，`tools/fetch_deps.sh` 仍指向 mpv，M5 尾项） | — |

### 6.2 重写

| 文件 | 改法 |
|---|---|
| `src/player/player_controller.{h,cpp}` | `MpvBridge` → `IPlayerBackend`；删 `get_prop`/`set_hwdec_mode` 等 mpv 语义；新增 `MediaCaps`/`Telemetry` 驱动的状态转移；`handle_*` 改调后端命令；`[MPV] 延迟探针` → `[GST] 延迟探针` |
| `src/app/render_loop.{h,cpp}` | 删 `init_render/report_swap/switch_video_backend/render_sw_frame`；改为 `take_frame()` + 纹理绑定；保留 SEH 兜底包裹"上传/采样"；`fit_math` 接管几何 |
| `src/player/thumb_preview.{h,cpp}` | 删 mpv；worker 内 GstPipeline + appsink；内存编码 |
| `src/player/url_probe.{h,cpp}` | 删 mpv；GstPipeline → PAUSED 判定 |
| `src/cast/airplay/airplay_stream.{h,cpp}` | 删 `Channel`/`TsMuxer`/mux 线程/预缓冲/PSI/重连抑制；`feed_*` 直接 `MediaSink::push_*`；保留 PTS 换算、去重、IDR 等待、诊断计数 |
| `src/main.cpp` | 装配 `GstPlayer`；`video_stats` 改后端查询；启动/退出顺序（GST 先 `gst_deinit`，渲染线程先停） |
| `CMakeLists.txt` | 移除 `mpv_bridge.cpp`、`MPV_LIBRARY/MPV_DLL`、POST_BUILD；引入 `gstreamer.cmake` |
| `cmake/packaging.cmake` | deb 依赖 → `gstreamer1.0-plugins-{base,good,bad,libav}`；描述文案 |
| `.github/workflows/release.yml` | Windows 安装/缓存 GStreamer；四件包齐发校验 |

### 6.3 删除（终态零残留）

| 文件 | 行数 | 为什么 |
|---|---:|---|
| `src/player/mpv_bridge.{h,cpp}` | 940 | 被 `gst_player` 取代 |
| `src/cast/airplay/ts_muxer.{h,cpp}` | 737 | 不再有 TS |
| `src/platform/stream_local.{c,h}` | 409 | 不再有回环 socket |
| `third_party/mpv/`、`tools/fetch_mpv.py` | — | 构建依赖移除 |
| `tools/mpv_load_probe.py` | — | 由 `gst_load_probe.py` 取代 |

保留并复用：`audio_wrap.{h,cpp}`（ELD ASC `f8 e8 50 00` / ALAC cookie → caps `codec_data`）、
`annexb_scan.h`（flush 后 IDR 判定）。

---

## 七、构建 / 打包 / 便携

- **Windows**：`GSTREAMER_ROOT`（MSVC x86_64）→ include + `lib/gstreamer-1.0/*.lib`；
  POST_BUILD 复制 core/base/app/video/audio/pbutils + glib/gobject 闭包 + **插件白名单目录**。
  **SDK 获取（d560）**：`python tools/fetch_gst.py` 下载官方 devel MSI 并 `msiexec /a` 解包到
  `third_party/gstreamer/1.0/msvc_x86_64`（`cmake/gstreamer.cmake` 的候选路径，CI 不必传
  `-DGST_ROOT`）；`tools/fetch_deps.sh` 已接线，Windows 构建一条命令可复现。
- **GIO TLS 模块（d558，随包必备）**：`lib/gio/modules/gioopenssl.dll` 必须随包（缺了所有
  https 源 60ms 内失败）；启动前 `GIO_MODULE_DIR`/`GIO_EXTRA_MODULES` 指向 `<exe>/lib/gio/modules`，
  链接 `gio-2.0`；`init()` 打 `TLS 后端=GTlsBackendOpenssl 支持TLS=是` 自检。
- **便携铁律**：`GST_PLUGIN_SYSTEM_PATH` = `<exe>/lib/gstreamer-1.0`；
  `GST_REGISTRY` = `<exe>/gstcache/registry.bin`；`GST_PLUGIN_SCANNER` = 同目录。
  否则写 `%LOCALAPPDATA%`，破坏"解压即用"与单实例清理。
- **构建预设（d560）**：`CMakePresets.json` 的 `win-msvc-airplay`（`build-ap/`，`FR_AIRPLAY=ON`），
  真机联调一律用它；`win-msvc` 为 DMR-only 开发构建。
- **插件白名单**（初版）：`coreelements, playback, typefindfunctions, app, videoconvertscale,
  videorate, audioconvert, audioresample, audiorate, volume, autodetect, wasapi/pulse/pipewire,
  isomp4, matroska, mpegtsdemux, mpegaudioparse, id3demux, flv, hls, soup/curl,
  videoparsersbad(h264parse/h265parse), libav, d3d11/d3d12/va/v4l2/nvcodec, opengl, glcolorconvert,
  scaletempo, audioparsers, ogg/vorbis/flac, wavparse`。
  **排除 `gst-plugins-ugly`**（GPL 污染；本工程已因 UxPlay 为 GPLv3，但 ugly 仍按 R7 排除）。
- **体积**：Windows ZIP +45–70MB / AppImage 90–130MB；`CPP_REWRITE_PLAN` §5 M6 的
  "25–35MB"验收值同步改写。
- **CI（d560）**：`tools/fetch_deps.sh` 已接 GStreamer SDK（Windows）+ 系统包（Linux）；
  `.github/workflows/release.yml` 的 apt 列表换成 gstreamer 开发/插件包，缓存键纳入
  `tools/fetch_gst.py` 与 `cmake/gstreamer.cmake`。
- **打包自检（d560）**：`tools/package_windows.sh` 的内容清单必须含
  `lib/gio/modules/gioopenssl.dll`；`prune_runtime_deps.py` 把子目录 DLL（插件 + gio 模块）
  一并当种子做依赖闭包，动态加载的 ssl/crypto 不会被误删。

---

## 八、里程碑（可验收）

| # | 交付 | 完成判据 | 估时 |
|---|---|---|---|
| **M1a** | GL 上下文复用 PoC（wrapped HGLRC / EGL） | **✅ 2026-11-29 已通过（d546）**：wrapped WGL 句柄可用，4 档解码器 × 1080p/4K 纹理 100% 有效、像素经回读校验为真、应用侧 0.066–0.101ms/帧。三条硬约束见 §5.1 | 已完成 |
| **M1b** | 契约 + `GstPlayer` + VOD 显式管线 + 状态机接线 + `fit_math` | **✅ 2026-11-29 本地验收通过（d547）**：`test_av.mp4`（720p30 + AAC 双声道）双支路建起、`TRANSITIONING→PLAYING`、seek 55ms、暂停/停止 + 进度快照；`test1080.mp4` 1080p 纹理就绪。**未做**：mkv/ts/mp3/aac 全格式矩阵、六不变量单测 | 已完成（部分矩阵待补） |
| **M2** | AirPlay appsrc 双路 + PTS 守卫 + 删 TS/回环 | **🟡 真机已出画（d553/d557）**：iPhone 镜像 1080×884 h264+aac-eld 硬解出画；首帧 IDR 预滚（管线未建不丢 SPS/PPS/IDR）、镜像抢占旧会话、让出闸门 2s 上限、留边不再平铺第二份画面；**待验**：有声、积压 ≤1.0s、`av_skew` ≤50ms、30 分钟不漂 | 进行中 |
| **M3** | HLS/直播 + 音频格式 + seek/倍速/音量 + 遥测/脚本 | 直播 ≤3s 起播；seek R3 竞态全绿；`[GST] 延迟探针` 脚本可复现 | 1 周 |
| **M4** | 缩略图（内存）+ 可播性探测 | 悬停延迟 ≤ 现状；探测判定与现状一致 | 3 天 |
| **M5** | 画质补齐（GLSL tonemap/缩放）+ 打包/CI/Linux + 删 mpv + 四件包 + 规格收口 | **🟡 Windows 侧已通（d549/d558/d560）**：install 布局 + PE 依赖裁剪实测 155MB→35.9MB（43 个 dll + 8.3MB 插件）；GIO TLS 模块随包并自检；`tools/fetch_gst.py` 让 SDK 获取可复现，CI apt/缓存键已换 GStreamer，打包自检加 `lib/gio/modules/gioopenssl.dll`。**未做**：Linux deb/AppImage 实跑（vm1）、GLSL tonemap、源码注释里的 mpv 历史字样清理 | 进行中 |

**顺序铁律**：M1a 不通过（拿不到可用 GLMemory 纹理）→ 停下来改方案，不进入 M1b；
M2 未过真机 → 不进入 M3；M5 未删 mpv → 不算完成。

---

## 九、遥测与证据脚本（先定义，再迁移）

新日志行：`[GST] 延迟探针: ...`，字段映射：

| 旧字段 | 新来源 |
|---|---|
| `流经过` | 源侧首帧墙钟 → 当前墙钟 |
| `time-pos` | `GstQueryPosition`（VOD）/ `clock−base`（live） |
| `接收端积压` | `流经过 − time-pos` |
| `demuxer-cache` | queue `current-level-time` 之和 |
| `数据侧` | `demuxer-cache − time-pos` |
| `墙钟侧` | `流经过 − demuxer-cache` |
| `vpts` / `apts` | appsink 末帧 PTS / audio sink probe PTS |
| `avsync` | `apts − vpts`（同 running-time 域） |
| `vfps` | 渲染线程 1s 上传/采样帧数 |
| `hwdec` | 选中解码器工厂名 |
| `解码丢帧` | `GST_MESSAGE_QOS` + 解码器统计（允许缺省） |
| `显示丢帧` | appsink `drop=true` 丢弃计数 |
| `core-idle` / `vo-delayed` | 删除（无对应语义） |

同步修改：`tools/live_bench.py`、`tools/mirror_probe.py`、`tests/hls_coldstart_probe.py`、
`tests/seek_race_probe.py`；新增 `tools/gst_load_probe.py`。

---

## 十、验收矩阵

- **协议**：`DMR_SOAP_SPEC` §7 全绿（六不变量 + R1–R7、Seek 竞态、GENA、多网卡）。
- **格式**：mp4(H.264/HEVC)、mkv、ts、flv、m3u8(直播/点播)、mp3/aac/flac、AirPlay 镜像/音频、ALAC。
- **交互**：暂停恢复、seek、重复 URI、Stop 60s 快照、NextURI 连播、断网重连、画中画、全屏、换肤、区域重绘。
- **平台**：Windows 10/11（Intel 核显 + NVIDIA 双显卡，复验 d353）、Linux X11/Wayland、deb/AppImage/ZIP。
- **硬红线**：
  1. 4K60 主路径 ≥58fps，应用侧 ≤2ms/帧；
  2. AirPlay 稳态积压 ≤1.0s、`av_skew` ≤50ms、30 分钟无 >200ms 冻结；
  3. DLNA 起播 ≤ 现状×1.2，HLS ≤3.0s；
  4. 终态二进制与仓库 **零 mpv 符号/零 libmpv 依赖**；
  5. 四件安装包同批发布。

---

## 十一、风险与处置（不设"回退到 mpv"）

| 风险 | 处置 |
|---|---|
| GL 上下文共享不通 | M1a 一票否决；改 EGL/ANGLE 或 GstGL 自建共享上下文 + blit，仍零拷贝 |
| 4K 解码吞吐不足 | 硬解优先 + 零拷贝；必要时 NV12 双平面纹理 + 自写 shader（不做 CPU 回读） |
| HDR 发灰 | M5 在合成器实现 PQ/HLG→SDR + BT.2020→BT.709（GLSL），对照截图验收 |
| AirPlay 源突发 | appsrc 水位 + 时钟同步；不丢音频、不插假帧；PTS 守卫保留 d542 |
| Linux 未验 | M5 单独 spike（DMABUF/EGL），不与 Windows 结论混用 |
| 包体 | 插件白名单 + 相对路径缓存；体积写进验收值 |
| 工期 | 按里程碑硬门禁；M5 前不封版；回退只认 git tag |

**代价清单（已接受）**：作废 d279/d285/d312/512（lavf 探测窗）、d322–d325（倍速追赶）、
d521（vf-add copy）、d124/d125/d151 的大部分（libplacebo GL 降级链）、d536–d542 的
TS 复用与静音填充（PTS 生成与守卫保留）。这些不是"损失"，是新架构下不再需要的补丁。

---

## 附录 A：M0 实测数据（判据来源，勿重复测）

| 红线 | 实测 | 判定 |
|---|---|---|
| CPU 回读 4K30 | 9.32ms（p99 15.1）；真实码流 12.87ms（p99 27.9）；4K60 仅 50.8fps | **否决为主路径** |
| GLMemory 零拷贝 | 0.002ms/帧；4K60 59.36fps；d3d12+GL 4K30 29.4fps | **主路径通过** |
| live 起播 / 到达→显示 | 0.884s / p50 0.757s、p99 0.759s；无累积漂移 | 通过（无余量） |
| VOD 起播 | mpv 54–62ms；playbin3 634–680ms（✗）；显式管线 45.8ms（✓） | playbin3 否决 |
| av_skew（短时） | max 6.01ms | 通过（长跑待 M2） |

环境：GStreamer 1.26.11 msvc_x86_64（管理式解包，不写注册表）、MSVC 14.44、Windows。
测量工具：`tools/gst_spike/`（zero product impact）。

## 附录 B：开工顺序（第一周）

1. `cmake/gstreamer.cmake` + `tools/fetch_gst.py`：把 SDK 接进主工程（仍不链 mpv 的移除）。
2. `player_backend.h` 契约（先冻结签名，后续只加不改）。
3. `platform/gst_gl_context` + `gst_gl_bridge`：M1a PoC，出图验证。
4. `gst_player` + VOD 单管线：本地 mp4 → 纹理 → 合成。
5. 接入 `PlayerController`，跑 R1/R2/R3 单测；再扩格式。

> 施工期间仓库保持可编译：`FR_PLAYER_BACKEND=mpv|gst` 只是迁移脚手架，
> **M5 删除 mpv 时一并删除该开关**，终态不存在双后端。

## 附录 C：M1a 实测（d546，勿重复测）

工具：`tools/gst_spike/src/glshare.cpp`（复用产品同一 GLFW 静态库 + 同版 GStreamer 1.26.11
+ 同一台机器 Intel RaptorLake-S 核显，GL 3.3.0 Build 32.0.101.7088）。

```
[GLSHARE] wrapped_ok=1 gl_api=opengl gl_platform=wgl
[GLSHARE] probe frame=0 tex=5 mean=0.1 var=36.1 readback_ms=10.28 glerr=0x0
[GLSHARE] result=PASS frames=90 fps=26.71 tex_ok=90 tex_bad=0 w=1920 h=1080
          first_frame_s=0.371 app_cost_avg_ms=0.101 app_cost_max_ms=0.347
```

复现命令（注意：`filesrc location` 必须用正斜杠，反斜杠经 PowerShell→cmd 会被吞）：

```powershell
$root='build\gst_spike\gst\PFiles64\gstreamer\1.0\msvc_x86_64'
$env:PATH="$root\bin;$env:PATH"
$env:GST_PLUGIN_SYSTEM_PATH_1_0="$root\lib\gstreamer-1.0"
$env:GST_REGISTRY='build\gst_spike\registry.bin'
build\gst_spike\out-m1a\glshare.exe media/v1080.mp4 --dec d3d11h264dec --frames 90 --readback-every 30
```

三条判据（缺一不可）：`tex_bad==0`（纹理在应用上下文里合法）、`var_max>1`（真像素，
不是空纹理）、`app_cost_avg_ms<=2`（零拷贝成立）。
**未覆盖**：Linux（EGL/EGLImage 另测）、窗口 resize 期间的重建、GPU 与 UI 同帧争用下的长跑稳定性
（M1b 首周用产品渲染泵连续跑 30 分钟）。
