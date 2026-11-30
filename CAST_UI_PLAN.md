# 投屏自动呈现 + 右键菜单持久化 + 媒体信息徽章（规划稿）

> 状态：**规划，未动工**。等待用户对 §6 决策点拍板后才开工。
> 关联：`UI_INTERACTION_PLAN.md`（交互框架）、`REGION_REDRAW_PLAN.md`（脏区）、`MULTI_NIC_PLAN.md`（同类先例）。

---

## 0. 需求清单（用户原话拆解）

| # | 需求 | 拆解 |
|---|---|---|
| R1 | 所有右键菜单需要持久化 | 菜单里**可勾选**的状态都要写回 `settings.json`，重启保持；建立**统一**的持久化机制，而不是逐字段零散做 |
| R2 | 新增右键菜单项「投屏自动全屏」 | 一个勾选项；勾上后，控制点投屏（`SetAVTransportURI`）到来时窗口自动进全屏 |
| R3 | 没开自动全屏也要判播放器是否已显示；没显示则自动显示 | 投屏 → 窗口隐藏（托盘）时**无条件**自动显窗；这是与 R2 独立的默认行为 |
| R4 | 多屏自动判定 | 依据"上次位置 / 上次屏幕分辨率 / 上次屏幕是否开机"等参数决定投屏后窗口出现在哪块屏 |
| R5 | 信息徽章三合一 | 「显示信息（分辨率/码率）」「视频帧率」「UI 帧率」**合并为一项**，改为完整媒体信息：播放实时（解码器类型）＋ 视频（分辨率/帧率/编码/码率）＋ 音频（编码/采样率/声道/码率）＋ UI 帧率 |

---

## 1. 现状盘点（全部已源码核实）

### 1.1 右键菜单
- 真值在 `src/app/render_loop.cpp:1020-1044`：**每帧重建**条目表 `CtxMenuItem ctx_items[16]`，
  命中与绘制共用同一份几何（`ctx_menu_layout`，`chrome.cpp:447`）。
- 条目（`chrome.h:98` `CtxAction`）：播放/暂停、上一个、下一个 ┃ 全屏、画中画 ┃
  **显示信息 ☑ / 视频帧率 ☑ / UI 帧率 ☑** ┃ 退出。
- 勾选切换只改渲染线程自有 bool（`render_loop.cpp:1069-1071`：`show_info_/show_video_fps_/show_fps_`），
  **主线程不知情、不落盘**。启动值来自 `config.ui_show_*`（`main.cpp` 启动段一次性 `set_show_*`）。

### 1.2 配置体系（R1 的关键约束）
- `src/app/config.h`：`Config` **只有 `load()`，没有任何写回**；`paths.cpp:89` 有 `config_file()`。
- 解析是**手写扁平 JSON**（`config.cpp`，`get_bool/get_int/...`），项目**未引 JSON 库**。
- 运行时 `settings.json` 的形态不统一：`log`/`ui` 是**单行组**，`dlna` 是**多行组** ⇒ 写回必须兼容两种。
- 已知不一致：`config.h:14` `log_soap_inbox = true`（d144 遗留）与
  `default_settings.json` 的 `false`（d145 已改）不一致 ⇒ 本轮顺手对齐。

### 1.3 投屏事件链（R2/R3/R4 的触发点）
```
libupnp 回调线程  →  bus.publish_dmr(DmrCommand)          [SOAP 层，只投递]
主线程 player_controller  →  drain_commands() → handle_set_uri()
  → apply_state(Transitioning, "set-uri") → publish_player({StateChanged, snap})
主循环  →  bus.snapshot() 轮询（d47：snapshot_version() 廉价判变）
```
- ★**`bus.drain_events()` 是破坏性的，且已被 SOAP 层独占**（`dmr_device.cpp:203` 用于 LastChange/GENA）。
  ⇒ **主线程绝不能再走 `drain_events()`**，否则偷走事件打断 SOAP 侧。这是本方案最大的一个设计约束。
- ★d144 实证：同一 URI 可能 **390ms 内连推 2-3 次**（百度）⇒ 触发必须**防抖**，不能每推一次切一次全屏。

### 1.4 窗口与多屏（R3/R4 的能力边界）
- 显隐**唯一入口**：`window.show_window()/hide_window()`（d91 Wayland 铁律）；显窗后 `on_shown`
  强制整窗重绘（d92）。**新显窗点必须配 `publish_wake()`**（按需渲染铁律）。
- 全屏：`window.toggle_fullscreen()`（保存/恢复原矩形 `fs_s*`），全屏绑定
  **"包含窗口中心的显示器"**（`window_glfw.cpp:547`，helper `monitor_containing` :142）。
- 已有多屏基建：`monitor_containing(x,y)`（点→屏，回退主屏）、`glfwGetMonitorWorkarea`（:607，
  `move_to_workarea_corner` 避任务栏）、`glfwGetVideoMode`。
- **没有**：窗口几何持久化（x/y/w/h 全无）、监视器枚举/指纹的对外接口、
  "带目标屏的全屏"（现 API 只能 toggle）。
- ★**监视器名不可靠（GLFW 源码级证据）**：
  - Win32（`win32_monitor.c:97`）：名字来自 `EnumDisplayDevices` 适配器（`\\.\DISPLAYn` 一族），
    **重插/改序号会变**；
  - Wayland（`wl_monitor.c:178`）：初始为 **`""`**，靠 geometry 事件回填 make+model，可能仍为空；
  - X11（`x11_monitor.c:174`）：RandR output 名（`eDP1`/`HDMI-0` 这类，尚可）。
  ⇒ **不能拿名字当唯一身份**。
- ★**"屏幕是否开机"GLFW 无法判定**：GLFW 只枚举**已连接**的监视器；"连着但关机"在 Win32 上
  通常仍在列表里（EDID 还在）。⇒ 只能用"**在枚举列表里且 `glfwGetVideoMode()` 非 NULL**"近似
  "可用"（见 §4.3，需用户接受这个近似）。
