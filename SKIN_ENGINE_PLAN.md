# FlashRec 皮肤引擎规划（JSON 驱动）

> 状态：**规划，未动工**。等待拍板后开工。
> 关联：`AGENTS.md` 规则 6（视觉 token 化）、`design/skins.json`、`design/ui_skins_preview.html`、`CPP_REWRITE_PLAN.md`。
> 目标形态：**单一 JSON 真值 + 可运行时切换**，覆盖标题栏 / 顶部按钮 / 视频渲染区 / 控制按钮及其余 chrome。

---

## 0. 现状定位（为什么要做）

当前不是"皮肤引擎"，而是**编译期内置主题系统**：

- 已 token 化：`Theme`（37 色 + 74 尺寸/形状 + 动效计时），`Theme::get(id)` 静态缓存，`main.cpp:273` 取一次 `const Theme&`，`RenderLoop` 终身借用。
- **四处真值**且已漂移：`theme.h`(默认) / `theme.cpp`(工厂+LAYOUT) / `design/skins.json` / `ui_skins_preview.html`。实测漂移：`volW 38≠76`、`btnBoxW 26≠28`、`idleHideSec 2.5s≠2000ms`、`knob 13≠11`、`play 56≠44`。
- **运行期从不读 `skins.json`**；无解析器/校验/回退/切换。
- 仍有未 token 化像素字面量：`chrome.cpp`（右键菜单 `12/20/16/26/9/5`、OSD 内部 `30/9/18/24/36`）、`render_loop.cpp`（徽章 `12/+10/+6`）、`player_view.cpp`（顶栏 `+4/+12/0.45w`）。

---

## 1. 目标 / 非目标

**目标**
1. **单一真值**：`assets/skins/*.json`（内置）+ 用户皮肤目录；程序只认 JSON。
2. **可运行时切换**（无需重启）+ `settings.json` 持久化。
3. 标题栏 / 顶部按钮 / 视频渲染区 / 控制按钮 **全 token 化、JSON 可配**。
4. **零新第三方依赖**（复用 `src/app/config.cpp` 的 `MiniJson`）。
5. **向后兼容**：无 JSON / 旧 `ui.skin` 仍可跑（内置默认兜底）。

**非目标（本期不做）**
- 任意 SVG/矢量图标形状（仅"圆/方/线宽/尺寸/着色"级）。
- 模糊 backdrop、异形/非矩形窗口。
- 在线皮肤商店 / 网络下发。

---

## 2. 设计原则

1. **单一真值**：JSON 是唯一数据源；C++ 仅保留 schema 默认值作兜底。
2. **分区 schema**：按 UI 区域分组（titleBar / windowButtons / stage / controlBar / …），"配哪块写哪块"。
3. **深合并 + 默认**：缺失 → 内置默认；非法 → 回退 + `warn`（颜色解析失败回落品红，沿用 `parse_color`）。
4. **运行时替换**：`Theme` 作为**不可变快照**，由 `ThemeStore` 原子替换；绘制每帧取当前快照。
5. **分层优先级**：内置默认 `< 皮肤 JSON `< 用户覆盖；`全局 layout < 皮肤级 layout override`。
6. **可校验**：`schemaVersion` + 键白名单；未知键 warn 不崩。

---

## 3. JSON Schema（分区设计）

顶层保持与现有 `design/skins.json` 兼容（`meta / layout / skins / stagePlaceholder`），补全区块与"皮肤级 layout override"。

