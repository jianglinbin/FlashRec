# AirPlay 时基根治实施方案（v1）

> 状态：**已落地**（d537 选型定案＋规格修订；d538 代码；离线验收见 d539；真机 M4 待复投）。
> 台账：d536 开版（v0.6.11，2026-11-11）；d537–d539 见 `ledger/v0.6.11.md`。
> 既定约束（继承，不许翻案）：
> - mpv 音频 PTS 空洞 ≥5s 触发 `reset_playback_state`（d278）⇒ 静音填充必须保留。
> - 音频永不丢、不拉伸；视频跟随、赶不上就丢（d289，用户原话「视频丢几帧很难感受到，但音频丢失直接无法正常播放」）。
> - `third_party/uxplay/` 只读，一行不改（AGENTS.md 规则 8）。
> - 规格先行：先改契约/规格再改代码（AGENTS.md 规则 10）。
>
> 规格关系：本规格**取代** `AIRPLAY_EMBED_PLAN.md` §5.3 / D1 的**时基部分**（该文件的模块边界、会话互斥、控制面映射等其余结论继续有效）；`src/cast/cast_contract.h` §D1 随本规格同步修订。原 D1「音频采样域主钟（方案 C）」音频用 RTP 采样计数；本方案音/视频统一改用客户端 NTP 单偏移（UxPlay 实证流畅路径），采样计数方案降为回退门（§三·6）。
> 冲突裁决：与 `CPP_REWRITE_PLAN.md` / `DMR_SOAP_SPEC.md` / `AGENTS.md` 冲突时，先修订本文与 AGENTS.md，再动代码。

---

## 一、背景与目标

### 背景（病根，已坐实）

AirPlay 镜像周期性卡顿：每 15–20s 出现一次 2–3.5s 画面冻结，随后追帧爆发（vfps 尖峰 153、display drops +80 级）。

根因链：**PES 的 PTS 由「到达墙钟」决定，而非媒体内在时间轴**（d279d 改写，`airplay_stream.cpp:793`）。iOS 音频突发到达（实测 693 帧/5s ≈ 1.5× 实时）；复用线程音频优先消费（`airplay_stream.cpp:677`），每帧把 `audio_axis_` 推进 980 tick ⇒ 突发期轴瞬间冲到 ~3.5s 后；排队视频帧全被粘到这枚未来 PTS（`ts_muxer.cpp:508` `use = last_audio_pts_`）⇒ 视频 PTS 出现空洞 ⇒ mpv `video-sync=audio` 冻结等音频钟爬过空洞。

⇒ 只要 PTS 还跟着到达/消费顺序走，任何调参（readahead、catchup、垫音频）都是治标。

### 目标

1. **根治卡顿**：PTS 改由「客户端采集 NTP + 单一共享偏移」产生（UxPlay 同款），突发只改变到达节奏、不改变 PTS。
2. **复用器透传化**：TsMuxer 忠实透传音/视频 PTS，只管 PCR / PSI / 静音填充，不再重算视频 PTS。
3. **音画对齐由构造保证**：单一共享锚点 ⇒ a−v 恒 ≤±50ms，无需到达钟时代的垫音频补偿。

### 非目标（防范围蔓延）

- 不改 `third_party/uxplay/`（假同步兜底已验证同域，无需补丁）。
- 不改 DLNA 数据面 / 控制面；不动 UI；不新增缓冲层或架构。
- 不处理 AWDL / 多网卡（沿用 `AIRPLAY_EMBED_PLAN.md` §8 既有结论）。
- 不顺带重构 catchup 控制器（仅降级为病态兜底 + 修探针盲区）。

---

## 二、既定技术约束（本方案选型）