- ★Wayland `set_pos` 是**空操作**（d90：协议不允许客户端设位置）⇒ 精确的多屏迁移在该平台**做不到**，
  只能"全屏绑 containing monitor"近似（§4.4 平台差异表）。

### 1.5 信息徽章（R5 的数据与绘制现状）
- 数据源：`MpvBridge::VideoStats{ fps, bitrate, w, h }`（`mpv_bridge.h:21`）——
  渲染线程 **2Hz 一次性查询**（`render_loop.h:171` `info_at_`），已有 `estimated-vf-fps` / 总码率 / 分辨率。
- 脏判定：`BadgeQ badge_quant(...)`（`render_loop.cpp:275`）—— **定点量化**（禁 memcmp，d43），
  目前只有 `fps/ui_fps/info_wh/info_mb` 四个字段。
- 布局：徽章列包络 `badge_column_rect`（`render_loop.cpp:290`，
  `w = 行数 × (badge_font + badge_pady*2 + 6)`）⇒ **行数变了必须同步改**，否则脏区漏算出残影。
- 绘制：三行 snprintf（`render_loop.cpp:1189-1196`）。

---

## 2. 设计总览

四条需求共用两条新基建：

```
┌─ 基建一：settings.json 写回（R1 的地基）
│    Config::patch(path, {group,key,value}...)   文本级修补 + 原子写
│
├─ 基建二：投屏通知（R2/R3/R4 的地基）
│    EventBus 新增「投屏队列」cast_（独立于已被 SOAP 独占的 drain_events）
│    player_controller 在 handle_set_uri 接受新 URI 时发布（带防抖）
│
├─ R1  菜单勾选 → UiIntent::UiPrefChanged → 主线程 patch 落盘
├─ R2  cast_ → 自动全屏（可勾选，持久化）
├─ R3  cast_ → 未显示则 show_window()（无条件，默认行为）
├─ R4  cast_ → 目标屏选择（指纹降级链）→ 摆位 → 全屏
└─ R5  VideoStats 扩字段 → 徽章三合一（菜单项 3→1，同样走 R1 持久化）
```

---

## 3. R1 —— 右键菜单持久化（基建一 + 统一通道）

### 3.1 写回：`Config::patch()` —— 文本级修补，不引 JSON 库
- 签名（示意）：
  ```cpp
  // 就地修补 settings.json 的若干键；键不存在则在所属组末尾追加，组不存在则追加组。
  // 原子写：先写 <file>.tmp 再 rename 覆盖；任何失败只记 warn，绝不影响运行。
  static bool patch(const std::string& path,
                    const std::vector<PatchKV>& kvs);   // {group, key, raw_value}
  ```
- 实现：**按行扫描**（兼容单行组与多行组），定位 `"group"` 块内的 `"key"` 行，只替换 value token；
  未知键、注释、顺序、缩进全部保留（手工编辑过文件的用户不该被洗掉）。
- 为什么不用 JSON 库：与既有手写解析器一致（项目零三方 JSON 依赖），
  且"保留用户手写内容"这条用文本修补天然满足，用库重排反而会洗掉。
- 并发约束：**只允许主线程调用**（与启动读取同一线程，无并发问题）。

### 3.2 通道：菜单勾选 → `UiIntent::UiPrefChanged`
- `view_state.h` 的 `UiIntent` 增加 `Kind::UiPrefChanged` 与两个字段
  `int pref_id; int pref_value;`（`UiIntent` 有 trivially-copyable static_assert，加 POD 字段安全）。
- 渲染线程勾选切换处（`render_loop.cpp:1069-1071` 一带）在翻转 bool 的**同时**
  `channel_.post_intent({UiIntent::Kind::UiPrefChanged, .pref_id=…, .pref_value=…})`。
- 主线程消费（现有 `drain_intents()` 循环内）：更新 `Config` 运行值 → `Config::patch()` 落盘 → 记一行 INFO。
  ★符合 AGENTS「新交互一律走 UiIntent」；主线程是唯一真值，渲染线程只是先自翻（同一帧内反馈即时）。
- `PrefId` 枚举（本期）：
  `MediaInfoBadge`（R5 合并后的唯一勾选）、`CastAutoFullscreen`（R2）。
  —— 原 `ShowInfo/ShowVideoFps/ShowUiFps` 三个 id 随合并取消。
- 迁移：老配置里的 `ui.show_info/show_video_fps/show_fps` 读取保留（`show_fps/show_video_fps`
  仍是独立诊断开关，只是**不再有菜单项**），新增键见 §7。

### 3.3 顺手对齐
- `config.h:14` `log_soap_inbox = true` → `false`（与 d145 后的 `default_settings.json` 一致）。

---

## 4. R2+R3+R4 —— 投屏自动呈现（基建二 + 目标屏选择）

### 4.1 触发：`EventBus` 新增独立「投屏队列」
- `event_bus.h`：
  ```cpp
  struct CastEvent { std::string uri; int req_id; bool duplicate; };  // duplicate = 二次推送
  void publish_cast(CastEvent e);      // 仅主线程（player_controller）
  std::vector<CastEvent> drain_casts();// 仅主线程（main 循环）
  ```
- 发布点：`player_controller::handle_set_uri()` **接受新 URI** 的分支（含 DuplicateURI 的
  `calibrate` 分支也要发 —— 那也是"用户投屏"信号，但 `duplicate` 置位）。
  ★不发布到 `events_`（那条队列被 SOAP 独占），避免 dmr_device 被打断。
- **防抖规则**（d144 实证 390ms 连推）：
  - `uri_without_fragment(new) == uri_without_fragment(last_cast)` 且距上次 **< 2s** ⇒ 合并（`duplicate=true`），
    **不重复触发**显窗/全屏动作；
  - 已在全屏中且目标屏未变 ⇒ 只刷新 last_cast，不动作。

### 4.2 呈现管线（★R3 与 R4 是同一条管线，自动全屏只是末尾一步）

用户明确：**多屏判定与"没显示则自动显示"是有关联的** —— 正确。目标屏选择不是自动全屏的子步骤，
而是**每次投屏都必须执行的呈现策略**；「投屏自动全屏」只决定管线的最后一步走不走。

