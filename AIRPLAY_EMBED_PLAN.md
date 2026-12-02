# FlashRec 内嵌 AirPlay（UxPlay lib）实施方案 v2（文件级规划）

> 状态：**定稿 —— 五项拍板+会话互斥已于 2026-09-29 落定（见 §15 终版），随 v0.6.0 台账开工**。
> 交付模式（用户拍板）：**全量开发一次到底**（M0→M4 不分段停等），停下时 = 全部规划完成可测；
> 中途真机配合点（M0.5 spike 抓帧 30s / M1 / M2 / M3 验收）随进度插入。
> 台账 d266（v0.6.0）。规划文件自归档分支 `archive/translate-line-v0.6.0` 检回修订。
> 基线：main HEAD `5eea55e`（= v0.5.3 代码态，行号引用仍以 c91ab5f 实测为准 —— 两态代码等价）。
> 输入依据（2026-09-20 三路并行分析）：
> - ① UxPlay 深挖：`D:\dev\UxPlay`（master@57ea834，与上游一致、无本地改动）；
> - ② FlashRec 现状逐文件核实：HEAD c91ab5f，文内行号全部实测；
> - ③ 上轮实施备份盘点：`D:/FlashRec-0.6.0-work-backup-20260920-172350/`（worktree 228 文件 + 90KB 已跟踪补丁）。
> 历史文档（只作参考，不再作为实施方案）：
> - v1 方案存档：`D:/FlashRec-0.6.0-plan-backup-20260920-173312/AIRPLAY_EMBED_PLAN.md`
> - 上轮决议备份：备份目录内 `ledger/v0.5.4.md`（d230–d235）与 `ledger/v0.6.0.md`（d236–d249）
> 冲突裁决：与 `CPP_REWRITE_PLAN.md` / `DMR_SOAP_SPEC.md` / `AGENTS.md` 冲突时，先修订本文与 AGENTS.md，再动代码。

---

## 0. 结论摘要

1. **边界沿用 v1**（用户指定"参考源规划的边界"）：新增顶层模块 `src/cast/`（契约头 + AirPlay 适配器）；UxPlay `lib/` 纯协议库进 `third_party/uxplay`，由 `cmake/uxplay.cmake` **自建静态库（不用上游 CMakeLists）**；gstreamer 渲染层整体抛弃，复用 mpv 管线与全部 UI；高频数据回调不走 EventBus（回环 TCP 直喂 mpv）；构建开关 `FR_AIRPLAY`。
2. **上轮两个"未解"问题本轮全部钉死根因**（§2），v2 的实质增量就是对应的两处修正：
   - **F1（视频黑屏）**：UxPlay 上游回归 bug —— `client_time_received` 全仓库无任何置位点 ⇒ `ntp_time_local` 恒 0。修复 = 构建期锚点补丁恢复置位 + 适配器首帧非 0 硬校验。
   - **F2（音频无声）**：上轮"自包装 LOAS/LATM"与 UxPlay 实际交付格式错配（lib 给的是**裸 AAC-ELD 帧**、从不封装；ELD 每帧三发需按 seqnum 去重）。修复 = 音频路线 spike 决策门（§7），先验证再进 M1。
3. **备份完成度远超此前记载**：`airplay_source.cpp`（652 行）、`airplay_stream.cpp`（500 行）均已写完；MSVC 兼容四件套、请求原文收件箱、本地复现工具链全部就绪且验证过。推荐实施路径 = **备份回收 + F1/F2 定点修复 + 里程碑真机验收**（§13，拍板点 D3）。
4. **验收纪律升级**：每个里程碑退出标准一律以**真机确认**为准（编译过/位流模拟过不算修复，用户明确纠正过）；黑屏类问题以**像素回读**三态为准（fps/进度/日志不算证据，d151 铁律）。
5. **2026-09-29 定稿拍板（§15 终版）**：
   - **D1 时基 = 音频采样域主钟（方案 C，用户拍板）**：音频 RTP timestamp 即采样计数、逐包自足 → PTS 直推、天然连续；视频帧头自带 NTP 域时间戳（raop_rtp_mirror.c:321/331 恒有效）→ 以"远端域内差值"取点，**一次锚定永不漂移**。原 A（UxPlay NTP 标志补丁）/B（remote+锚定）之争消解：F1 锚点补丁仍做（视频流健康判定需要），但不再承担时基准绳。原 A/B 的漂移问题降维为 jitter buffer 水位管理（音频域丢 20ms 无感）。
   - **三层缓冲定稿**：①接收重排（seqnum 数据驱动即时推进 + 每包 50–100ms 超时判丢，500ms 为乱序容量天花板非延迟）②音频 jitter buffer（起播 200ms，`airplay.audio_buffer_ms` 可配；欠载插静音、过载丢最老块+锚点前移）③视频不设独立缓冲（mpv 自带，丢了就丢）。
   - **会话互斥（新增拍板）**：DLNA/AirPlay 双协议常驻监听，**任意新投屏无条件接管**（不看当前在投谁、不询问），后到即最新播放内容。
   - **A/V 配对归属 mpv**：适配器只做"序、表、速"三件事；音画对齐（视频早等/晚丢）用 mpv 原生 audio-master，重造 = 0。
   - **不做清单（一期纪律）**：自适应 jitter buffer 不做（先固定水位摸手感）；时钟微调变速不做；适配器内不做 A/V 逐包配对循环。
   - **D3 = 从零重写（实现层面）**：重写 src/cast 适配器与全部接线；**结构照抄备份验证过的骨架**（回环流/回调表/状态机分层），MSVC 坑对照备份清单逐项防；UxPlay lib 仍第三方引入（pin 57ea834）+ F1 锚点补丁——不在重写范围。
   - **D5 = 版本 0.6.0**（翻译线已归档让渡编号）；**D4 = GPLv3 确认延续**。
   - **M1 = 第一个用户验收点**（纯音频出声）；0.6.0 一版到底，M4 四件齐发。