```jsonc
{
  "meta": { "schemaVersion": 1, "id": "fluent", "name": "Fluent 深灰白",
            "personality": "...", "risk": "..." },

  // —— 全局模板（所有皮肤共享；皮肤可覆盖）——
  "layout": {
    "window":        { "width": 960, "height": 540, "radius": 12, "borderless": true },
    "titleBar":      { "height": 34, "paddingLeft": 14, "titleFont": 12,
                       "titleColor": "color.titleText", "iconSize": 9,
                       "showIcon": true, "draggable": true, "hideInFullscreen": true,
                       // 皮肤按钮：位于三键左侧、间隔 gap（决策 1）
                       "skinButton": { "show": true, "size": 28, "gap": 6, "iconSize": 13,
                                       "iconColor": "color.winIcon",
                                       "hoverBg": "color.winHoverBg", "pressBg": "color.winPressBg",
                                       "menuRadius": 8, "menuItemH": 26 } },
    "windowButtons": { "width": 44, "height": 34, "iconSize": 10, "iconStroke": 1.2,
                       "spacing": 0, "radius": 0,
                       "iconColor": "color.winIcon",
                       "hoverBg": "color.winHoverBg", "pressBg": "color.winPressBg",
                       "closeHoverBg": "color.winCloseHoverBg",
                       "closeHoverIcon": "color.winCloseHoverIcon",
                       "show": ["min", "max", "close"], "order": ["min","max","close"] },
    "stage":         { "bg": "color.stageBg", "radiusFollowsWindow": true,
                       "vignette": 0.0, "fit": "cover" },   // cover=短边填满/居中/裁切（见 §6.3）
    "controlBar":    { "height": 44, "paddingX": 14, "gap": 11, "radius": 0,
                       "button": { "boxSize": 26, "hitSize": 30, "radius": 7,
                                   "circle": false, "iconSize": 12, "pitch": 34,
                                   "iconColor": "color.icon",
                                   "disabledColor": "color.iconDisabled",
                                   "hoverBg": "color.btnHoverBg", "pressBg": "color.btnPressBg" },
                       "buttons": ["play","stop","speed","mute","volume","pip","fullscreen"] },
    "progress":      { "height": 3, "radius": 2, "knobSize": 13, "knobSizeHover": 18,
                       "knobHaloDrag": 26, "knobShape": "circle",
                       "trackColor": "color.track", "bufferColor": "color.buffer",
                       "playedColor": "color.played", "knobColor": "color.knob",
                       "tickW": 2, "tickH": 11, "tickColor": "color.chapterTick" },
    "volume":        { "width": 76, "height": 4, "iconSize": 13, "knobSize": 11,
                       "knobSizeHover": 15, "hitPad": 8 },
    "thumbPreview":  { "width": 96, "height": 54, "radius": 6, "gapAbove": 30 },
    "mediaBadge":    { "font": 11, "radius": 3, "padX": 7, "padY": 2, "marginL": 10,
                       "rowGap": 6, "originX": 12, "originYFullscreen": 12,
                       "originYWindow": 10, "bg": "color.badgeBg", "fg": "color.badgeText" },
    "osd":           { "radius": 8, "edgeGap": 14, "topGap": 60,
                       "volW": 64, "volH": 150, "barThick": 4, "barLen": 70,
                       "seekH": 56, "maxHRatio": 0.2, "font": 12,
                       "fadeIn": 0.15, "hold": 1.2, "fadeOut": 0.3,
                       "iconGap": 9, "iconPad": 30, "rightPad": 24, "textGap": 18 },
    "promptBar":     { "font": 12, "barH": 40, "btnW": 52, "btnH": 24,
                       "barRadius": 8, "btnRadius": 6, "pad": 12, "gap": 8,
                       "maxW": 640, "holdSec": 10.0, "fadeSec": 0.3 },
    "ctxMenu":       { "padX": 12, "checkW": 20, "rightPad": 16, "itemH": 26,
                       "sepH": 9, "padY": 5, "radius": 8, "anchorOffset": 2 },
    "speedControl":  { "font": 11, "buttonW": 40, "itemH": 24, "menuPadY": 5,
                       "presets": [0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 3.0] },
    "motion":        { "idleHideSec": 2.5, "fadeSec": 0.3, "hoverFadeSec": 0.12,
                       "pressFadeSec": 0.07, "pressScale": 0.92, "dblClickSec": 0.3,
                       "videoResizeFps": 30, "animFps": 30 }
  },

  // —— 皮肤（颜色/形状；可整块覆盖 layout）——
  "skins": [
    { "id": "fluent", "name": "Fluent 深灰白",
      "shape": { "windowRadius": 12, "progressRadius": 2, "knobShape": "circle",
                 "playButtonShape": "circle", "playButtonTinted": false },
      "colors": { "barBg": "rgba(26,26,30,0.84)", "played": "#ffffff", "...": "..." },
      "layout": { /* 可选：只写要覆盖的块，如 controlBar.button.radius=7 */ } }
  ]
}
```