```
cast 事件（防抖后，见 §A.4）
  │
  ├─ P1 目标屏选择            ←—— 与自动全屏开关无关，恒执行
  │     usable = 三步可用性判定后的屏列表（§12）
  │     窗口可见  且 当前屏 ∈ usable        → target = 当前屏（★就地不动，不打扰）
  │     否则                                → 按 prefer 策略选：
  │                                          "last"(默认)：last_fp ∈ usable ? last_fp
  │                                            ↓ 失配
  │                                          "cursor"：鼠标所在屏 ∈ usable ? 鼠标屏
  │                                            ↓ 失配
  │                                          主屏 → 第一块可用屏
  │
  ├─ P2 摆位（恒执行，含全屏路径——先摆对屏再全屏）
  │     rect = 该屏记忆条目的矩形；无记忆 → 默认尺寸(0.6×工作区)居中
  │     ★夹取：rect 与 target 工作区求交裁剪；w/h 超出工作区则先压到工作区尺寸
  │       （跨分辨率恢复：2560 宽的记忆落到 1920 屏，先缩再夹）
  │
  ├─ P3 可见性（恒执行）
  │     隐藏 / 最小化 → show_window()（d91/d92 包装，不弹面板 —— d36）
  │     可见且就地   → 什么都不做
  │
  ├─ P4 自动全屏（仅当 ui.cast_auto_fullscreen=true）
  │     enter_fullscreen_on(target)；目标==当前全屏屏 ⇒ no-op（不闪屏）
  │
  └─ P5 记忆写回（去抖 800ms + 退出兜底）
        更新 target 的记忆条目（rect/maximized/fullscreen/last_used）+ last_fp
```

行为速查（P1–P4 合并视角）：

| 前提 | 「投屏自动全屏」关（默认） | 「投屏自动全屏」开 |
|---|---|---|
| 窗口可见，当前屏可用 | **无动作**（不打扰） | 目标≠当前屏 ⇒ 迁移并全屏；否则无动作 |
| 窗口隐藏/最小化 | 显窗 + 摆到目标屏（P1–P3） | 显窗 + 摆位 + 全屏 |
| 窗口可见但所在屏已被拔 | 走 prefer 链重选 + 摆过去 | 同左，再全屏 |
| 画中画中 | 退画中画 → 走 P1–P3（沿用 `main.cpp:745` 的 Pip↔全屏互斥） | 同左，再全屏 |

- ★R3 语义：显窗是**无条件**的；但**不弹控制面板** —— d36"DMR 命令不唤醒面板"保持。
- 全屏退出：媒体 Stop/eof **不**自动退全屏（保持现状）。

### 4.3 目标屏选择：指纹降级链（R4）
持久化「上次窗口上下文」（新配置组 `ui.window`，见 §7）：
`x, y, w, h, fullscreen, maximized, monitor_fp`（指纹）。

**监视器指纹**（GLFW 名字不可靠，见 §1.4）：三元组
`pos(x,y) + video_mode(w×h) + workarea(x,y,w,h)` 拼成的字符串。
持久化的是**上次全屏/最后使用的屏**的指纹。

选择算法（每次投屏触发时执行）：
1. **指纹完全命中** → 上次那块屏还插着、分辨率没变 ⇒ 用它；
2. **分辨率唯一命中** → 分辨率没变的屏只有一块 ⇒ 用它（换线/换口常见）；
3. **位置包含** → 上次窗口矩形仍落在某屏范围内 ⇒ 用那块屏；
4. **主屏兜底**。

"屏幕是否开机"的近似（GLFW 能力边界，需拍板）：
- 监视器**不在枚举列表** ⇒ 视为不可用（走降级链）✅ 可满足；
- 监视器**在列表但 `glfwGetVideoMode()` 返回 NULL** ⇒ 视为休眠/不可用 ✅ 可满足；
- 监视器**连着且枚举得到但物理关机** ⇒ **GLFW 无从判定**（§1.4），投屏仍会打到那块屏。
  这一条是硬能力边界，只能靠 1/2 两级降级吸收大多数场景（拔线/换屏）。

### 4.4 摆位与全屏（含平台差异）
- 选中目标屏后：`set_pos(目标屏工作区内)` → （需要全屏时）`toggle_fullscreen()`，
  让现有 `monitor_containing(窗口中心)` 自然命中目标屏。
  新增 API（`window_glfw.h`）：
  ```cpp
  struct MonitorInfo { int x, y, w, h; int ax, ay, aw, ah; };   // 视频 mode + workarea
  int  monitor_count() const;                                    // 枚举数
  bool monitor_info(int index, MonitorInfo* out) const;          // false = 模式取不到（休眠）
  int  monitor_index_of_window() const;                          // 含窗口中心的屏；-1 = 未知
  void enter_fullscreen_on(int monitor_index);                   // 带目标屏的全屏
  ```
- **恢复几何**（非全屏）：按持久化 `x/y/w/h` 还原，先做**可见性夹取**——
  与任一工作区求交，交面积为 0 ⇒ 回退 `move_to_workarea_corner()`（现有 API）。
- **平台差异（必须写进验收预期）**：

  | 平台 | 精确摆位 | 多屏迁移 | 备注 |
  |---|---|---|---|
  | Windows | ✅ `set_pos` 真实现 | ✅ 完整 | 主场景 |
  | X11 | ✅ | ✅ | `glfwSetWindowPos` 可用 |
  | Wayland | ❌ `set_pos` 空操作（d90） | ⚠️ 受限 | 只能"全屏绑 containing monitor"；窗口当前在哪家就全屏哪家，**跨屏迁移做不到**（协议限制，非缺陷） |

### 4.5 几何持久化时机
- **去抖写**：窗口 move/resize/fullscreen/maximized 变化后**静止 800ms** 才落盘一次
  （拖动过程不写盘）；退出前兜底再写一次。