---

## 1. 与 v1 的边界对照（沿用 / 修正）

| # | 边界议题 | v1 划法 | v2 处置 |
|---|---|---|---|
| B1 | 模块边界 | `src/cast/` 顶层模块（cast_contract.h + cast/airplay/） | **沿用**（§4.2） |
| B2 | 第三方边界 | UxPlay lib 进 third_party、自建静态库、不用上游 CMake | **沿用**；源清单已核实（30 个 .c，§4.1） |
| B3 | 渲染边界 | 抛弃 gstreamer，mpv 全项目唯一解码/渲染 | **沿用** |
| B4 | 数据面 | 回环 TCP（platform/stream_local）直喂 mpv；高频不走 EventBus | **沿用**；音频封装细节 F2 修正 |
| B5 | 控制面 | 30 回调 → DmrCommand / snapshot / AirplayEvent 第四队列 | **沿用**；两处线程/断言事实修正（§6） |
| B6 | UI 边界 | 前端完全共用，仅 4 处小改 | **沿用**（行号已核实，§4.4） |
| B7 | 依赖方向 | cast→app、cast→platform；禁 cast↔dmr/player/ui | **沿用**（AGENTS.md 规则 2 修订随实施提交） |
| B8 | 多网卡 | 预写 `airplay_multi_if.cmake` | **修正**：只测不补——d247 实测达标；Windows 用 mdnsd 后端免额外 DLL |
| B9 | PTS 时基 | 依赖 `ntp_time_local`，未验真值，恒 0 也继续播 | **修正**：F1 锚点补丁 + 非 0 硬校验 |
| B10 | 音频封装 | 自包装 LOAS/LATM 直接上真机 | **修正**：spike 决策门（§7） |

---

## 2. 本轮分析钉死的两个真根因

### 2.1 视频 PTS 全 0 ⇒ 黑屏（上轮"未解问题"）

- **现象**（d249 之后仍黑屏）：适配器输出的视频 PTS 恒 0。
- **根因链**：PTS 取自 `ntp_time_local` → `raop_ntp_convert_remote_time()`（raop_ntp.c:978-986）开头 `if (!raop_ntp->client_time_received) return 0;` → **该标志全仓库只有初始化为 false，没有任何地方置 true**（raop_ntp.c:97/446/966/979/992 五处出现全部核实）。
- **上游考古实锤**：提交 `4bfa594`（"Extensive NTP rewrite, to work with kernel timestamps"）重写时把原置位语句删了且无等价物 —— **master@57ea834 上无论客户端行为如何，convert 恒返回 0**。不是"客户端没发 timing 包"：新 NTP 模型是 **UxPlay 主动轮询客户端**（SETUP#1 请求 bplist 的 `timingPort` = 客户端 NTP 服务端口，raop_handlers.h:873-907；我方端口只在应答 bplist `"timingPort"` 键回给客户端，:934-935），收发本身正常，只是标志位丢了。
- **v2 修复（F1）**：
  - 主案：构建期锚点补丁在首个有效 NTP 响应处置 `client_time_received = true`（锚点候选：raop_ntp.c:739 `!bogus_ntp_packet && !duplicate_ntp_packet` 分支，或 :1008 `have_fixed_offset` 建立处；实施时按"锚点唯一命中"纪律定稿）。
  - 兜底（uxplay.cpp:2372-2431 同款）：不用 `ntp_time_local`，改 `ntp_time_remote + 首帧锚定偏移`。注意：镜像流 `ntp_time_remote` 来自**镜像包头自带时间戳**（packet[8:16] 小端 Q32.32，raop_rtp_mirror.c:321/331），与 NTP 会话无关、恒有效；但缺同步修正，仅作 F1 被真机证伪时的替代（拍板点 D1）。
  - 加固：`airplay_stream` 首帧 `ntp_time_local == 0` ⇒ 判 NTP 未建立：延迟投流 + `[AIR] ERROR` 日志，**禁止带病播放**（上轮"恒 0 也继续播"正是黑屏被拖延发现的根源）。

### 2.2 音频 frame length mismatch（d249 修 6 位后仍未通过）

- **事实**（UxPlay 深挖）：`audio_process` 收到的是**解密后的裸 AAC-ELD/ALAC 帧，无任何容器头**（raop_rtp.c:667；AES-CBC 整块解密 raop_buffer.c:116-137）；**lib 内没有任何 LOAS/LATM/ADTS 封装代码** —— GStreamer 侧靠 caps 传参：`stream-format=raw` + `codec_data=f8e85000`（ELD ASC，audio_renderer.c:61-68）。
- **错配**：上轮把裸 ELD 帧自包装成 LOAS AudioSyncStream 喂 lavf：① `numSubFrames` 写 4 位（d249 已修 6 位）；② **ELD 每帧三发**（raop_rtp.c:573-575 注释，seqnum 序列 0 0 1 0 1 2 …），不去重则帧边界/长度语义全乱 —— 与 "frame length mismatch 136 << 2259" 症状吻合。
- **v2 修复（F2）**：不再"包装完直接上真机"，改为 **spike 决策门**（§7）：真机抓帧落盘 → 离线用 mpv_load_probe 验证候选路线 → 通过才进 M1。候选 B1（LOAS 修正版）、B2（TS + LATM PES stream_type **0x11** —— v1 文本误写 0x0f，0x0f 是 ADTS）。"裸帧 + extradata 直喂 lavf"无原生通道（ADTS 装不下 AOT39），已否决；CAF+kuki 列 B4 备选。

