# FlashRec 代码审计与通用化整合（2026-11-30）

> 依据：用户指令「逐个文件分析 → 问题记录 → 跨文件冗余综合分析 → 同逻辑代码做成通用代码整合」。
> 本轮已完成
>
> **分析 + 整合落地 + 编译 / 运行验证**
>
> ；台账流水 d562–d565。
> 范围：
>
> `src/`
>
>  全部 120 个 
>
> `.cpp/.h/.c`
>
> （含头文件约 2.5 万行），外加 
>
> `tests/`
>
> 、
>
> `tools/`
>
>  的交叉引用核对。



***

## 0. 结论摘要



| 维度                   | 审计前                                                                                                                                                                   | 审计后                                                                              |
| -------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------- |
| JSON 解析器实现数          | 3 份（`update/json_lite`、`theme_loader` 自研 JVal、`config` MiniJson）                                                                                                      | **2 份**（`app/json` 严格解析；`config` 容错流式读取，契约不同见 §6）                                |
| 颜色解析实现数              | 2 份（`ui/theme.cpp`、`theme_loader.cpp`）                                                                                                                                | **1 份**（`app/color`）                                                             |
| 单调时钟实现数              | 6 份（`main` / `render_loop` / `gst_player` / `player_controller` / `airplay_stream` 的 `mono_ns`、`airplay_source` 的 `mono_sec`；另 `detector` / `downloader` 各一套 ms/s 变体） | **1 份**（`app/time_util.h`）；`now_ms`/`steady_now_sec` 改为薄封装                       |
| trim 实现数             | 3 份（`version` / `http_client` / `release_info`）                                                                                                                       | **1 份**（`str_util::trim_view`）；`starts_with/ends_with` 改用 C++20 `string_view` 内建 |
| 死代码候选（全仓零引用）         | 13 项                                                                                                                                                                  | **0 项**（`portable_swap_helper.c:wmain` 为进程入口，保留）                                 |
| 8 行归一化重复块（跨文件 / 文件内） | 1 组 / 33 组                                                                                                                                                            | **0 组 / 0 组**                                                                    |
| 每帧 `getenv`          | 3 次（`FR_DBG_DAMAGE` ×2、`FR_DBG_VIDEO_MAP`）                                                                                                                            | **0 次**（构造期取一次）                                                                  |
| 每帧播放快照整份拷贝           | 2 处（渲染线程 `snap=snap_cache_`、主循环～125 次 / 秒），每份含 6 个 `std::string`                                                                                                      | **0 处**（版本未变直接引用缓存）                                                              |
| 几何文本测量               | 每帧 `geom_of` 约 5 次 → `nvgTextBounds` 约 10 次                                                                                                                           | `text_width_cached`（8 槽）后典型 0–2 次                                                |

编译：`cmake --build build-ap` **零警告零错误**；冒烟测试 `build/json_smoke.exe` → `SMOKE OK`；启动日志皮肤 `ubuntu-orange（来源=json）`、配置加载、渲染泵正常。



***

## 1. 方法与可复现



1. **自动化扫描**（`build/audit_scan.py`，临时产物不入库）

* 函数定义 vs 全仓引用计数 → 死代码候选；

* 8 行归一化块，跨文件 / 同文件重复检测；

* 热路径信号：`getenv`、`nvgTextBounds`、`std::string` 构造、`std::regex`。

1. **逐文件精读**：`main.cpp`、`render_loop.*`、`gst_player.cpp`、`chrome.cpp`、`config.cpp`、`theme_loader.cpp`、`soap_util.cpp`、`update_install.cpp`、`airplay_stream.cpp`、`airplay_source.cpp`、`widgets.*`、`regions.cpp`、`update/*`、`platform/*`。

2. **交叉引用核对**：死代码候选逐个在 `src/`、`tests/`、`tools/` 全仓 grep，排除入口 / 平台分支误报。

3. **验证闭环**：`build-ap` 全量构建（`FR_AIRPLAY=ON`）→ 启动（`FR_DBG_NO_TRAY=1`）→ 日志 / 截图 → JSON / 颜色 /trim 独立冒烟。



***

## 2. 逐文件问题记录

> 「处置」列：✅= 本轮已改；⏸= 有意保留（理由见 §6）；➖= 扫描无问题。