- 监听点：`main.cpp` 主循环内对比 `pos_size()` 与上次快照（现有 d47 廉价判变思路同款）。

---

## 5. R5 —— 信息徽章三合一

### 5.1 数据源扩展（`mpv_bridge.h` `VideoStats`）
```
现有：fps(estimated-vf-fps) / bitrate(总码率) / w / h
新增：hwdec        ← mpv 属性 hwdec-current（空或 "no" = 软解）
      video_codec  ← video-codec / video-format
      video_br     ← video-bitrate（总码率与视频码率二选一或并列展示）
      audio_codec  ← audio-codec
      audio_br     ← audio-bitrate
      audio_sr     ← audio-params/samplerate
      audio_ch     ← audio-params/channel-count
```
- ★**属性名必须先用 `tools/mpv_load_probe.py` 直问 libmpv 实测确认**（d139 基建），不得凭文档硬编码；
  取不到（-1/空）按"无数据"降级显示，**不猜**。
- 已知风险：`audio-bitrate` 在不少流上取不到；纯视频流无音频 ⇒ 音频段整段隐藏。
- 语义区分：`estimated-vf-fps`（实测渲染帧率）vs `container-fps`（容器声明）——
  徽章展示"实测"，标签写 FPS 即可（沿用现状）。

### 5.2 菜单与绘制
- 菜单：3 项 → **1 项**「媒体信息（完整）」（`CtxAction::ShowMediaInfo`，勾选，持久化走 R1）；
  `CtxAction::ShowInfo/ShowVideoFps/ShowUiFps` 删除（台账记"已废弃"不删号）。
- 徽章布局（**2026-09-18 用户定稿**，取代原方案 A/B ⇒ 决策点 1 闭合）：
  **一个徽章（三合一）：所有 fps 排最前；fps 用英文标签（video|ui）；
  其余字段用中文名；不显示分类标题（播放实时/视频/音频）。**
    ```
    video 29.97|ui 60
    分辨率 1920×1080 · 编码 h264 · 码率 8.2Mbps · 硬解
    音频编码 aac · 采样率 48kHz · 声道数 2 · 码率 128kbps
    ```
  - 第 1 行固定最前：`video <视频fps>|ui <UI fps>`；数值格式沿用现状
    （≥10 取整 / <10 一位小数，d47 规则；视频 fps 取不到显示 `--`）。
  - 第 2 行视频：分辨率 / 编码 / 码率 + 解码器类型（硬解|软解，取得到时附后端名如 d3d11va）。
  - 第 3 行音频：编码 / 采样率 / 声道数 / 码率；**无音频流整行隐藏**。
  - 取不到的字段显示 `-` 不猜（同 §5.1）；行数与 `badge_column_rect` 必须同源（regions.h 教训）。
  - ★待确认（两种命名方案已发用户）：字段名**全称**（"音频编码 aac"）还是**紧凑**（"aac"），
    回复甲/乙后本节即最终稿。
- 脏判定：`BadgeQ` 扩字段 —— **字符串不进 Q**（memcmp 禁令 + 字符串比较贵），
  Q 里放**枚举/定点指纹**（codec 用短 id、采样率定点 kHz、声道数、码率 0.1Mbps 定点、hwdec 布尔）。
- 脏区：`badge_column_rect` 的行数参数与实际行数**必须同源**（建议由同一函数给出"行数 + 每行文本"，
  杜绝两处各算——regions.h 既有教训）。

---

## 6. 决策点（待拍板，拍完才开工）

| # | 决策 | 选项 | 我的建议 |
|---|---|---|---|
| 1 | 徽章形态 | ~~A 完整多行 / B 紧凑两行~~ | **已定稿**（2026-09-18）：单徽章、fps 首行（video\|ui 英文）、中文字段名、无分类；仅剩「全称 vs 紧凑」见 mockup |
| 2 | 投屏触发 | A 新增独立 `cast_` 队列 / B `drain_events` 加字段 | **A**（`drain_events` 已被 SOAP 独占，共用必出事） |
| 3 | 写盘策略 | A 即时写 / B 去抖 800ms + 退出兜底 | **B**（拖动窗口时不狂写盘） |
| 4 | 「投屏自动全屏」默认值 | 开 / 关 | **关**（默认行为保持"静默投屏"，开是用户显式选择） |
| 5 | "屏幕是否开机" | 接受"已连接且模式可取"近似 / 要求真判定 | **接受近似**（GLFW 无此能力；真判定要走 Win32 DisplayConfig，超出本期） |
| 6 | settings.json 写回要不要 `.bak` | 要 / 不要 | **不要**（原子写已足够；多一个文件多一份噪音） |
| 7 | 老配置键迁移 | `ui.show_video_fps/show_fps` 保留为无菜单项的配置键 / 一并删除 | **保留**（诊断仍有用，只是不再进菜单） |

---

## 7. 配置键（新增/变更）

```jsonc
{
  "log": { ..., "soap_inbox": false },            // d145 已改；config.h 默认值本轮对齐
  "ui": {
    "show_fps": false, "show_video_fps": false,   // 保留（无菜单项的诊断键，决策点 7）
    "show_info": false,                           // → 语义升级为"完整媒体信息徽章"总开关
    "cast_auto_fullscreen": false,                // ★R2 新增
    "window": {                                   // ★R4 新增（按屏记忆，见 §13）
      "last_fp": "",                              // 最后使用的屏指纹（冗余，加速判定）
      "monitors": [                               // 每块屏一条记忆，最多 4 条（超出淘汰最旧）
        { "fp": "2560,0+2560x1440|wa2560,0+2560x1400",
          "x": 2560, "y": 100, "w": 1280, "h": 720,
          "maximized": false, "fullscreen": false,
          "last_used": 1758153600 }
      ]
    }
  }
}
```
同步更新 `DMR_SOAP_SPEC.md` §8（配置键唯一真值）与 `assets/default_settings.json`。

---

## 8. 改动清单（按文件）