**取值形式**：颜色字符串（`#rrggbb` / `rgba(r,g,b,a)`）；数值；布尔；枚举（`circle|square`）；字符串引用 `"color.<token>"`（引用全局调色板，避免重复）。
**合并规则**：深度合并；数组整体替换；皮肤级 `layout` 与全局 `layout` 逐块深合并。

---

## 4. 引擎架构

```
assets/skins/*.json ──┐
用户皮肤目录 ──────────┤→ ThemeLoader(解析/校验/深合并/回退) → Theme(不可变)
                       │                                          │
settings.json(ui.skin)─┘                                          ▼
                                                        ThemeStore(原子快照 + 订阅)
                                                                  │ current() 每帧取
                    ┌───────────────┬───────────────┬────────────┴──────────┐
                 RenderLoop      chrome/widgets   player_view/empty_state  regions
```

- **`ThemeStore`**：持 `std::shared_ptr<const Theme>`（原子交换）；`current()` 返回当帧快照；`swap(newTheme)` 后通知订阅者（= 请求整窗重绘 + `publish_wake`）。渲染线程每帧取一次 shared_ptr（生命周期由当帧持有，安全）。
- **`ThemeLoader`**：读文件 → `MiniJson` 解析 → 逐块深合并默认 → 校验（键白名单/类型/枚举）→ 生成 `Theme`。内置 6 套以资源文件随包（`assets/skins/`），缺失时用编译期默认。
- **切换入口**：托盘菜单/右键菜单"皮肤"子项 → `loader.load(id)` → `store.swap()` → 全窗重绘 → `Config::patch(ui.skin)` 落盘。
- **热重载（M4）**：文件 mtime 轮询 / 手动"重载皮肤"；失败保留旧快照不崩。

---

## 5. 四大区域如何"灵活配"

### 5.1 标题栏（`titleBar`）
可配：`height / paddingLeft / titleFont / titleColor / showIcon / iconSize / draggable / hideInFullscreen / bg / borderBottom`。
现状迁移：`topBarH / topBarPadL / titleFont`；补 `showIcon / draggable / hideInFullscreen`（现为硬编码行为）。

**皮肤按钮（决策 1）**：`titleBar.skinButton` —— 位于**三键最小化左侧、间隔 `gap` 之后**；
点击弹出皮肤列表（复用右键/倍速菜单样式），选中即运行时换肤。可配 `show/size/gap/iconSize/iconColor/hoverBg/pressBg/menuRadius/menuItemH`。

### 5.2 顶部按钮（`windowButtons`）
可配：`width / height / iconSize / iconStroke / spacing / radius / iconColor / hoverBg / pressBg / closeHoverBg / closeHoverIcon / show[] / order[]`。
- `show/order` 让"要不要最小化/最大化、次序如何"变成配置（现写死 min,max,close）。
- 图标形状本期仍用内置矢量；`iconStroke`（线宽）与 `iconSize` 可配。

### 5.3 视频渲染区（`stage`）
**能力边界须写清**：视频帧由 mpv 出到 FBO，皮肤只能控**承载面**，不能控解码/缩放算法。
可配：`bg`（无画面/letterbox 底色）、`radiusFollowsWindow`（窗口圆角裁剪画面，全屏=直角）、`vignette`（外圈渐变遮罩，可选，nanovg 一层径向渐变）、`fit`（**默认 `cover`**：保持宽高比、居中、按短边填满、超出边界不裁→不渲染；见 §6.3）。
不可配：解码器、硬解/软解。