| 文件                                                                                                                                                       | 发现                                                                                                             | 处置                                                                                    |
| -------------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------- |
| `main.cpp`                                                                                                                                               | 拖拽锚点 7 行在移动 / 缩放两个 lambda 中完全重复；快照每轮整份拷贝（6 字符串）                                                                | ✅ 抽 `anchor_drag()`；快照改引用缓存                                                           |
| `app/render_loop.cpp`                                                                                                                                    | 徽章 `badge` lambda 两份完全重复；每帧 `getenv` 3 次；每帧 `snap = snap_cache_` 整拷贝；帧尾 `last_snap_ = snap` 又拷一次；几何 / 时间文本重复测量 | ✅ lambda 合一；debug 开关入构造；引用缓存；`last_snap_` 按版本号跳过；文本宽度走缓存                              |
| `app/render_loop.h`                                                                                                                                      | `render_ready()` 全仓零引用（写入点仅 `render_ready_.store`）                                                             | ✅ 删除访问器 / 成员 / 写入点                                                                    |
| `app/config.cpp`                                                                                                                                         | `parse_monitors()` 与 `parse_proxies()` 除落点外逐行相同（各～26 行）                                                        | ✅ 合并为 `parse_obj_array(out)`                                                          |
| `app/theme_loader.cpp`                                                                                                                                   | 自带 230 行 JSON 解析器（JVal+JParser），与 `update/json_lite` 同契约；颜色解析与 `theme.cpp` 重复                                  | ✅ 改用 `app/json`；颜色改 `app/color`                                                       |
| `app/str_util.*`                                                                                                                                         | 无 `trim` 公共实现，各模块各自实现                                                                                          | ✅ 新增 `trim_view` / `trim_copy`                                                        |
| `app/json.*`（新）                                                                                                                                          | `update/json_lite` 迁入 app 层（ui/dmr/player/update 均可 include）                                                   | ✅ 全库唯一严格 JSON                                                                         |
| `app/color.*`（新）                                                                                                                                         | `#RRGGBB` / `rgb()` / `rgba()` 唯一解析                                                                            | ✅                                                                                     |
| `app/time_util.h`（新）                                                                                                                                     | `mono_now` / `mono_ns` 唯一实现                                                                                    | ✅                                                                                     |
| `ui/views/chrome.cpp`                                                                                                                                    | 手绘 ✓ 三处逐行相同；菜单行悬停底三处相同；更新 / 帮助 pill 的命中 + 底板各～20 行重复                                                           | ✅ 抽 `menu_check` / `menu_row_hover` / `top_pill_state` / `draw_top_pill_bg`；时间占位宽度走缓存 |
| `ui/widgets.*`                                                                                                                                           | 无菜单行 / 勾选公共件                                                                                                   | ✅ 新增 `menu_row_hover`、`menu_check`、`text_width_cached`                                |
| `ui/regions.cpp`                                                                                                                                         | `geom_of` 每次都对当前 / 剩余时间串做 `nvgTextBounds`（每帧被调 5 次）                                                            | ✅ 改走 `text_width_cached`                                                              |
| `ui/framebuffer.h`                                                                                                                                       | `alloc_width()` / `alloc_height()` 零引用                                                                         | ✅ 删除                                                                                  |
| `ui/nanovg_gl_impl.h`                                                                                                                                    | `font_regular()` 零引用（成员仍用于装载校验）                                                                                | ✅ 删除访问器                                                                               |
| `ui/theme.cpp`                                                                                                                                           | `parse_color` 与 loader 重复，且不支持 `rgb()`                                                                         | ✅ 改调 `app/color`（行为兼容 + 支持 rgb ()）                                                    |
| `dmr/soap_util.cpp`                                                                                                                                      | `find`/`need` 两个 lambda 在 AVTransport / RenderingControl 两份逐行相同                                                | ✅ 抽 `find_arg` / `require_args`                                                       |
| `cast/airplay/airplay_stream.cpp`                                                                                                                        | 传输延迟探针块视频 / 音频两份；`mono_sec` 与主循环重复                                                                             | ✅ 抽 `probe_transit()`；时钟统一                                                            |
| `cast/airplay/airplay_stream.h`                                                                                                                          | `video_hevc()` getter 零引用                                                                                      | ✅ 删除                                                                                  |
| `cast/airplay/airplay_source.cpp`                                                                                                                        | `mono_sec()` 第 6 份时钟实现                                                                                         | ✅ 删除，改 `mono_now()`                                                                   |
| `cast/airplay/annexb_scan.h`                                                                                                                             | `annexb_extract_params()` 零引用（约 34 行）                                                                          | ✅ 删除                                                                                  |
| `player/player_controller.*`                                                                                                                             | `set_panscan()` 自 d425 退役后零调用                                                                                  | ✅ 删除声明与定义                                                                             |
| `player/gst/gst_player.cpp`                                                                                                                              | `is_http()` 零引用；`mono_now()` 自带 start-relative 基准                                                              | ✅ 删除；时钟统一                                                                             |
| `platform/window_glfw.*`                                                                                                                                 | `take_size_dirty()` / `mark_size_dirty()` / `size_dirty_` 无消费者（渲染线程 d47 起自算尺寸）                                 | ✅ 整链删除（含 WM\_SIZE/WM\_DPICHANGED 调用点）                                                 |
| `platform/update_install.cpp`                                                                                                                            | `install_shape_name()` 在 Win/Linux/ 兜底三个分支各写一份（同一 switch）                                                      | ✅ 提到公共作用域，单份实现                                                                        |
| `platform/tray_sni_linux.cpp`                                                                                                                            | 两处 `if (r<0){unref;return r;}` 相同收尾                                                                            | ✅ 抽 `drop_reply()`                                                                    |
| `update/release_info.cpp`                                                                                                                                | 自带 `starts_with`/`ends_with`/`trim_view`                                                                       | ✅ 改用 `std::string_view` 内建 + `str_util::trim_view`                                    |
| `update/release_info.h`                                                                                                                                  | `has_signature()` 零引用                                                                                          | ✅ 删除                                                                                  |
| `update/version.cpp` / `update/http_client.cpp`                                                                                                          | 各带一份 `trim`                                                                                                    | ✅ 删除，改 `trim_view`                                                                    |
| `update/detector.cpp` / `update/downloader.cpp`                                                                                                          | 各自 `steady_now_sec` / `now_ms`                                                                                 | ✅ 改薄封装到 `mono_now`/`mono_ns`                                                          |
| `update/endpoint_policy.h`                                                                                                                               | `cooling()` / `health()` 零引用                                                                                   | ✅ 删除                                                                                  |
| `update/json_lite.h`                                                                                                                                     | `is_null()` / `is_bool()` 零引用                                                                                  | ✅ 删除（`is_number/string/array/object` 保留，release\_info 在用）                             |
| `update_service.*`、`http_client.h`、`gena.cpp`、`dmr_device.cpp`、`soap_util.h`、`i18n.*`、`log.*`、`event_bus.*`、`fit_math.h`、`theme.h`、`update_dialog.cpp` 等 | 扫描无重复块 / 零引用；逻辑按职责分层，未见跨层拷贝                                                                                    | ➖                                                                                     |
| `platform/portable_swap_helper.c`                                                                                                                        | `wmain` 零引用 = 进程入口                                                                                             | ⏸ 保留                                                                                  |