| 文件 | 改动 |
|---|---|
| `src/app/config.h/.cpp` | 新字段 `ui_cast_auto_fullscreen` / `ui_window_*`；`Config::patch()` 写回；`log_soap_inbox` 默认对齐 |
| `src/app/event_bus.h` | `CastEvent` + `publish_cast()/drain_casts()` |
| `src/player/player_controller.h/.cpp` | `handle_set_uri` 接受分支发布 `publish_cast`（含防抖/`duplicate` 标记） |
| `src/app/view_state.h` | `UiIntent::Kind::UiPrefChanged` + `pref_id/pref_value` |
| `src/app/render_loop.h/.cpp` | 菜单条目增删（3→1 + 投屏自动全屏）；勾选回投 intent；徽章多段绘制；`BadgeQ` 扩展；`VideoStats` 消费扩展 |
| `src/ui/views/chrome.h/.cpp` | `CtxAction` 调整（删 3 加 2）；`ctx_menu_layout` 行数；徽章绘制迁移/新增 |
| `src/player/mpv_bridge.h/.cpp` | `VideoStats` 扩字段 + 属性读取（**先 probe 实测属性名**） |
| `src/main.cpp` | 消费 `drain_casts()`（自动显窗/全屏/迁移）；消费 `UiPrefChanged`（落盘）；窗口几何去抖持久化；启动恢复几何+夹取 |
| `src/platform/window_glfw.h/.cpp` | `MonitorInfo`/`monitor_count/monitor_info/monitor_index_of_window/enter_fullscreen_on` |
| `assets/default_settings.json` + 运行时 `settings.json` | §7 新键 |
| `tests/` | 新增 `tests/media_info_probe.py`（直问 mpv 属性名）；多屏降级链的手动验收步骤 |
| 文档 | `DMR_SOAP_SPEC.md` §8 配置键；本文件随实施更新 |

---

## 9. 验收清单

1. **R1**：勾选任一可勾选项 → `settings.json` 即时（去抖后）更新；手工在 `settings.json` 里加一个未知键 →
   重启后仍在（写回不洗掉）；重启 → 勾选态保持。
2. **R3（默认路径）**：托盘隐窗状态投屏 → 窗口自动出现（面板**不**弹，d36 语义保持）→ 画面正常。
3. **R2**：勾上自动全屏 → 隐窗状态投屏 → 自动全屏；已在全屏时同一 URI 二次推送 → **不闪屏不重切**。
4. **R4**：双屏 A/B，投屏落在 A；把 A 拔掉再投 → 落在 B（指纹降级）；改 B 分辨率再投 → 仍命中；
   全插回 → 回 A。Wayland 上明确预期为"受限"。
5. **R5**：`FR_FORCE_SW=1`（软解）与正常硬解两种源，徽章"硬解/软解"正确；纯视频流无音频段；
   `audio-bitrate` 取不到时显示"-"不崩溃；徽章行数变化后无残影（脏区正确）。
6. **回归**：`dmr_compat_check.py` 26 项、`gena_subscribe_check.py` 24 项全绿（本改动不碰协议）；
   按 d43 铁律核对每个新改动点都有 `publish_wake`；`BadgeQ`/`ViewInput` 无 memcmp。

## 10. 风险与既有铁律对表

| 风险 | 对策 |
|---|---|
| Wayland 显隐竞态（d91） | 自动显窗**只走** `show_window()`，绝不裸调 glfw API |
| 按需渲染（d43） | 显窗/全屏/迁移/徽章开合每个改动点都 `publish_wake()`；徽章是 2Hz 轮询 → 有静止边界 |
| 面板唤醒语义（d36） | 自动显窗**不**碰 `last_input`，面板仍只由鼠标唤醒 |
| 脏区漏算（regions.h 教训） | 徽章行数与包络矩形**同一函数**给出 |
| `drain_events` 被 SOAP 独占 | 投屏通知走**独立队列**（决策点 2） |
| 二次推送（d144 实证 390ms×2） | 触发防抖：同 URI 2s 内合并 |
| mpv 属性名不实 | 先 `mpv_load_probe.py` 实测，再写代码 |
| 跨线程写配置 | `Config::patch()` 仅主线程；渲染线程只投 intent |

---

## 11. 附录 A · 独立 `cast_` 队列 —— 完整逻辑（决策点 2 细化，用户要求）

### A.1 为什么不能复用 `drain_events()`（先讲约束，再讲设计）

`EventBus` 里现有两条"队列"，语义完全不同：

| 队列 | 生产者 | 消费者 | 语义 |
|---|---|---|---|
| `cmds_`（DmrCommand） | libupnp 回调线程（SOAP 层） | 主线程 `player_controller::tick()` | **破坏性 drain**：取走即删 |
| `events_`（PlayerEvent） | 主线程 `player_controller`（publish_player） | **SOAP 层 `dmr_device.cpp:203`** | **破坏性 drain**：取走即删 |

关键点：`events_` 的唯一消费者是 **SOAP 层** —— `dmr_device` 每轮取走 PlayerEvent 去
维护 LastChange / GENA NOTIFY（协议状态上报的真值来源）。**drain 是"取走即删"**，
如果主线程也去 drain 同一条队列，两边就是**抢食**：

- 主线程抢先取走 `StateChanged` ⇒ SOAP 层这一轮看不到状态变化 ⇒
  **LastChange 不更新 / GENA NOTIFY 不发** ⇒ 控制点侧进度/状态反馈退化（正是 d129-d142 修的东西）；
- 且消费顺序不确定 ⇒ 偶发、难复现的"投屏后手机端偶尔不刷新"。

⇒ 结论：**主线程绝不碰 `events_`**。投屏通知必须是**第三条独立队列**，各走各的 drain，
互不干扰。这不是"复用更省事"的问题，是队列所有权问题。

### A.2 数据结构与所有权

