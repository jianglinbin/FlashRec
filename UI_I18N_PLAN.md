# UI 多语言（i18n）规划

> 状态：**已拍板，待实施**（拍板结论见 §5，2026-10-12）。范围 = **UI 界面文案**的多语言；不含日志、协议字段（DMR/AirPlay
> 报文）、`dlna.friendly_name` 等设备名 —— 这些是协议/用户数据，不是界面文案。
> 台账编号按 `python tools/ledger_check.py` 实际取号为准（v0.6.1 账内排期）。

## 1. 现状盘点（文案全集，2026-10-12 扫描）

用户可见文案当前**硬编码中文字面量**，散落四处：

| 位置 | 内容 | 条数 |
|---|---|---|
| `src/ui/views/chrome.cpp` | OSD 反馈标签（播放/暂停/全屏/退出全屏/画中画/退出画中画/停止/窗口置顶 开·关/解码·自动·软解·NVDEC·DXVA2）+ 动态拼接（`倍速 x`、`窗口 x%`、`画面 x%`）+ 帮助面板（标题 + 13 行快捷键表） | ≈32 |
| `src/app/render_loop.cpp` | 右键主菜单 + 两个二级子菜单（解码四档、窗口大小 50–500%） | ≈20 |
| `src/main.cpp` | 托盘菜单（隐藏/显示主窗口、播放/暂停、下一集、窗口置顶、投到屏幕 N（W×H）· 主屏、重载皮肤、退出）+ 托盘 tooltip「FlashRec 投屏接收」 | ≈12 |
| `src/ui/views/empty_state.cpp` | 顶栏徽标「投屏接收端」、待机引导「等待投屏 · 在播放器的投屏设备中选择本机」、画中画「等待投屏」 | 3 |

合计 ≈65 条。已确认的技术事实：

- **编码链路安全**：托盘 Win32 走 `InsertMenuW` + `utf8_to_wide`，Linux SNI/XEmbed 走
  DBUS/UTF-8 —— 源码统一 UTF-8 即可，无需额外转换层。
- **字体**：nanovg 装的是系统 CJK 字体（Win=msyh/simhei，Linux=NotoCJK/wqy），
  本身覆盖拉丁/西文，**zh/en 双语无需动字体**。未来若加 ja/ko 需重估字体覆盖。
- **托盘菜单每次打开重建**（`menu_provider` 每次回调）、**右键菜单每帧重建** ——
  两处标签天然随运行时切换生效，无需额外刷新管道。
- **OSD/帮助面板/待机文案是绘制段**，切语言后需触发一次全帧重绘（add_all）。

## 2. 方案

### 2.1 i18n 模块（`src/app/i18n.h/.cpp`）

- `StrId` 枚举集中定义全部 key（编译期查全，漏译 = 编译/检查脚本双重拦截）。
- 每语言一张 `const char*` 静态表；`tr(StrId)` 按当前语言查表，缺行回落 zh-CN。
- **放 `src/app/` 层**：`ui`/`main`/`render_loop` 本就 include app 层，分层单向依赖
  不破坏（铁律：ui/dmr/player/cast 互不 include，只走 event_bus —— i18n 不属于
  这四者，是 app 基础设施，与 config/str_util 同级）。
- **编译期内置语言包**（首版 zh-CN + en-US），不引运行时 JSON 加载 —— 与皮肤
  外置 JSON 的思路不同：文案量小、改动走版本发布，省一套加载/校验/回落逻辑。
  若未来要开放社区翻译，再补外置包机制（M3 之后）。
- **禁止拼接式翻译**：现有 `"倍速 " + format_speed(...)` 一类改为带占位的
  format 字符串（`osd.speed_fmt = "倍速 {}"` / `"Speed {}"`），语序差异交给整句。

### 2.2 语言选择与持久化

- `settings.json` 新增 `ui.language`：`"auto" | "zh-CN" | "en-US"`，默认 `auto`。
- `auto`：Windows 用 `GetUserDefaultUILanguage()`，Linux 用 `LC_MESSAGES`/`LANG`
  探测；`zh*` → zh-CN，其余一律 en-US（保守回落，未收录语言全走英文）。
- 持久化走既有 `config.h` 的文本级修补（`patch_settings`，组路径 `ui`），不引 JSON 库。

### 2.3 运行时切换（热生效）

- 切换入口（已定，见 §5）：右键菜单「语言 / Language」子菜单 + 托盘同名子菜单，
  勾选态镜像 `ui_language_`（与 d342 置顶 / d353 解码子菜单同款交互）。
- 热生效路径：设 i18n 当前语言 → 主线程触发 `add_all` 全帧重绘（OSD/帮助面板/
  待机文案下一帧即新语言）→ 右键/托盘菜单天然生效 → 托盘 tooltip 需补一个
  `tray::set_tooltip()`（否则 tooltip 到重启才更新；Win=Shell_NotifyIcon NIM_MODIFY，
  Linux SNI 改 Title —— 若嫌麻烦 v1 可接受「tooltip 需重启」并写进已知限制）。

### 2.4 README 中英双语

现状：`README.md` 149 行纯中文，9 个小节（预览/下载/特性/构建/打包/用法/目录结构/说明/许可）。

- **双文件方案**（GitHub 社区惯例，优于单文件上下堆叠）：`README.md`（默认中文，
  面向国内用户主体）+ `README.en.md`（英文全文），两份文件顶部各加一行语言
  切换链接（`简体中文 | English`）。GitHub 自动把 `README.en.md` 视为英文版本。
- **篇幅控制**：英文版不逐字直译 —— 构建命令、表格、badge、代码块原样复用，
  特性列表等散文段意译，两份文件保持在 ~150 行量级。