| 项 | 结论 |
|---|---|
| 时基主钟 | 客户端采集 NTP（`ntp_time_remote`），音/视频同域 |
| 偏移 | **单一共享锚点**，首枚有效远端帧锚定一次（`stamp_ns` 现成实现，`airplay_stream.cpp:417`） |
| 零点 | 音/视频共用首帧 `ntp_ns`（延续 d284 共零点） |
| 复用器角色 | 透传 PTS + PCR 自产连续 + PSI 周期重发 + 静音填充 |
| 音频缺口 | 真静音 ELD 帧把音频前沿补到「客户端时间轴前沿」（视频前沿驱动），守 mpv ≥5s 红线 |
| 视频丢帧 | **复用器不丢视频帧**（d540 真机证伪：客户端音/视频 NTP 域偏 >500ms，按前沿丢帧导致 149/149 帧全丢、有声音无画面）；落后量仅计数＋抽样告警；重复帧补亚帧步进（保留 d311） |
| 每流单调 | 音/视频 PTS 各自单调守卫：视频重复帧补亚帧步进；音频回退 ≤250ms 钳步进、>250ms 一次性回落重锚定（d542：否则守卫变棘轮，前沿随到达率爬升、只涨不跌，把音频整体推晚） |
| 垫音频 EMA | **移除**（`airplay_stream.cpp:797/804`）——客户端 NTP 对齐后失去存在理由，留着污染干净轴 |
| 回退门 | 真机证伪（同步切换 a−v 跳变 >±50ms）→ 原 D1 音频采样计数 + 一次性 glue（§三·6） |

---

## 三、总体架构 / 方案

### 1. 数据流（根治后）

```
lib 回调（mirror/rtp 线程）
  → 适配器透传 ntp_time_remote（airplay_source.cpp:108/128，零改动）
  → stamp_ns 共享锚点映射到本地单调域（airplay_stream.cpp:417，保留）
  → 队列 Frame.ntp_ns（客户端域；recv_ns 降级为纯诊断）
  → 复用线程：PTS = ns_to_90k(ntp_ns − shared_zero)（取代 recv_ns 改写）
  → TsMuxer 透传 PTS（feed_video/feed_audio）+ PCR/PSI/静音填充
  → 回环 TCP（tcp://127.0.0.1:<port>，mpegts）
  → mpv demux 按 PTS 交织 + video-sync=audio
```

### 2. 为什么突发不再致卡（核心机理）

PTS = 采集时刻，与到达时刻无关。突发里 693 帧音频的 PTS 自然散布在它们**真实采集窗口**（含早先缓冲的旧帧），与同窗口视频 PTS 正确重叠；mpv 按各自采集时刻播放。包序突发由 mpv demux 按 PTS 交织吸收，空洞从根上消失。

### 3. 为什么 d279 的 2.6s 错位不复发（已验证 lib 源码）

d279 病根 = 音频轴两套来源、基准不同源。核对 bundled lib：

- 视频 NTP = 镜像包头采集 NTP，恒有效（`raop_rtp_mirror.c:331`）。
- 音频假同步兜底（AAC-ELD 无真 RTP sync，`raop_rtp.c:618`）：
  `client_ntp_sync = local_now − video_arrival_offset + DELAY_AAC`，
  而 `video_arrival_offset = local_first − client_video_first`（`raop_rtp_mirror.c:334`）。
  代入 ⇒ `client_ntp_sync = client_video_first + 本地经过时间 + DELAY_AAC` —— **上游刻意把音频轴重建到视频客户端 NTP 域**。

⇒ 真同步与假同步两条路，音频 `ntp_time_remote` 都与视频同域；单一共享锚点天然对齐（UxPlay 用同一个 `remote_clock_offset` 同时加给音/视频却流畅，`uxplay.cpp:2795`）。

残余风险与防线：pre-sync 音频 `ntp_time_remote=0`（`raop_rtp.c:389`）退化为到达钟；真同步切换瞬间可能跳变。防线 = ① 共享锚点由首枚有效远端帧（通常视频）设定，pre-sync 音频经 `stamp_ns` 兜底仍同域；② 每流单调守卫；③ 验证红线盯同步切换前后 a−v（现有 transit 探针，`airplay_stream.cpp:698`）。证伪则走 §三·6 回退门。