***

## 3. 跨文件冗余综合分析

### 3.1 基础原语（已收敛）



| 原语        | 原实现位置                                                                                                                    | 收敛后                                                  |
| --------- | ------------------------------------------------------------------------------------------------------------------------ | ---------------------------------------------------- |
| JSON 严格解析 | `update/json_lite.*` + `app/theme_loader.cpp`（JVal/JParser）                                                              | `app/json.*`（namespace `fr::json`，含深度 / 体积上限、字节偏移报错） |
| 颜色        | `ui/theme.cpp:parse_color`、`theme_loader:parse_color_checked`                                                            | `app/color.h`（`#RRGGBB` / `rgb()` / `rgba()`）        |
| 单调时钟      | `main` / `render_loop` / `gst_player` / `player_controller` / `airplay_source`(`mono_sec`) / `airplay_stream`(`mono_ns`) | `app/time_util.h:mono_now/mono_ns`                   |
| 空白裁剪      | `version` / `http_client` / `release_info` / `str_util` 内 lambda                                                         | `str_util::trim_view/trim_copy`                      |
| 前缀 / 后缀判定 | `release_info` 自写                                                                                                        | `std::string_view::starts_with/ends_with`（C++20）     |
| 时间字符串测量   | `regions::geom_of`、`chrome::bar_hit`、`render_loop` 徽章                                                                    | `widgets::text_width_cached`                         |