---

## 3. 总体架构（沿用 v1 §2，要点重述）

```
iPhone ──mDNS(mdnsd)──▶ UxPlay lib(httpd/ntp/rtp/mirror 四线程)
                            │ 控制类回调                 │ 高频数据回调
                            ▼                            ▼
                     publish_dmr / AirplayEvent     直写回环 TCP(stream_local)
                            │                            │
   src/main.cpp 主循环 ◀──── EventBus                       ▼
   (drain_airplay / tick)        │                 mpv loadfile(tcp://127.0.0.1:p)
                            src/cast/airplay            │
                     (airplay_source 门面 + airplay_stream 数据面)   mpv 唯一解码渲染 → 既有 UI 全套
```

- 依赖方向（AGENTS.md 规则 2 修订）：新增 `cast → app`、`cast → platform`；禁 `cast ↔ dmr / player / ui` 不变；mpv API 仍只在 src/player（规则 4）；平台宏仍只在 src/platform（规则 5，`stream_local.c` 同 `net_if.c` 先例）。
- 线程表：

| 线程 | 来源 | 职责 |
|---|---|---|
| lib httpd | UxPlay（**单线程 select**，httpd.c:699） | RTSP/HTTP 信令；控制回调 → publish（**必须快速返回**，阻塞卡全部信令） |
| lib ntp | UxPlay（raop_ntp.c:894） | 主动轮询客户端 timing 端口（无宿主回调） |
| lib rtp | UxPlay（raop_rtp.c:727） | audio_process 等高频 → 直写回环 socket |
| lib mirror | UxPlay（raop_rtp_mirror.c:928） | video_process 等高频 → 直写回环 socket |
| 主线程 | FlashRec | `airplay.tick()`（心跳看门狗 + snapshot 轮询）+ `drain_airplay()` |
| 渲染线程 | FlashRec | 不感知 AirPlay（只看到新 SetUri 会话） |

---

## 4. 文件级清单

### 4.1 third_party 与构建层

| 文件 | 处置 | 说明 |
|---|---|---|
| `third_party/uxplay/` | 已在位 | master@57ea834，与 D:\dev\UxPlay 同版；上游文件零改动（F1 走构建期锚点补丁） |
| `third_party/vcpkg/` | 已在位 | openssl 3.6.4 + libplist 2.7.0（installed/x64-windows，DLL 齐） |
| `third_party/pthreads4w/` | 已在位 | 用 **DLL 版 pthreadC3**（静态库与 /MD 不匹配，d238 实锤） |
| `cmake/uxplay.cmake`（319 行） | 回收 | 静态库 **30 个 .c 显式清单**（lib 根 20 + playfair 5 + llhttp 3 + mdnsd 2；dns_sd 不编）；MSVC shim 构建期生成（§4.1.1）；定义 `NOHOLD / PLIST_230 / OPENSSL_API_COMPAT=0x10101000L`；导出 `FR_AIRPLAY_SOURCES` / `FR_AIRPLAY_DLLS` |
| `cmake/uxplay.cmake` 追加 | **新增（F1）** | raop_ntp.c 锚点补丁段（复用 `fr_patch_toggle_file`），随 FR_AIRPLAY 开关启用/还原 |
| `cmake/airplay_inbox.cmake`（176 行） | 回收 | 请求原文收件箱，两锚点打在 lib/httpd.c（httpd_thread 定义前 + http_request_add_data 调用前）；默认 OFF；端到端已验证（d243） |
| `cmake/pupnp_patch_util.cmake` | 回收修改 | d242 通用化 `fr_patch_toggle_file`（pupnp 13 锚点幂等已回归） |
| `cmake/deps.cmake` | 修改 | `option(FR_AIRPLAY ... OFF)` + `include(uxplay.cmake)` |
| `CMakeLists.txt`（根） | 修改 | FR_AIRPLAY 分支：FR_SOURCES 追加 cast + stream_local + applink.c；链接 uxplay_airplay；Windows install 追加三 DLL（§10） |
| `build/` `build-rel/` | 清理重配 | 残留 0.6.0 陈旧 .obj 与 `fr_airplay_shim/`，需重新 configure |
| `tools/fetch_deps.sh` | 修改 | AirPlay 段：uxplay/vcpkg 就位检测 + 指引（依赖实际已装好） |

#### 4.1.1 MSVC 兼容四件套（uxplay.cmake 构建期生成，第三方源码零改动 —— d238 实锤，全部回收）

1. `/FI` 强制包含头：**先 include \<stdio.h\>** 抢在第三方 compat.h 定义 snprintf 宏之前（否则 ucrt C1189，`-Dsnprintf=snprintf` 无效）；补 `ssize_t`/`SOL_TCP`/`clock_gettime`。
2. `threads.h` shim：`#define THREADS_H` 抢占 include guard（第三方引号包含、源文件目录优先，路径顶不掉只能让原文件空转）；句柄改**指针槽位**（pthreads4w 的 pthread_t 是结构体，mdnsd 的 `thread=0`/`!thread` 是标量用法会 C2440）。
3. **★★ 互斥量懒初始化**：UxPlay 多处 calloc 出的结构体从不调 MUTEX_CREATE，而 pthreads4w 的 `pthread_mutex_t` 是指针、零值即 NULL ⇒ `MUTEX_LOCK/COND_SIGNAL` 懒初始化、`UNLOCK/DESTROY` 加空判 —— **这是上轮"启动即崩 0xC0000005（访问地址 0x8）"的真凶**。
4. `applink.c`（vcpkg buildtrees 的 ms/applink.c）编进 exe（否则 libcrypto 读 PEM 启动即退 `no OPENSSL_Applink`）。