### 4. 文件级改动（设计）

**`src/cast/airplay/airplay_stream.cpp`**
- 删 d279d 到达钟改写（`:793`）：`pts = ns_to_90k(f.ntp_ns − shared_zero)`，`f.ntp_ns` 已是客户端域值（`:504`）。
- `recv_ns`（`:507`）降级为纯诊断/传输延迟测量（`:698` 保留），不再进 PTS。
- 移除垫音频 EMA（`:797`、`:804–824`）。
- tick 输入改客户端域（`:717` `wall_90k` → 视频前沿；纯音频会话退化为音频前沿 + 墙钟增量），喂 `mux_->tick()`（`:865`）。
- 音频优先消费顺序（`:677`）保留（PTS 正确后包序突发不再致卡）。

**`src/cast/airplay/ts_muxer.h/.cpp`**
- `feed_video`（`:465`）：删 `:508` `use = have_audio_ ? last_audio_pts_ : pts_90k`，改 `use = pts_90k`；保留 d311 重复帧最小步进（`:510`）。
- **d538 阈值修订（20ms → 500ms）**：d289b 已实证「阈值小于帧间隔 ⇒ 丢的不是落后帧而是全部帧」。500ms 远大于帧间隔（25fps=40ms）与正常突发跨度。
- **d540 真机证伪（不再丢帧）**：2026-11-11 22:36 iPhone17,1 实测，客户端音频/视频 NTP 域偏 >500ms，500ms 阈值下 5s 内 149/149 帧视频全被丢弃（TS 只剩音频）。结论：**任何基于音频前沿的代理判据都会在真实域偏下误伤**；复用器只透传 PTS，落后量改为仅计数＋每 500 帧抽样告警（M4 可据此标定域偏），显示层交 mpv 处理。
- `feed_audio`（`:526`）：PTS 直取 `pts_90k`（客户端域）+ 单调守卫；`audio_frontier_ = pts + 980`；删死代码回拉（`:543–547`，条件互斥恒不触发）与到达钟纠偏。
- **d542 守卫分档（单调守卫棘轮证伪）**：2026-11-11 22:51 真机（iPhone17,1）实测：守卫对任意大回退都钳到 `last+980` ⇒ 前沿随**帧到达率**推进而非真实 PTS；iOS 音频突发期到达率 1.3~1.5× 实时，前沿爬得比墙钟快，差距**只涨不跌**（实测 0.5s→2.65s 棘轮），音频内容被整体推迟 = 恒定音画不同步；客户端音频一停，毒化前沿挡在 fill 目标之前 ⇒ 静音填充失效 ⇒ 音频 PES 断流 ⇒ mpv 冻结 20s、`avsync` 定格 −11.7s。**关键旁证**：传输延迟探针全程稳定（音频 +130ms/视频 +30ms）⇒ 客户端两路时间戳只差 ~100ms，2.65s 是棘轮自造，非客户端域偏（修正 d540 基于单会话的域偏猜测）。修法：回退 ≤250ms 照常钳（吸收抖动）；>250ms 判定前沿错了 → 一次性回落重锚定透传真实 PTS（mpv 对 <5s 跳变仅告警自对音，不触发 d278 复位；棘轮封顶 250ms 且自愈）。
- `fill_silence`（`:564`）：填充目标从 `real_90k_`（到达墙钟）改客户端域 now（视频前沿），真静音 ELD 帧逐帧补到 now，≤8 帧/tick 上限保留。**mpv ≥5s 红线唯一保障，必须留。**
- `tick`（`:582`）：PCR 自产连续（≤100ms）+ PSI 周期重发 + fill_silence 保留；now 统一客户端域。
- 成员语义更名：`audio_axis_`→`audio_frontier_`、`real_90k_`→客户端域 now；到达轴诊断计数（`axis_corrections_` 等）退场；头文件 d278/d289 契约注释同步改写。