```cpp
// event_bus.h 新增
struct CastEvent {
  std::string uri;      // 原始 URI（含 fragment，供上层判断）
  int req_id = 0;       // req#N 日志关联号
  bool duplicate = false;  // true = DuplicateURI 分支（同 URI 二次推送）
};

// 仅主线程可调（与 publish_player / drain_commands 同一线程约束）
void publish_cast(CastEvent e) {
  std::lock_guard<std::mutex> lk(mu_);
  if (casts_.size() >= 8) {            // 容量上限：正常每帧即被 drain，8 已经是极端值
    casts_.pop_front();                // 丢最旧（最新投屏才是用户关心的）
    // 记 warn：说明主循环长时间没跑（不应发生，防御性）
  }
  casts_.push_back(std::move(e));
}
std::vector<CastEvent> drain_casts() {
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<CastEvent> out(casts_.begin(), casts_.end());
  casts_.clear();
  return out;
}
```

- 复用**同一把** `mu_`（EventBus 已有），不新开锁。
- 单消费者：**只有 main 主循环**调 `drain_casts()`（代码里加注释钉死，防后人误用）。
- 容量 8 + 丢最旧：投屏是低频事件（人工操作），8 深度足够跨过任何一帧的间隔；
  真超限说明主循环卡死，那是另一个问题，丢弃 + 告警是正确降级。

### A.3 生产者：`handle_set_uri()` 的两个发布点（已按现源码钉准）

`player_controller.cpp:181-215`，分支现状：

```
handle_set_uri(c, now)
├─ [186-200] DuplicateURI 分支（在播 && base 相同）
│    ├─ [189-195] 有 #t= fragment → calibrate → handle_seek()
│    └─ [196-198] 无载体 → "幂等成功" 忽略
│    ⇒ 两个子分支都要 publish_cast({duplicate=true})     ← 都是"用户在投屏"的信号
└─ [202-…]   接受新 URI 分支（无条件接受，R1）
     ⇒ publish_cast({duplicate=false})                    ← 标准投屏
```

- `duplicate=true` 的意义：上层**知道这是同一 URL 的重复动作**，在防抖命中时可以放心跳过；
  不靠上层自己比对 URI（上层比对会和"保持期 URI 回填"混淆）。
- **不发**的动作（明确边界）：`Play / Pause / Stop / Seek / SetVolume / SetMute / SelectPreset`、
  `SetNextUri`、EOF/`clear_session` —— 这些都不是"投屏开始"。
- **算投屏**的路径（都会经过 `handle_set_uri`，天然统一）：
  手机端 `SetAVTransportURI`、菜单"下一个"（`main.cpp:771-783`）、剪贴板"播放"（`main.cpp:819-832`）。
  三者行为一致：显窗/全屏逻辑对它们一视同仁 —— 这正是想要的语义。

### A.4 防抖状态机（消费侧，main）

```cpp
// main.cpp 主循环内
for (auto& ce : bus.drain_casts()) {
  const std::string base = uri_without_fragment(ce.uri);
  const bool same = (base == last_cast_base_) && (ce.ts - last_cast_ts_ < 2.0);
  last_cast_base_ = base;  last_cast_ts_ = ce.ts;          // 无条件更新
  if (same) continue;                                       // ★ 防抖：390ms 连推只生效一次
  // —— 真投屏：执行呈现策略 ——
  auto target = pick_monitor();            // §4B 四级降级链
  if (!window_visible())  show + move_to(target);
  if (cfg.ui_cast_auto_fullscreen) enter_fullscreen_on(target);
  publish_wake();
}
```

- 防抖参数：**窗口 2s**（实测百度间隔 390ms；2s 足够覆盖"连点两次投屏"的手速）。
  `same` 判定用 `uri_without_fragment` —— 带 `#t=` 的二次推送（探测脚本 #44 实测过）也算同一目标。
- `duplicate=true` 单独不足以跳过：如果用户先投 A、2s 后又投 B，B 是新目标必须执行；
  所以判定**永远基于 URI+时间窗**，`duplicate` 只是参考标记。
- 已在全屏时的二次投屏：`enter_fullscreen_on` 内部自判"目标屏 == 当前全屏屏 ⇒ no-op"，
  不做退出再进（避免黑屏闪烁）。

### A.5 时序与既有铁律的对表（为什么这样做是安全的）

| 时点 | 发生什么 | 对应铁律 |
|---|---|---|
| `handle_set_uri`（主线程，Transitioning 尚未 file-loaded） | `publish_cast` 入队 | 状态转移只在主线程（规则 4）✅ |
| 主循环下一轮 `drain_casts` | 显窗 / 全屏 / 摆位 | **窗口操作只在主线程**（d91）✅ |
| `show_window()` | 内部等在途交换退出临界区 → 显窗 → `on_shown` 回调 | d91/d92：显窗点无一可漏 ✅ |
| 显窗后 | `publish_wake()` 唤醒渲染线程 | d43：改动点必须自行 publish_wake ✅ |
| `enter_fullscreen_on` | `glfwSetWindowMonitor` → 尺寸变 → `size_dirty_` | FBO 对齐走现有 `take_size_dirty()`（d17/d18 容量语义不动）✅ |
| 全屏/显窗不碰 `last_input` | 面板不会被投屏唤醒 | d36 沉浸语义 ✅ |

- Transitioning 期做窗口操作**安全**：这些是纯窗口系统调用，不读播放状态、不写快照；
  与"假合法窗口"（R5 保持期的 GetPositionInfo）无关。
- 失败路径：`show_window()` 失败（极罕见）→ 记 error，投屏本身不受影响（播放照常）。
  **呈现是尽力而为，绝不因呈现失败影响播放链**。

---

## 12. 附录 B · "屏幕开机"近似 —— 完整逻辑（决策点 5 细化，用户要求）

### B.1 GLFW 到底能看到什么 / 看不到什么（能力边界先钉死）

GLFW 的监视器视图 = **当前被操作系统认为"已连接且激活"的显示输出**：