### 4.2 新增 `src/cast/**`（契约头 + 5 组适配器，约 2200 行）

| 文件 | 行数（备份实测） | 职责 | 状态 |
|---|---|---|---|
| `src/cast/cast_contract.h` | 31 | 投屏源契约文档头（三通道 + 回流 URI 前缀常量 `tcp://127.0.0.1:`） | 备份完整 |
| `src/cast/airplay/airplay_source.h/.cpp` | 112 + 652 | 控制面门面：start/stop/tick + 30 个静态回调转发 + 心跳看门狗 + 会话状态机 | 备份完整 |
| `src/cast/airplay/airplay_stream.h/.cpp` | 164 + 500 | 数据面：通道管理、预缓冲、PTS 换算、复用线程、`FR_AIRPLAY_TS_DUMP` 落盘 | 备份完整，**F1/F2 落点** |
| `src/cast/airplay/audio_wrap.h/.cpp` | 48 + 145 | 裸音频帧容器包装（LOAS/CAF/ADTS；6 位修复已在 :61） | **F2 spike 后定形** |
| `src/cast/airplay/ts_muxer.h/.cpp` | 73 + 298 | 最小 MPEG-TS 复用器（PCR 自产、静音填充、双 PID） | 备份完整 |
| `src/cast/airplay/client_registry.h/.cpp` | 40 + 136 | pair-pin 注册表（airplay_clients.json 原子写） | 备份完整 |

**airplay_source 启动序列**（逐行对照 uxplay.cpp，顺序敏感）：
`ntp_global_init()`（Windows QPC，必须先调）→ `dnssd_init(name, mac, pin_pw)` → `raop_init(&cbs)` → **`raop_set_log_callback/level`（必须紧跟 raop_init —— logger.c:111 的 assert 在未注入回调时任何日志即 abort）** → `raop_init2(nohold=1, mac字符串, keyfile=app_data_dir()/airplay.pem)` → `raop_set_plist`×N（1920×1080/60fps/30maxFPS 等）→ `raop_set_tcp_ports/udp_ports`（0=动态）→ `raop_start_httpd` → `raop_set_port` → `raop_set_dnssd` → `dnssd_register_raop/airplay`。失败逐级回退，仅 WARN 不致命（同 dmr.start）。

**适配器硬性纪律**（UxPlay 深挖结论，写进 cast_contract.h）：
1. 回调数据是临时所有权 —— **返回前同步拷贝**（lib 在回调返回后即 free，raop_rtp.c:668 / raop_rtp_mirror.c:557）；
2. httpd 单线程 select：全部信令回调**必须快速返回**；
3. 回调来自 httpd/rtp/mirror 三线程：控制面走 EventBus，数据面直写回环 socket（每流单写者）；
4. ELD 音频按 **seqnum 去重**（每帧三发）；`00 68 34 00` no-data 包 lib 已过滤（raop_buffer.c:176）；
5. 解密自检：合法 ELD/ALAC 帧首字节 ∈ {8c,8d,8e,80,81,82,20}（raop_buffer.c:139-150）；
6. `video_set_codec` 必须实现（mirror 路径 assert，raop_rtp_mirror.c:591）；
7. NOHOLD 编译期单客户端（第二个客户端踢第一个）；
8. lib 内 `exit()` 热点登记（crypto.c:56、pairing.c:250/316/335/355、raop_rtp_mirror.c:440 等）—— 分配失败即退，M4 评估是否补丁改造；
9. video_process 输入已是 **Annex-B**（NAL 长度前缀→`00 00 00 01` 已由 lib 完成）且 **SPS/PPS 已前置** —— 适配器不再处理 H.264 语法。

### 4.3 新增/扩展 `src/platform/`

| 文件 | 处置 | 说明 |
|---|---|---|
| `src/platform/stream_local.h/.c` | 新增（54+316，回收） | 本机回环 TCP 服务端，纯 C，只绑 127.0.0.1，backlog=1；API：`fr_stream_listen/accept/write/close`；平台宏仅此文件（规则 5 例外，同 net_if.c 先例） |
| `src/platform/net_if.h/.c` | 修改 | `FrNetIf` 加 `mac[6]/has_mac`；新增 `fr_net_if_hwaddr()`（Win=GetAdaptersAddresses PhysicalAddress；Linux=AF_PACKET/AF_LINK）—— AirPlay device_id 需要 MAC（当前 HEAD 确认无此 API，需新增） |

### 4.4 修改既有文件（行号 = HEAD c91ab5f 实测）