### 5.4 控制按钮（`controlBar`）
可配：
- 条：`height / bg / borderTop / paddingX / gap / radius`。
- 按钮：`boxSize / hitSize / radius / circle(圆/方) / iconSize / pitch / iconColor / disabledColor / hoverBg / pressBg`。
- **按钮集合与顺序**：`buttons[]`（如 `["play","prev","next","stop","speed","mute","volume","pip","fullscreen"]`）；缺省即不画。
- **条件可见**：`stop` 与 `prev/next` 互斥（d158 语义）保留为内建规则；是否显示整组由 `buttons[]` 控制。
- 每按钮微调：允许 `controlBar.overrides.{play|speed|...}` 覆盖上述任一项（如 `speed.buttonW`）。

### 5.5 其余控件
`progress / volume / thumbPreview / mediaBadge / osd / promptBar / ctxMenu / speedControl` 各成块（token 见 §3）。其中 `ctxMenu` 与 `osd` 内部间距、`mediaBadge` 位置当前是硬编码 → **必须先提 token**（§7 改造清单）。

---

## 6. 关键设计与边界

### 6.1 颜色引用
支持 `"color.xxx"` 引用全局调色板，减少重复；解析时解引用。

### 6.2 形状能到什么程度（决策 5：本期实现）
- **本期实现**：窗口/进度/按钮/菜单**圆角**；`circle|square`（进度点、播放键、控制钮、窗口三键、皮肤键）；
  图标**线宽** `iconStroke`、**尺寸** `iconSize`、**着色**；neon 式描边（`playButtonTinted`）。
- **本期不做**：任意 path/多边形按钮、用户自定义矢量图标。后续可加 `iconSet` 维度（内置多套矢量）。

### 6.3 `fit`（视频填充）—— 语义与实现
`fit` = **视频画面如何填进窗口矩形**（等价 CSS `object-fit`）：

| 取值 | 行为 | 结果 |
|---|---|---|
| `contain` | 保持宽高比，完整显示整幅 | 比例不符时留黑边（letterbox/pillarbox） |
| **`cover`（默认）** | 保持宽高比，**居中、按短边填满**，超出边界**裁掉不渲染** | **不变型、无空白**；画面四边被裁（可能切掉字幕/人物） |
| `stretch`（不推荐，可选） | 拉伸到满，不保持比 | 画面变形 |

**实现（关键：不自己算裁切）**：mpv 原生属性 `panscan` 就是这件事 ——
`0.0 = contain（不裁）`、`1.0 = cover（缩放到填满、居中、裁掉溢出）`，且**保持宽高比、不变型**。
故 `fit` 只需映射到 `mpv_bridge::set_panscan()`：`contain→0`、`cover→1`（`stretch` 需另走
`video-aspect-override`，本期不做）。应用时机：`load_uri` 后 + 皮肤切换时。
`warn`：mpv 内部缩放，不改解码/画质；裁切发生在视频层，窗口圆角裁剪仍由 nanovg 负责。

### 6.4 运行时切换的线程模型
`Theme` 一经替换即不可变；渲染线程当帧取 shared_ptr 本地持有，主线程换肤只做原子指针交换，二者无锁竞争。切换后触发 `request_full_repaint()`。

---

## 7. 文件级改造清单