| 物理状态 | Win32（EnumDisplayDevices/EnumDisplayMonitors） | Wayland（wl_output） | X11（RandR） | GLFW 是否在列表 |
|---|---|---|---|---|
| 点亮、正常使用 | ✅ | ✅ | ✅ | ✅ |
| **DPMS 关屏 / 休眠**（信号还在，屏黑着） | ✅ **仍在列表**（EDID 与模式都在） | ✅ 仍在（output 不销毁） | ✅ 仍在 | ✅ **仍在** |
| **显示器断电**（部分机型/驱动会随之移除输出） | ⚠️ 通常仍在（EDID 缓存） | ⚠️ 视合成器 | ⚠️ 视驱动 | ⚠️ 多数仍在 |
| **拔线 / 拔电源且驱动移除** | ❌ 移除 | ❌ output 销毁 | ❌ RandR 移除 | ❌ **消失** |
| 笔记本合盖（仅外屏） | 内屏被禁用 → ❌ | 内屏 output 移除 → ❌ | 内屏 disconnected → ❌ | ❌ |
| 系统睡眠/锁屏 | 视驱动 | output 可能灭 | — | 唤醒后恢复 |

⇒ **结论**：GLFW 层"**消失**"能可靠探测（拔线/禁用）；"**黑着但连着**"（物理关机、DPMS、
待机）**探测不到** —— 它仍在列表里，模式、分辨率、工作区全都报得出来。
这是 GLFW 的抽象层级决定的，不是我们少写了代码。真要判定"物理点亮与否"得下沉到
Win32 `DisplayConfigGetDeviceInfo`（`DISPLAYCONFIG_SOURCE_DEVICE_NAME` + target 信息）/
`GetMonitorInfo` 的标志位，Wayland 则要看合成器给的 DPMS 状态 —— **超出本期**（决策点 5 已接受）。

### B.2 我们的三步"可用性"判定（在 GLFW 能力内做到最严）

每次**投屏触发时**对每个候选屏执行（事件驱动评估，不做后台轮询）：

```cpp
// window_glfw.h 新增
struct MonitorInfo {
  int x, y, w, h;        // 当前视频模式（glfwGetVideoMode）
  int ax, ay, aw, ah;    // 工作区（glfwGetMonitorWorkarea，避开任务栏）
  char fp[128];          // 指纹串：pos + mode + workarea
};
int  monitor_count() const;                      // glfwGetMonitors
bool monitor_info(int idx, MonitorInfo* out);    // ★三步判定都在这里
```

`monitor_info()` 的三步（任何一步不过 = **不可用**，从候选中剔除）：

1. **在枚举列表里**（`idx < glfwGetMonitors` 返回数）—— 排除"拔线/禁用/合盖"；
2. **`glfwGetVideoMode() != NULL` 且 `w>0 && h>0`** —— GLFW 在取不到当前模式时返回 NULL；
   黑屏休眠但被驱动保留的输出此处**仍会通过**（这就是近似的边界，见 B.4）；
3. **工作区非退化**（`aw>0 && ah>0`）—— 排除"被系统禁用但残留枚举"的怪态。

### B.3 降级链每一级分别兜住什么场景

目标屏选择（§4.3 的四级链）与可用性判定的配合，逐场景过一遍：

| 场景 | 上次屏指纹 | 链路走向 | 结果 |
|---|---|---|---|
| 什么都没变 | 命中 | ① 指纹 | 回到上次屏 ✅ |
| 显示器换了接口（DP↔HDMI） | 名字/序号可能变，但 **pos+分辨率+工作区不变** | ① 仍命中 | 无感 ✅（这就是不用名字当身份的收益） |
| 分辨率改了（如 4K→2K） | 指纹失配 | ② 分辨率唯一命中（同分辨率只剩一块）| 正确 ✅ |
| 双屏同分辨率且都活着 | ② 命中数 ≠ 1 → 失配 | ③ 上次窗口矩形仍被包含 | 正确 ✅ |
| **拔掉上次那块屏** | 不在枚举列表（步骤 1 剔除） | ②→③→④ 主屏 | 正确 ✅ |
| 上次屏还在，但**换了位置排列** | 指纹失配（pos 变了） | ② 分辨率或 ③ 位置 | 基本正确 ⚠️（同分辨率双屏时可能选错，落到 ③ 兜住） |
| **物理关机但信号仍连** | 列表里还在、模式正常 | ① 命中 | **打到黑屏** ❌（GLFW 能力边界，B.4） |
| 系统睡眠唤醒后列表恢复 | 命中 | ① | 正确 ✅ |

### B.4 已知残余风险与后续硬化路径（本期不做，先立此存照）

- **残余风险**："物理关机但连接着"（台式机 + 独立显示器最常见）⇒ 投屏后窗口/全屏仍落在那块黑屏上。
  画面其实已经在播（音频有声），用户表现为"投屏了但屏幕黑的"。
- **兜底体验**（本期就做，缓解而非根治）：投屏呈现动作完成后弹一条 **OSD**（现有 `show_osd` 基建）
  "已投屏 → <显示器描述>"，用户至少知道画面去了哪；配合托盘菜单的"显示窗口"随时召回
  （召回动作会走同样的目标屏选择，把窗口拉回活着的屏）。
- **硬化路径**（如日后真需要）：
  - Win32：`DisplayConfigGetDeviceInfo`（`DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME` +
    `DISPLAYCONFIG_TARGET` 的 `outputTechnology`/active 标志）或 `GetMonitorInfo` 的
    `DISPLAY_DEVICE_ACTIVE`；可区分"连接但未点亮"。
  - Wayland：合成器私有协议（`zwlr_output_manager` 等），无标准答案。
  - X11：`xrandr --query` 的 connection/DPMS 字段。
  ⇒ 全是平台层扩展，收敛在 `window_glfw.cpp`（规则 5），本期明确**不做**。
- **可选加固（建议本期一并做，成本极低）**：注册 `glfwSetMonitorCallback` ——
  监视器**接入/移除**时记一行 INFO；若**当前窗口所在的屏恰好消失**，立即做一次
  "可见性夹取"（§4.4）把窗口拉回活着的屏。这不解决"关机"，但把"拔线"从
  "等下次投屏才发现"提前到"拔线当下就自愈"。

---

## 13. 多屏记忆与"不上黑屏"保障 —— 用户场景逐例推演（决策点 5 的落地细化）