| 文件 | 改动 | 位置 |
|---|---|---|
| `src/app/event_bus.h` | `CastSource{Dlna,AirPlay}` 枚举；DmrCommand 加 `source/title/load_format` + `Type::AddAudioTrack`；PlaybackSnapshot 加 `source`；**第四条独立队列 `AirplayEvent`**（Pin/ClientConnected/ClientDisconnected/MirrorStarted/MirrorStopped，容量 16 丢最旧）+ publish/drain | DmrCommand :42–56（枚举 :43–46）、snapshot :22–39、新队列照 casts_ 模式 :112–123；**勿动 events_（:108-110 单消费者警告）** |
| `src/dmr/soap_util.cpp` | publish 处补 `cmd.source = CastSource::Dlna`（1 行） | :44–58 lambda |
| `src/app/config.h/.cpp` | `log.airplay_inbox` + `airplay.*` 12 键（§9） | load 区间 :280–335 |
| `src/player/mpv_bridge.h/.cpp` | `LoadOpts{demuxer_format,demuxer_lavf_o}` + load_uri 第三参；`add_audio_track()`（`audio-add` 命令）；回流 URI 不进 last_uri_ | 声明 :109、定义 :277（loadfile :287）；**当前无任何流式支持，此为唯一新增通道** |
| `src/player/player_controller.cpp` | handle_set_uri 贯穿 source/title/load_format；`AddAudioTrack` 分支；EOF 重连加 `source==Dlna` 条件（AirPlay 管道断开 = 客户端离开，不重连） | on_command :136（switch :141–149）、handle_set_uri :199、on_end_file :454（直播重连分支 :460–468） |
| `src/main.cpp` | 全部 `#ifdef FR_AIRPLAY`：`FR_AIRPLAY_INBOX_LOG` 环境变量（须在 airplay.start 前）；装配 `airplay.start()`（dmr.start 后，失败仅 WARN）；主循环 `airplay.tick()` + `drain_airplay()` 五分支；show_osd 加 **kind 5**（AirPlay 连接/断开）；退出序列 `airplay.stop()` 插在 dmr.stop() 之前 | env :275–282、装配 :437 后、主循环 :1476 旁、show_osd :843–859、退出 :1626–1660（dmr.stop :1655 前） |
| `src/ui/views/player_view.h` | ViewInput 加 `airplay_pin[8] / pin_visible / pin_at / airplay_client_present`（定长 POD） | ViewInput 定义在 **player_view.h:17**（不在 view_state.h！）；trivially_copyable 断言在 view_state.h:51–52 |
| `src/ui/views/player_view.cpp` | 来源徽章按 snap.source 切「AirPlay 投屏」 | :58（现写死 "DLNA 投屏"） |
| `src/ui/views/chrome.cpp` | draw_osd 加 kind 5（零新 token/图标） | 声明 chrome.h:125、定义 chrome.cpp:442 |
| `src/ui/views/empty_state.cpp` | 待机副文案按 airplay_client_present 切换 | :15 起 |
| `src/ui/regions.h/.cpp` | `airplay_pin_layout_of()`（照 prompt_layout_of :67 模式，与剪贴板条同槽互斥、PIN 优先）+ UiRegions 加 pin_bar/pin_visible/client_present | UiRegions 字段 :71–96 |
| `src/app/render_loop.cpp` | input_changed 加 4 新字段（**铁律：新字段必须进此函数**）；归因表加条目（PIN 条出现/消失整窗重绘、client_present 变化空态重绘）；PIN 条绘制（照 d74 剪贴板提示条） | input_changed :69–71（声明 render_loop.h:310）、归因表 :655 起 |
| `assets/default_settings.json` | 补 airplay 组模板；顺带补历史缺键 `player.speed` | — |
| `AGENTS.md` | 目录表加 cast/；规则 2 加 cast 边；规则 7 登记例外（协议常量留第三方）；规则 8 表述改写（GPLv3 前提下） | 同 v1 §3 |
| `tools/package_windows.sh` / `package_linux.sh` | 钉 `-DFR_AIRPLAY=ON -DFR_AIRPLAY_INBOX=OFF -DFR_SOAP_INBOX=OFF`；Windows 加按 exe 导入表核对三 DLL（dumpbin /dependents，缺一 die） | 自检段 :206–231 附近 |
| `.github/workflows/release.yml` | Linux 加 libssl-dev / libplist-dev | 备份已有现成改动 |

### 4.5 明确不动（沿用 v1 §4.3 结论，抽样 + 理由）

`src/dmr/*`（除 soap_util 1 行）—— DMR 是独立协议源，cast 契约天然吻合；`src/ui/theme.*`/`widgets.*`/chrome 主体 —— 皮肤/绘制/交互全共用；`render_loop` 渲染链主体（mpv→FBO→nanovg）—— AirPlay 视频就是普通 mpv 会话；`mpv_bridge` 渲染/事件泵/降级主体；`window_glfw`/`tray`/`keep_awake`/`paths`/`single_instance`；`design/skins.json`（零新 token）；`assets/scpd/*`；`cmake/pupnp_*.cmake`（DMR 补丁体系不动）。

### 4.6 测试与工具（全部回收）

`tests/airplay_mdns_check.py`（12 项断言，M0 验收）、`tests/airplay_mdns_multi_if.py`（多网卡复测）、`tools/mpv_load_probe.py`（脱机播流验证）、`tools/dump_exc.py`（minidump 异常线程/地址）、`tools/gen_airplay_probe_media.py` + `tools/archive/probe_{h264.h264,aac.adts}`（spike 素材）、`tools/publish_export.py`（发布快照导出 + 脱敏 + 自检）。

---

## 5. 数据面（三通道 + 时基）