### 3.2 结构性重复（已整合）



* **顶栏 pill 按钮**：更新按钮与帮助按钮的「展开 / 收起命中口径 + 悬停 / 按压底板」同构 → `top_pill_state` + `draw_top_pill_bg`。

* **菜单行**：皮肤菜单 / 右键菜单 / 倍速菜单三处手绘 ✓ 与悬停底 → widgets 公共件。

* **对象数组解析**：`monitors[]` 与 `proxies[]` → 一个 `parse_obj_array`。

* **SOAP 入参**：两个服务的 `find/need` → 公共 `find_arg/require_args`。

* **AirPlay 探针**：视频 / 音频两份 → `probe_transit`（并修正：纯音频会话此前从不锚定）。

* **安装形态名**：三平台分支三份 switch → 一份。

* **拖拽锚点**：移动 / 缩放两处 → `anchor_drag`。

### 3.3 仍然保留的相似代码（有意）



| 位置                                   | 原因                                                                                               |
| ------------------------------------ | ------------------------------------------------------------------------------------------------ |
| `config.cpp` MiniJson                | **容错流式读取**：坏键跳过、逐键回默认、未知数组配对跳过；与 `app/json` 的「严格、整体失败」契约相反。settings.json 是用户可手改文件，容错优先（d562 决议）。 |
| `tray_sni_linux.cpp` 两段 D-Bus 容器装配   | 语义不同（属性变体 vs 菜单项结构），仅收尾相同（已抽 `drop_reply`）。                                                      |
| `update_install.cpp` 各平台 `#else` 桩函数 | 平台契约要求同签名，不能合并。                                                                                  |



***

## 4. 执行性能（已落地）



| 改动                                      | 位置                                                       | 收益                                                          |
| --------------------------------------- | -------------------------------------------------------- | ----------------------------------------------------------- |
| 播放快照零拷贝（版本未变直接引用）                       | `render_loop.cpp`、`main.cpp`                             | 播放 25fps 时省～300 次 / 秒 `std::string` 分配；主循环空闲期 125 次 / 秒同样归零 |
| `last_snap_` 按版本号跳过                     | `render_loop.cpp`                                        | 再省 6 字符串 / 帧拷贝                                              |
| `getenv` 构造期取值                          | `render_loop.cpp`                                        | 每帧 3 次系统调用 → 0（调试开关不支持热改，符合现状）                              |
| `text_width_cached`（8 槽、`thread_local`） | `widgets.*`、`regions.cpp`、`chrome.cpp`、`render_loop.cpp` | 时间串 / 占位 / 徽章文本每帧由～13 次 `nvgTextBounds` 降到典型 0–2 次          |
| 徽章胶囊 lambda 合一                          | `render_loop.cpp`                                        | 消除两份维护点（后续调样式只改一处）                                          |

**实测**：空闲帧 `整帧 avg=1.5ms`（改前 1.3–1.7ms 同量级，帧时不升）；本轮的收益主要在**稳态 CPU / 分配抖动**，不改变单帧上限。

**未继续项**（保留证据，供后续决策）：



1. `geom_of` 仍被 5 处调用（regions / 悬停键 / 菜单布局 / 底栏绘制）。文本测量已缓存，剩余为纯算术（\~ 百次浮点 + 2 次 `snprintf`），收益低于改签名的风险。

2. 徽章 3 行文本每帧重建（i18n + 字符串拼接，约 10 次分配 / 帧）。数据源 2Hz 才变，可按 media 键缓存；本轮未做，避免在审计批次里引入新的状态机。

3. `UpdateService::snapshot()` 每轮主循环加锁拷贝（主循环活跃期 125 次 / 秒）。结构体小（无字符串），锁竞争低，留待性能专项。



***

## 5. 死代码清单（本轮删除）