### 13.1 记忆模型：**按屏记忆**，不是单一"上次屏"

用户场景：两块屏、**分辨率不同**、每天开哪块不定、有时两块齐开。
单一 `last_fp` 只能记住"最后用了哪块"，丢掉了"在那块屏上窗口摆在哪、多大"。
⇒ 记忆改成**数组**（`ui.window.monitors[]`，≤4 条，超出淘汰 `last_used` 最旧）：

```
每条 = { fp(指纹), x, y, w, h, maximized, fullscreen, last_used }
last_fp = 最后使用的屏（加速判定；与数组首条冗余）
```

- "昨天在左屏 2560×1440 上窗口摆在 (100,80) 1280×720"、"上上周在右屏 1920×1080 上最大化"
  —— **两块屏各记各的**，来回切换各自还原，互不覆盖。
- 分辨率不同 ⇒ 两块屏的指纹天然不同 ⇒ 指纹命中不会串屏。

### 13.2 目标屏判定（P1）与"哪块屏开着"的关系

判定只在**投屏时**做一次（事件驱动，不做后台轮询），输入 = 三步可用性判定后的 `usable[]`：

| 优先级 | 规则 | 兜住什么 |
|---|---|---|
| ① | 窗口**可见**且当前屏 ∈ usable | 就地不动 —— 正在看就别挪 |
| ② | `last_fp` ∈ usable | 最常见：昨天投左屏今天左屏还开着 ⇒ 还在左屏（预期稳定） |
| ③ | 鼠标所在屏 ∈ usable（`global_cursor()`，已有 API） | last_fp 失配时的活信号：**鼠标在哪，人就在哪** |
| ④ | 主屏 → 第一块可用屏 | 兜底 |

`ui.window.prefer` = `last`(默认) / `cursor` / `primary`：允许用户改 P1 的优先序
（配置键，不进菜单）—— 这是"黑屏残余风险"的用户侧开关（见 13.4）。

### 13.3 用户场景逐日推演（左 2560×1440@(0,0)，右 1920×1080@(2560,0)）

| 天 | 开着的屏 | 昨天记忆 | 系统表现 | 管线走向 | 结果 |
|---|---|---|---|---|---|
| D1 | 左 | 无 | 两屏均在列表 | 首次：③ 鼠标屏=左 → 摆左屏居中，记忆 left 条目 | ✅ 左 |
| D2 | 只开右 | last=左 | **左屏关机被系统移除** ⇒ usable=[右] | ② last_fp 失配 → ③ 鼠标屏=右 | ✅ 右（黑屏不会发生） |
| D3 | 两屏齐开 | last=右、left 条目还在 | 两屏均可用 | ② last_fp=右 → 右；想回左屏 ⇒ 托盘菜单一键切 | ✅ 右 |
| D4 | 两屏齐开，鼠标在左 | last=右 | 两屏均可用 | ② 命中右（**可见性优先于鼠标**，因为窗口隐藏时用户预期"回到上次"） | ✅ 右（要左：托盘选） |
| D5 | 只开左 | last=右 | 右屏移除 | ②失配 → ③鼠标=左 → 左，且**还原左屏自己的记忆矩形**（D1 存的） | ✅ 左 + 摆位正确 |
| D6 | 只开左，但左屏换了分辨率 1440p→4K | left 条目 rect=1280×720 | usable=[左]（指纹失配：mode 变了） | ②失配（fp 含 mode）→ ③鼠标=左；摆位走 P2 夹取 | ✅ 左，矩形被压进 4K 工作区 |
| D7 | 只开左，但**窗口曾停在右屏的 2560 宽矩形** | 无 left 条目 | usable=[左] | ③鼠标=左 → 无记忆 ⇒ 默认尺寸 0.6×工作区居中 | ✅ 不会拿右屏的 2560 宽矩形硬塞 |

### 13.4 "不上黑屏"的保障强度 —— 分层说明（对齐决策点 5）

| 屏被"关"的方式 | 系统是否移除输出 | 保障 |
|---|---|---|
| 拔线 / 断电掉 HPD / 切走输入源 / 合盖 | **移除** ⇒ 不在 usable | ✅ **硬保障**（判定链必然绕开） |
| 关机但 HPD 保持（少数显示器/驱动） | **不移除** ⇒ 仍在 usable | ⚠️ GLFW 无法判定（§12），靠三层缓解： |
| | | ① 呈现后 **OSD**："已投屏 → <屏描述>"，用户立刻知道画面在哪 |
| | | ② 托盘菜单新增**「投屏窗口 → [每块可用屏一项，带分辨率]」**（托盘菜单本就每次实时构建，`main.cpp:842`），一键把窗口拉到指定屏 —— **这是人工兜底的硬保障** |
| | | ③ `ui.window.prefer=cursor`：让目标屏跟随鼠标（鼠标永远不会停在用户不看的那块） |
| 系统睡眠唤醒 | 恢复 | ✅ 投屏时重新判定 |

### 13.5 连接变化的自愈（建议本期顺带）

注册 `glfwSetMonitorCallback`：
- **移除**：若当前窗口所在屏消失 ⇒ 立即按 P1 重选（prefer 链）+ 夹取，不等下一次投屏；
- **接入**：只记一行 INFO（不自动迁移 —— 用户没投屏，别动窗口）。

### 13.6 本节引入的额外改动

| 文件 | 内容 |
|---|---|
| `src/app/config.h/.cpp` | `monitors[]` 数组的解析与 `patch()` 写回（数组元素按 fp 去重合并，最多 4 条） |
| `src/main.cpp` | P1–P5 管线落地；`prefer` 策略；托盘"投屏窗口"子菜单（枚举 usable 屏 + 分辨率标签） |
| `src/platform/window_glfw.h/.cpp` | `global_cursor()` 已有 ⇒ 直接用；`MonitorInfo`/`monitor_info()`/`enter_fullscreen_on()`；`glfwSetMonitorCallback` |
| `assets/default_settings.json` | §7 新键（含 `prefer: "last"`） |