| 会话 | 视频路径 | 音频路径 | mpv 入口 |
|---|---|---|---|
| 镜像（type 110） | Annex-B → 回环 TCP#1（生产：并入 TS 单流） | ELD 裸帧 → §7 路线 → TCP#2 / TS | `loadfile(tcp://…)` + demuxer-lavf-format 显式指定 |
| 纯音频（type 96） | — | ct8→§7 / ct2→CAF / ct4→ADTS | `loadfile(tcp://…)` |
| HLS / 视频 URL | — | — | `on_video_play(location)` → SetUri 直载（mpv 原生 HTTP/HLS） |

- **会话判定（d248 教训，备份已修）**：辅助流（音频）常常先到，"哪条流先到"不能作会话类型判据；用"是否出现过视频关键流"判定并允许会话升级。
- **音画同步契约（v1 §5.3 评审议定，继续有效）**：音频为基准流（永不丢、不拉伸）；视频跟随、赶不上就丢；复用器管相位（统一 NTP 轴）、mpv 管速率（video-sync=audio 帧级丢弃）；**复用器不跳视频 PES**（丢只能整 GOP）；六条硬细则：PCR 自产连续 / 静音填缺口 / 开局双 PID / 音频锚定轴 / TCP_NODELAY / 预缓冲仅启动窗口（4MiB，稳态直通）。
- **时基（d537 修订：客户端 NTP 单偏移，取代原 D1 音频采样域主钟）**：音/视频 PTS 同源于客户端采集 NTP（`ntp_time_remote`），经 `stamp_ns` 共享锚点映射到本地单调域后统一算 `PTS = ns_to_90k(ntp_ns − 共享零点)`；两条流共用一个锚点、一个零点。复用器透传 PTS，只负责 PCR/PSI/静音填充。音频仍为基准流（永不丢、不拉伸），视频落后音频前沿 >20ms 才丢。原方案 C（RTP 采样计数主钟）降为证伪回退门。规格真值见 `AIRPLAY_TIMEBASE_PLAN.md` §二/§三。

---

## 6. 控制面：30 个宿主回调映射（紧凑表）

raop_callbacks_t 全成员（raop.h:71–113），按簇映射（线程为本轮核实）：

| 簇 | 回调 | 触发线程 | 映射 |
|---|---|---|---|
| 连接 | conn_init / conn_destroy / conn_feedback | httpd | 计数 / 心跳清零（看门狗在 tick）；归零 → ClientDisconnected |
| 异常 | conn_reset(reason) / video_reset(type) | httpd / mirror | `DmrCommand::Stop` + stop_streams + 会话复位；**不重启 httpd**（常驻模型，区别于 uxplay.cpp 重启大循环）；video_reset 的 HLS 分支需补 lib 调用（raop_destroy_airplay_video / raop_remove_hls_connections） |
| 视频数据 | video_process | mirror | → feed_video（Annex-B AU；`data[0]!=0` 为解密失败标记，丢帧计数） |
| 音频数据 | audio_process | rtp | → feed_audio（裸帧 + ct；**seqnum 去重**） |
| 编解码 | video_set_codec / audio_get_format(ct,spf,…) / video_report_size | mirror / httpd | 记录 codec/ct/分辨率；audio_get_format 可改写 ct（限 cn 用） |
| 播放控制 | video_pause / video_resume | mirror | Pause / Play |
| 音量 | audio_set_volume(dB) / audio_set_client_volume | rtp / httpd | dB→0-100（-144=muted）→ SetVolume/SetMute；查询回 snapshot().volume |
| flush | audio_flush / video_flush | rtp / httpd | 清预缓冲 |
| 元数据 | audio_set_metadata / coverart / stop_coverart_rendering / set_progress / remote_control_id / export_dacp | rtp / httpd | M1 仅日志；DMAP 标题 M4 可选；DACP 反控范围外 |
| 准入 | report_client_request / display_pin / register_client / check_register / passwd | httpd | 恒 admit + 日志 / PIN→AirplayEvent / ClientRegistry.add / check（pin_auth 开）/ 口令三模式（空 / 固定 / "pin" 随机） |
| HLS/URL | on_video_play / on_video_scrub / on_video_rate / on_video_stop / on_video_acquire_playback_info / on_video_playlist_remove | httpd | SetUri / Seek / Pause+SetSpeed / Stop / snapshot 回填（ready_to_play、likely_to_keep_up=true）/ 返回 position |

---

## 7. 音频路线 spike 决策门（F2，排在 M0.5）

**前置**：真机抓 30s 音频流落盘（复用 FR_AIRPLAY_TS_DUMP 思路加 `FR_AIRPLAY_AUDIO_DUMP`）—— **先拿到真实字节再决策**，不猜。

| 候选 | 内容 | 验证方式 | 判据 |
|---|---|---|---|
| B1 LOAS 修正版 | 保留 audio_wrap：①seqnum 去重（三发→单发）；②复核 PayloadLengthInfo 位宽/语义；③mpv 侧显式 `demuxer-lavf-format=loas` | mpv_load_probe.py 播放落盘文件 | 音频无 error、时长/采样率/节拍正确（哼节奏） |
| B2 TS-LATM | ts_muxer 音频走 PES stream_type **0x11**（AAC_LATM；v1 文本误写 0x0f=ADTS），LOAS 语法复用 B1 包装 | 同上（TS 落盘 → probe） | 同上 |
| B3 裸帧+extradata | — | — | **否决**：lavf 无 raw-ELD demuxer；ADTS 装不下 AOT39 |
| B4 CAF+kuki | CAF 'aac ' + kuki=f8e85000 + 裸帧 | lavf caf demuxer 对 AAC codec_tag + kuki 支持度实测 | 备选，B1/B2 双败时启用 |