**不动**：适配器 `airplay_source.cpp`（已透传 `ntp_time_remote`）；`stamp_ns` 共享锚点；`third_party/uxplay/`。

### 5. 三条硬不变量（改任何一处必守）

1. 音/视频共用一个锚点、一个零点。
2. 每条流 PTS 各自单调（视频重复帧补亚帧步进；音频回退 ≤250ms 钳步进、>250ms 一次性回落重锚定——d542）。
3. 音频永不丢、缺口必补静音；tick 的 now 落在客户端 PTS 域且独立于音频到达（否则真静音期填充目标冻结，红线被架空）。

### 6. 回退决策门（证伪后的规格备选，非临时方案）

主案 = 客户端 NTP 单偏移。**若真机红线证伪**（真同步切换 a−v 跳变 >±50ms，d279 签名复发）：音频改用 **RTP 采样计数**（`data->rtp_time`，需在适配器补透传）作媒体钟、视频用客户端 NTP，两者**一次性 glue**。该方案彻底不信任 lib 音频 NTP 轴，由构造免疫域偏（即原 D1 方案 C）；需改适配器签名，故仅作证伪后备选，不预先实现。

### 7. mpv 侧（配合，非主修）

- 每文件 AirPlay 选项保留（`mpv_bridge.cpp:511–513`：cache=no / readahead=2.0 / probesize=16384 / audio-buffer=0.1）。
- catchup 控制器（`player_controller.cpp:166`）降级为网络病态兜底，正常不再触发。
- 修探针盲区：`player_controller.cpp:153` 负 `wall_gap` 打 "n/a" 掩盖轴超前 ⇒ 改如实打印。
- **先干净重建 HEAD**：问题会话疑似 dirty-tree 实验构建（30min 8 次重启），catchup 全程未触发之谜须在干净构建上复核再下结论。

---

## 四、里程碑与排期

| 里程碑 | 内容 | 可验收完成判据 |
|---|---|---|
| M0 | 干净重建 HEAD，复核 catchup 之谜 | 排除实验构建干扰；确认 catchup 在干净构建上的真实行为 |
| M1 | 规格修订（规格先行） | `cast_contract.h` §D1 + `AIRPLAY_EMBED_PLAN.md` §5.3/D1/B9 改写完成；台账记 dN |
| M2 | 代码：airplay_stream + ts_muxer | 编译零警告（编译铁律）；启动目标程序（规则 13）；离线可投流 |
| M3 | 离线回放红线 | §五离线判据全绿 |
| M4 | 真机红线 | §五真机判据全绿；与 UxPlay 并投观感对齐 |

排期纪律：M3 不过不进 M4；M4 不过不算修复（真机确认为准，沿用 d151 铁律）。全绿后按 AGENTS.md 规则 12 走版本/打包/发布（若纳入封版）。

---

## 五、测试与验收

### 离线回放（先于真机）

工具：`tools/live_bench.py` + `ts_dump.ts`（66MB 真值；LOG 常量现为 Windows 路径，需 Linux 适配）；`FR_LIVE_FORMAT=mpegts`；逐 PES 测 a−v（`build/test_ts/ts_av_trace.py` / `av_offset.py`）。

| 判据 | 红线 |
|---|---|
| a−v 偏移 | 全程 ≤±50ms |
| 时间戳告警 | 无 `Invalid video/audio timestamp` |
| 播放复位 | 无 `reset_playback_state` |
| 视频帧率 | vfps 平稳，无 153 追帧尖峰 |
| 视频 PTS | 无空洞 |

### 真机复投

| 判据 | 红线 |
|---|---|
| 周期性冻结 | 消失 |
| `video_pts_bumps` | 趋近 0 |
| 同步切换 | transit 探针在真同步切换前后 a−v 不跳变 |
| 长静屏（iOS 不发音频） | mpv 不复位 |
| 对照 | 与 UxPlay 同设备同内容并投，观感对齐 |

### 收尾

`python3 tools/ledger_check.py` 退出码 0；验证结论记台账（依据指向本规格章节）。