| 文件 | 改动 |
|---|---|
| `src/ui/theme.h` | 保持单一结构；补齐 §3 分区 token（stage/ctxMenu/osd/mediaBadge 缺失项）；`Theme` 变为可完整从数据构造 |
| `src/ui/theme.cpp` | 6 套内置降级为"编译期默认"；`Theme::get` 改为由 `ThemeStore` 提供 |
| **新增** `src/app/theme_loader.{h,cpp}` | JSON 解析（复用 `MiniJson`）/校验/深合并/回退 |
| **新增** `src/app/theme_store.{h,cpp}` | 不可变快照 + 原子交换 + 订阅通知 |
| `src/app/config.{h,cpp}` | `ui.skin` 读写（已有读）；皮肤目录键 `ui.skin_dir` |
| `src/main.cpp` | 初始化 `ThemeStore`；菜单/托盘"皮肤"切换入口；落盘 |
| `src/app/render_loop.{h,cpp}` | 持 `ThemeStore&`，每帧取 `current()`；提取徽章 `12/+10/+6` 字面量 |
| `src/player/mpv_bridge.{h,cpp}` | 新增 `set_panscan(double)`；`fit` 映射（`contain=0`/`cover=1`），`load_uri` 后与换肤时应用 |
| `src/ui/views/chrome.{h,cpp}` | 提取 ctxMenu/OSD 内部字面量；控制钮按 `buttons[]` 渲染 |
| `src/ui/widgets.{h,cpp}` | `circle|square` 化按钮/滑块；线宽 token |
| `src/ui/views/player_view.cpp` | 顶栏偏移 `+4/+12/0.45w` 提 token；读数取自 `titleBar`/`mediaBadge` |
| `src/ui/views/empty_state.cpp` | 舞台/字标取自 `stage`/`titleBar` |
| `assets/skins/{fluent,frost,amber,teal,neon,mono}.json` | 由现有 `theme.cpp` + `skins.json` 合并导出（消除双真值） |
| `tools/skin_lint.py` + `tools/gen_skins_preview.py` | schema 校验；**从 JSON 生成** `design/ui_skins_preview.html`（消除第四处真值） |
| `AGENTS.md` 规则 6 | 修订措辞：数据源 = `assets/skins/*.json`，`theme.h` 只留 schema 默认 |

---

## 8. 里程碑与验收

| # | 交付 | 验收 |
|---|---|---|
| **M1 单一真值** | 6 套皮肤导出为 JSON；`ThemeLoader` 解析 + 校验 + 回退；C++ 只留默认（**不换运行时**） | 用 JSON 生成的 Theme 与现有 6 套**逐字段一致**；缺键/坏值回退不崩；`skin_lint` 通过 |
| **M2 运行时切换** | `ThemeStore` + 全链路每帧取 + 菜单/托盘切换 + 落盘 | 运行中切 6 套即时生效、无闪烁/无越界；重进保持 |
| **M3 区域化 + 去字面量** | 四区及其余控件 token 补齐；`ctxMenu/osd/mediaBadge` 字面量清零；预览页改为生成式 | 规则 6 全量达标（无未 token 尺寸/颜色）；预览页与运行一致 |
| **M4 用户皮肤 + 热重载** | 外部目录、`schemaVersion`、mtime 热重载 | 丢入自定义 json 即用；坏皮肤不影响运行 |
| **M5（可选）图标集/形状扩展** | `iconSet`、更多形状 | 可选皮肤换图标风格 |

**统一验收**：切皮肤不重启；四件发布产物含 `assets/skins/`；`clang-format`/`ledger_check` 通过。

---

## 9. 风险

| 风险 | 对策 |
|---|---|
| `const Theme&` 全链路改造面广 | 用 `shared_ptr` 当帧快照；先 M1（不改运行时）再 M2 |
| 解析性能 | 仅切换时解析，不每帧；缓存 |
| 兼容旧配置 | `ui.skin` 保留；旧键别名映射 |
| JSON 与 C++ 再漂移 | 内置 JSON 由代码导出生成 + `skin_lint` 入 CI/打包前检查 |
| 与规则 6 冲突 | M1 同步修订规则 6 措辞 |
| 视频区能力被高估 | §5.3/§6.3 明确"只控承载面"，`fit` 单列 |

---

## 10. 决策点（已拍板，2026-09-19）

1. **换肤入口**：✅ **两者** —— **托盘菜单为主、右键菜单为辅**；**并在顶部标题栏「三键最小化按钮左侧、间隔之后」新增"皮肤按钮"**（点击弹出皮肤列表，选中即时换肤）。见 §5.1/§5.2。
2. **皮肤级 layout**：✅ **允许**（皮肤块与全局 `layout` 深合并；只写要覆盖的块）。
3. **`fit`**：✅ **本期实现，且默认 `cover`** —— 保持宽高比、**居中、按短边填满、超出边界不渲染（裁切）**，**不变型、无空白**。走 mpv `panscan`（`cover=1`）；`contain=0` 保留为可选值。
4. **用户皮肤目录**：✅ `%APPDATA%/FlashRec/skins/`。
5. **图标形状**：✅ **本期实现** ——「圆/方/线宽/尺寸」（进度点、播放键、控制钮、窗口键、皮肤键）；任意矢量 path 延后。