| 符号                                                        | 位置                         | 判据                           |
| --------------------------------------------------------- | -------------------------- | ---------------------------- |
| `render_ready()` + `render_ready_`                        | `render_loop.h/.cpp`       | 仅写不读                         |
| `video_hevc()`                                            | `airplay_stream.h`         | getter 零调用（setter 在用）        |
| `annexb_extract_params()`                                 | `annexb_scan.h`            | 零调用（参数集预滚走 `annexb_scan` 标志） |
| `take_size_dirty()` / `mark_size_dirty()` / `size_dirty_` | `window_glfw.h/.cpp`       | 脏标志无消费者                      |
| `is_http()`                                               | `gst_player.cpp`           | 零调用                          |
| `alloc_width()` / `alloc_height()`                        | `framebuffer.h`            | 零调用                          |
| `font_regular()`                                          | `nanovg_gl_impl.h`         | 零调用                          |
| `EndpointPolicy::cooling()` / `health()`                  | `endpoint_policy.h`        | 零调用                          |
| `json::Value::is_null()` / `is_bool()`                    | `app/json.h`               | 零调用                          |
| `ReleaseInfo::has_signature()`                            | `release_info.h`           | 零调用                          |
| `PlayerController::set_panscan()`                         | `player_controller.h/.cpp` | d425 起退役                     |
| `portable_swap_helper.c:wmain`                            | 平台 helper                  | **保留**：进程入口，非死代码             |



***

## 6. 保留决策与理由



1. **config 的 MiniJson 不并入&#x20;**`app/json`：契约相反（容错流式 vs 严格整体）。强行合并会让「一处坏值 → 全部配置回默认」，属于行为回退。

2. `app/json`**&#x20;放 app 层**：`ui` / `dmr` / `player` / `update` 都允许依赖 `app`（AGENTS.md 规则 2），避免 `ui → update` 的违规依赖。

3. `text_width_cached`**&#x20;用&#x20;**`thread_local`：`geom_of` 同时被渲染线程与主线程调用（命中测试 / 区域构建），共享静态缓存会数据竞争。

4. **AirPlay 音频探针改为共用锚点**：原实现只有视频支路锚定，纯音频会话永不产生探针值；改动仅影响日志 / 诊断，不影响投送。

5. `tray_sni_linux.cpp`**&#x20;改动未在 Windows 编译**（`__linux__` 分支）：需在 Linux 打包机（vm1）随 M5 一并编译验证。



***

## 7. 验证记录



| 项                                                      | 结果                                                                             |
| ------------------------------------------------------ | ------------------------------------------------------------------------------ |
| `cmake --build build-ap`（FR\_AIRPLAY=ON，MSVC 2022，/W3） | **零警告零错误**，`bin/flashrec.exe` 产出                                               |
| `build/json_smoke.exe`（JSON / 颜色 /trim 共 12 条断言）       | `SMOKE OK`                                                                     |
| 启动（`FR_DBG_NO_TRAY=1`）                                 | `[SKIN] 当前皮肤 = ubuntu-orange（来源=json）`、`配置加载完成`、`[GST] 运行时 1.26.11`、`TLS 支持=是` |
| 渲染泵                                                    | `帧数=23 整帧 avg=1.5ms max=6.4ms`（空闲心跳）                                           |
| 截图                                                     | `audit_ui.png`（960×540，顶栏 / 舞台 / 底栏淡出符合预期）                                     |
| 全仓复扫                                                   | 死代码候选 0（wmain 除外）、跨文件重复块 0、文件内重复块 0                                            |
| 台账                                                     | d562–d565，`python tools/ledger_check.py` 退出码 0                                 |



***

## 8. 后续建议（未在本轮展开）



1. **Linux 侧编译验证**：`tray_sni_linux.cpp` 的 `drop_reply` 与 `update_install.cpp` 的公共 `install_shape_name` 需在 vm1 随打包跑一次（M5）。

2. **把审计扫描脚本入库**：`build/audit_scan.py` 目前是临时产物；建议移入 `tools/audit_scan.py` 作为回归门禁（可选 CI job）。

3. **性能专项（若还要压）**：徽章文本缓存（media 键）、`geom_of` 单份传递、`UpdateService::snapshot` 无锁快照。

4. **AirPlay 验收**：有声 / 时延 / 30 分钟长跑仍待真机复投（d536 线未闭环项）。