- **同步维护规则**：此后 README 内容变更必须双份同改（写入 M4 验收 +
  `i18n_check.py` 加一条轻校验：两份文件二级标题数量一致，防单向漂移）。
- **公开发布联动**：README 走 `D:\dev\FlashRec-publish` 快照外发流程，双语化后
  重导出时两份文件都在排除清单**之外**（本来就该外发），无需改导出规则；
  仅注意脱敏扫描把 README.en.md 一并纳入。

## 3. 文案 key 初稿（≈65 条，落地时以本表为真值）

```
# OSD（chrome.cpp case 表）
osd.play / osd.pause / osd.fullscreen / osd.exit_fullscreen / osd.pip /
osd.exit_pip / osd.stop / osd.always_top_on / osd.always_top_off
osd.decode_auto / osd.decode_sw / osd.decode_nvdec / osd.decode_dxva2
osd.speed_fmt / osd.window_fmt / osd.zoom_fmt          # 带占位 {}

# 帮助面板（chrome.cpp）
help.title / help.play_pause / help.volume / help.mute / help.seek /
help.fullscreen / help.exit_fs_pip / help.always_top / help.window_size /
help.zoom / help.pan / help.zoom_reset / help.panel

# 右键菜单（render_loop.cpp）
ctx.play_pause / ctx.prev / ctx.next / ctx.fullscreen / ctx.exit_fullscreen /
ctx.pip / ctx.skin / ctx.media_info / ctx.cast_auto_fs / ctx.always_top /
ctx.decode / ctx.window_size / ctx.stop / ctx.exit
ctx.decode_sw / ctx.decode_auto / ctx.decode_nvdec / ctx.decode_dxva2
# 窗口大小子菜单是纯数字档位（50%–500%），无需翻译

# 托盘（main.cpp）
tray.show / tray.hide / tray.play / tray.pause / tray.next / tray.always_top /
tray.cast_screen_fmt / tray.primary / tray.reload_skin / tray.quit /
tray.tooltip

# 待机（empty_state.cpp）
empty.badge / empty.hint / empty.waiting
```

注意点：`tray.cast_screen_fmt` 一条里嵌了序号/分辨率/主屏三段 —— en 语序不同，
拆成 `tray.cast_screen_fmt = "Cast to screen {} ({}×{}){}"` + `tray.primary =
" · Primary"` 可覆盖；落地时逐条过一遍语序。

## 4. 里程碑（v0.6.1 账内，编号按台账实取）

| 阶段 | 内容 | 验收 |
|---|---|---|
| **M1 骨架 + 替换** | `i18n.h/.cpp`（StrId + zh/en 两表 + `tr()`）；`ui.language` 配置读取（含 auto 探测）；chrome/render_loop 全部文案换 key | 中英切 settings.json 后 OSD/右键/帮助面板/待机文案全变；`i18n_check.py` 绿 |
| **M2 托盘** | main.cpp 托盘菜单 + tooltip 换 key；（可选）`tray::set_tooltip()` 热更新 | 托盘菜单双语；Win32/Linux 各验一遍宽字符/UTF-8 |
| **M3 热切换 + 防回潮** | 右键 + 托盘「语言」子菜单（勾选镜像 + 落盘 patch_settings）；`tests/i18n_check.py`：①各语言表 key 与 StrId 全集对齐 ②扫 `src/ui`、`src/app/render_loop.cpp`、`src/main.cpp` 用户可见中文字面量清零（防新文案绕过 i18n） | 运行中切语言 ≤1 帧全 UI 生效；check 脚本进既有检查链 |
| **M4 README 双语** | `README.md` 保持中文 + 新增 `README.en.md` 英文全文；两份顶部加语言切换链接；`i18n_check.py` 补「两份 README 二级标题数量一致」轻校验 | GitHub 上两语言互跳正常；publish 快照重导出后双语文件均在线 |

每阶段一个 dN，改渲染链相关处照例先跑 `flip_math_check.py` +
`render_size_audit.py`；M3 的 add_all 触发点注意脏区铁律（禁 memcmp、
publish_wake）。

## 5. 拍板结论（2026-10-12 已定）

1. **首版语言集合**：zh-CN + en-US ✅（ja/ko/ru 等因字体覆盖排除在 v1 外）。
2. **切换入口**：右键 + 托盘「语言」子菜单（复用 d347/d353 子菜单样式）✅。
3. **托盘 tooltip**：补 `tray::set_tooltip()` 热更新 ✅。
4. **外置语言包**：v2 再议 ✅。
5. **默认语言**：**应用内默认 = `auto` 跟随系统界面语言**（`ui.language` 缺省即 auto，
   探测规则见 §2.2）✅。README 侧说明：GitHub 静态托管无法按访问者系统语言
   自动跳转，故 README 维持「`README.md` 中文默认 + `README.en.md` + 顶部切换
   链接」—— 已是静态托管下最接近"按系统语言"的形态。

## 6. 风险

- **文案换 key 是纯机械替换但量大（≈65 处 × 4 个文件）**：全部命中绘制/菜单
  路径，替换错 key 不崩溃但显示错串 —— M1 完成后逐屏手测一遍（待机/播放/
  全屏/画中画/托盘）。
- **帮助面板宽度**：英文串普遍比中文长 2–3 倍，F1 面板行宽/字号可能需要按
  语言微调（面板是自绘居中排版，超宽会挤出窗口）。落地时用
  `text_width` 实测 en 文案，必要时 help.title 之外缩短个别条目。
- **`auto` 探测**：Windows 的 UI 语言 ≠ 系统区域设置，用户可能系统是英文但
  期望中文 —— `auto` 语义写清「跟随系统界面语言」，用户可手动覆盖。