---

## 11. 异常与回退：保证「JSON 坏了也出默认皮肤」

**核心原则**：皮肤加载**永远不是"能渲染"的前提**。程序在任何时刻都必须持有一份**完整有效**的 `Theme`；
JSON 只做"**覆盖**"，不参与"从零构造"。

### 11.1 分层防御链（任一层坏 → 退到下一层）

| 层 | 来源 | 失败后果 |
|---|---|---|
| **L0 编译期默认** | C++ `Theme::make_default()`，零 I/O、零解析 | 终极兜底，**永不失效** |
| L1 内置皮肤 JSON | `assets/skins/*.json` | 坏 → 回 L0 |
| L2 用户皮肤 JSON | 用户皮肤目录 | 坏 → 回 L1（或上一个 good） |
| L3 上次已知良好 | 内存缓存 / `ui.skin` | 启动即失败时不覆盖用户配置 |

### 11.2 字段级容错（关键设计）
构造顺序 = `Theme t = Theme::make_default();` 然后**逐字段按需覆盖**：
- 只有「键存在 **且** 类型对 **且** 范围/枚举合法」才写入；否则**保留默认** + `warn(文件/键/原因)`。
- 结果：皮肤里几处笔误只让**那几项**回落默认，**其余照常生效**，不会整份报废。
- **结构性错误**（JSON 语法错 / 根不是对象 / `schemaVersion` 不支持）→ **整份拒绝**，回退上层。

### 11.3 校验规则（白名单 + 夹取）
- **颜色**：新增 `parse_color_checked`（现有 `parse_color` 失败返回品红）——加载期失败**保留默认色**，不把品红画上屏。
- **数值**：尺寸夹取合理区间（`>0` 且设上限）；比例/alpha 夹 `0..1`；`NaN/Inf` 拒绝。
- **枚举**：`circle|square` 等非法值 → 默认。
- **未知键**：忽略 + warn（不崩、不终止）。
- **版本**：`schemaVersion > 支持上限` → 拒绝（避免按旧规则误读新文件）。

### 11.4 原子性与"不改坏现场"
- `ThemeLoader::load()` 返回 `Result{ok, Theme}`；**仅 `ok` 才 `store.swap()`**；失败保留旧快照。
- `ThemeStore::current()` **永不为 null**；`swap(nullptr)` 直接忽略。
- 加载/切换全程 **try/catch，绝不跨线程抛异常**。

### 11.5 初始化时序（保证首帧就有皮肤）
1. 主线程先 `ThemeStore(Theme::make_default())` —— 构造即有效；
2. 再尝试 `load(cfg.skin)`：成功 → swap；失败 → 保持默认并 warn；
3. 最后才 `RenderLoop.start()`。
⇒ **首帧必然有可用 Theme**，且与 `assets/` 是否存在无关。

### 11.6 可观测
- 分级日志：`[SKIN] 加载失败 <文件> 键=<k> 原因=<why>（回落默认）`。
- 可选：一次性 OSD/角标提示"皮肤 X 已回退默认"，让用户知道而非默默生效。

### 11.7 运行期切换的失败处理
切换失败（文件被删/写坏）→ **保持当前皮肤不动**，只日志；不出现"切到一半半成品"。

### 11.8 回归测试矩阵（每项断言：仍出默认皮肤且进程不崩）
空文件 / 截断 JSON / 根是数组 / 未知 `schemaVersion` / 坏颜色 / 数值写成字符串 / 负数或超大尺寸 / `NaN` /
缺块 / 未知键 / 重复键 / BOM / GBK 编码 / 只读文件 / 目录不存在 / 切换中途删除文件。

> 结论：**"默认皮肤"是引擎的不变量（invariant），不是加载结果。** 只要 L0 在，任何 JSON 异常都只影响"能配到多少"，不影响"能不能画"。