**决策纪律**：spike 不通过不进 M1（宁可停下来查权威实现 —— ffmpeg/mpv 源码 —— 不带病推进）；通过后真机复投确认才算修复。

---

## 8. 发现与网络

1. mDNS：mdnsd 内置 responder（**Windows 免额外 DLL**；dns_sd 后端不编）；`_airplay._tcp` + `_raop._tcp` 双服务发布；与 DLNA 的 SSDP（UDP 1900）无冲突。
2. 多网卡：**只测不补**（d247 结论：mdnsd 默认行为本机达标）；换环境先跑 `tests/airplay_mdns_multi_if.py`，不达标再评估补丁（锚点届时新写，不预写）。
3. 数据面天然多网卡正确：lib 的 UDP/TCP 绑 0.0.0.0 按对端路由；回环流 127.0.0.1 不涉及。
4. AWDL（iPhone 点对点发现）超出 Windows/Linux 能力，写入 README 故障排查。
5. 防火墙：README 注明放行 UDP 5353 + UDP 6000-6001 + TCP 端口段（默认动态，建议固定端口后精确放行）。
6. MAC：`fr_net_if_hwaddr` 取首物理网卡；无 MAC 回退随机并持久化（避免重启换身份被 iOS 视为新设备）。

---

## 9. 配置键总表（airplay.* 12 键 + 1 诊断）

```
airplay.enabled              bool   true   （编译开关 FR_AIRPLAY=OFF 时无效）
airplay.friendly_name        string ""     （空=回退 dlna.friendly_name）
airplay.rtsp_port            int    0      （0=动态）
airplay.mirror_port          int    0
airplay.udp_timing_port      int    0
airplay.udp_control_port     int    0
airplay.udp_data_port        int    0
airplay.h265                 bool   false  （features bit42，4K 镜像）
airplay.hls                  bool   false  （视频 URL 投送，M3 开）
airplay.pin_auth             bool   false
airplay.password             string ""     （空 / 固定口令 / "pin"=随机 PIN）
airplay.feedback_timeout_sec int    15
log.airplay_inbox            bool   false  （收件箱诊断，出厂关）
```

协议常量（features 位图/TXT/模型名/音频延迟）固化在适配器并注释出处 —— 规则 7 登记例外。端口互斥检查：固定值与 dlna.port 撞车 → WARN + 回退 0（动态分配）。

---

## 10. 构建与打包

- **AirPlay 恒编入**（d652，用户 2026-12-02 定）：不存在「不编译 AirPlay」的构建 —— `cmake/deps.cmake` 以 `set(FR_AIRPLAY ON CACHE BOOL ... FORCE)` 强制开启并覆盖任何 `-DFR_AIRPLAY=OFF`，`CMakeLists.txt` 无条件定义 `FR_AIRPLAY` 宏并对 `FR_AIRPLAY_SOURCES` 为空直接 FATAL_ERROR。此前「开发默认 OFF」的口径作废。打包仍显式 `-DFR_AIRPLAY_INBOX=OFF -DFR_SOAP_INBOX=OFF`。
- Windows 依赖：vcpkg 前缀（openssl/libplist 已装好）+ pthreads4w DLL 版 + applink.c 编进 exe。
- **Windows 打包 DLL 三件**：`libcrypto-3-x64.dll`、`plist-2.0.dll`、`pthreadC3.dll`（按 exe 导入表自检，缺一 die）。
- Linux：系统包 libssl-dev / libplist-dev；deb 依赖 dpkg-shlibdeps 自动推导；AppImage 由 linuxdeploy 按 DT_NEEDED 捆绑。
- 产物体积影响：Windows +~3MB。

---

## 11. 许可（拍板点 D4）

- v1 期间已拍板（备份 d234）：**整体转 GPLv3**。审计结论不变：lib/ 的 GPL3 面仅 crypto.c/h + playfair/（**硬核不可绕** —— 音频 ekey 必经 playfair 解密），其余 LGPL2.1 / MIT。
- 商标纪律：公开表述用「兼容 AirPlay 协议」，不用 Apple logo、不暗示官方认证。
- **v2 需用户重新确认一次**（回退后是否延续该决议）：确认则回收备份的 LICENSE / THIRD_PARTY_NOTICES.md / README / AGENTS 修订；不确认则此项冻结、仅做代码。

---

## 12. 里程碑与验收（真机铁律版）

| 里程碑 | 内容（对应文件） | 退出标准（全部真机/像素级） |
|---|---|---|
| **M0 基建+发现** | §4.1 全部 + stream_local + net_if.hwaddr + event_bus/config 空架子 + airplay_source（启停，无数据面） | 双平台编译过；`airplay_mdns_check.py` 全绿；**iPhone 能看到设备** |
| **M0.5 音频 spike** | §7：抓帧 + B1/B2 离线验证（mpv_load_probe） | 决策门通过（落盘文件播放正确） |
| **M1 纯音频真机** | audio_wrap/TS（按 spike 结论定形）+ 音频管道 → mpv + 徽章/PIN 条/OSD kind5 + client_registry + 收件箱 | **iPhone 音乐投送出声**；PIN/口令两模式可配；Android AirMusic 交叉 |
| **M2 镜像真机** | 视频管道 + 会话升级（d248 修复随备份回收）+ ts_muxer 单流 + F1 生效验证 | **iPhone 镜像 ≥10 分钟：像素回读有画面、音画主观同步**；锁屏/来电/旋转中断恢复 |
| **M3 HLS/URL 真机** | on_video_* 全量 + playback_info | **优酷/YouTube iOS 投送全链**；Safari 直链 |
| **M4 发布收尾** | 打包四件（规则 12）+ GPLv3 落地（D4 已确认）+ README 故障排查 + CI | 四件齐发 + SHA-256；`dmr_compat_check.py` 回归（DMR 零影响） |

> **交付模式（2026-09-29 用户拍板）**：M0→M4 **全量开发一次到底**，不分段停等；里程碑退出标准的真机验证（M0 发现 / M0.5 抓帧 / M1 出声 / M2 镜像 / M3 投送）随开发进度插入执行（用户已承诺配合）。停下时 = 全部规划完成、整体可测。M1 为第一个正式用户验收点（验收拍板后 M2/M3 才继续——音频链路承载 80% 风险，音频通视频只是多一条流）。

---

## 13. 备份回收对照（拍板点 D3）

备份盘点结论：完成度远超此前记载，**两个历史"未解"都不在备份代码里新增缺陷**（黑屏 = 上游 bug，音频 = 路线错配）。**D3 终版（2026-09-29 用户拍板）：从零重写实现**——src/cast 适配器与全部接线从零写（~2900 行 + MSVC 四件套/收件箱/工具链重做）；**结构照抄备份验证过的骨架**（回环流、回调簇映射、状态机分层、启动序列），MSVC 坑对照下表逐项防，不凭记忆。备份降级为**结构参考与坑清单**：

- **直接恢复**（机械拷贝即用）：`src/cast/**` 全部 11 文件、`src/platform/stream_local.{h,c}`、`cmake/uxplay.cmake`、`cmake/airplay_inbox.cmake`、`cmake/pupnp_patch_util.cmake` 修改、`net_if` hwaddr 修改、event_bus/config/mpv_bridge/player_controller/main 的 AirPlay 接线、打包脚本/CI/default_settings 改动、§4.6 全部 tests/tools。
- **改造后复用**：`airplay_stream` 的 PTS 逻辑（F1：首帧非 0 硬校验 + 弃用"远端钟只作对照"的注释假设）；`audio_wrap`（F2 spike 定形）；UI 五处（逻辑已验证，**像素观感未确认**）；GPLv3 文档组（随 D4）。
- **仅作参考**：备份台账 d236–d249（决议记录，存档不回写主仓）、airplay_stream.cpp:216 "远端钟只作对照"注释（与黑屏直接相关，弃用）、`airplay_multi_if.cmake`（不存在也不需要）。

若 D3 选择"从零重写"：§4 清单即重写规格，工作量按 v1 估算（~2900 行），且 MSVC 四件套/收件箱/工具链需重做 —— **不推荐**。

---

## 14. 风险登记

| # | 风险 | 等级 | 预案 |
|---|---|---|---|
| R1 | mpv/lavf 对回环裸流探测/实时性 | 中（spike 素材已备） | 显式 demuxer-lavf-format；TS 兜底（探测最成熟） |
| R2 | 音频路线（F2） | 中 | §7 决策门，不过不进 M1 |
| R3 | F1 补丁真机验证失败 | 低 | 兜底方案 B（remote+首帧锚定，uxplay.cpp 同款） |
| R4 | lib 内 exit() 在内存压力下退出进程 | 低 | M4 评估锚点改造为错误返回 |
| R5 | UI 观感（PIN 条/OSD）未像素确认 | 低 | M1/M2 像素回读验收 |
| R6 | mdnsd 与系统 mDNS 抢 5353 | 低 | README 指引 + 启动 bind 失败明示冲突 |
| R7 | 上游 UxPlay 升级引入行为变化 | 低 | pin master@57ea834 不动；升级 = 重新评审 |

---

## 15. 拍板清单（2026-09-29 全部落定 —— 终版）

| # | 决策 | 终版结论 |
|---|---|---|
| D1 | 时基方案 | **d537 修订：客户端 NTP 单偏移**（音/视频同源 `ntp_time_remote` + 共享锚点/零点，复用器透传 PTS）；详见 `AIRPLAY_TIMEBASE_PLAN.md`。原「音频采样域主钟（方案 C）」降为真机证伪后的回退门 |
| D2 | 音频封装路线 | **M0.5 spike 实测定**（预期 B1 LOAS 修正版；B2 TS-LATM 兜底；B4 CAF 备选） |
| D3 | 备份回收 vs 从零重写 | **从零重写实现**（结构照抄备份验证骨架；UxPlay lib 仍第三方引入+F1 补丁） |
| D4 | GPLv3 | **确认延续**：整体转 GPLv3；商标纪律「兼容 AirPlay 协议」 |
| D5 | 版本号 | **v0.6.0**（翻译线已归档让渡编号，台账 d266 开账） |
| D6 | 会话互斥（新增） | DLNA/AirPlay 双协议常驻监听，**任意新投屏无条件接管**（后到即最新内容，不看当前在投谁、不询问） |

---

## 16. 台账

本文随 **v0.6.0 台账（d266）** 开工实施：M0 起每里程碑按规则 11 逐条追加；发布按规则 12 四件齐发。翻译线旧 v0.6.0 台账（d229–d264）真值在归档分支 `archive/translate-line-v0.6.0`（主线 INDEX 注明指向）。

---

*引用来源：UxPlay 行号基于 D:\dev\UxPlay（master@57ea834）；FlashRec 行号基于 HEAD c91ab5f 工作树实测；备份行号基于 D:/FlashRec-0.6.0-work-backup-20260920-172350/worktree/。*
