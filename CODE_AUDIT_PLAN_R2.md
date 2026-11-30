# FlashRec 逐文件审计（第二轮 · 全量覆盖）2026-11-30

> 前置：`CODE_AUDIT_PLAN.md`（第一轮，台账 d562–d566）已收敛 JSON / 颜色 / 时钟 / trim 四类基础原语，删除 14 项死代码，8 行重复块归零。
> 本轮依据用户指令重新执行「读取文件 → 文件分析 → 问题记录 → 下一文件 → … → 跨文件综合 → 同逻辑通用化」，把粒度下沉到 4–6 行块、函数级同构、字段级死写、热路径分配。
>
> 分析口径：冗余（文件内）｜跨文件冗余｜死代码（含只写字段 / 零调用 API / 未用参数）｜执行性能（分配、拷贝、锁、逐帧计算、系统调用）。
> 处置列：✅ 本轮已改；⏸ 有意保留（理由见 §5）；➖ 无问题。

## 0. 基线与覆盖

| 项 | 数值 |
|---|---|
| `src/` 源文件 | 122 个 `.cpp/.h/.c`，28092 行（`tools/audit_scan.py` 实测） |
| 扫描器 | `tools/audit_scan.py`（入库）：6 行重复块、函数体长度、热路径模式计数、跨文件字面量、TODO、死函数 |
| 本轮扫描结论 | 死代码候选 1（`portable_swap_helper.c:wmain`，进程入口，保留）；跨文件 6 行块 2 组（1 组契约必需、1 组已抽公共）；文件内重复块 4 个文件（本轮全部处置） |
| 编译基线 | `build-ap`（FR_AIRPLAY=ON，MSVC 2022，Ninja，C++20）；每批改动零警告 + 启动验证 |
| 覆盖范围 | 核心路径逐行精读（app / ui / dmr / player / update / platform 关键文件），薄封装按结构 + 模式体检 | 

## 1. 逐文件问题记录

> 按目录顺序推进。每行只记**本轮新发现**（第一轮已处置的不重复记）。

| # | 文件 | 发现 | 处置 |
|---|---|---|---|
| A1 | `app/str_util.cpp` | `format_hms_seconds` 与 `format_hms_padded` 逐行相同，仅 `%d`/`%02d` 一处差异（文件内 8 行块重复的真身） | ✅ 合并为 `split_hms` + `format_hms_into` 单一实现，两个一行封装 |
| A2 | `app/str_util.cpp` | `unwrap_cdata` 内嵌 `trim` lambda 与 `trim_view` 同义（`find_first_not_of` 版） | ✅ 改用 `trim_view`/`trim_copy` |
| A3 | `app/color.cpp` | 自写 `starts_with`（C++20 已有 `string_view::starts_with`）；头尾空白裁剪再写一份 | ✅ 用内建 + `str_util::trim_view` |
| A4 | `platform/file_io.*`（新增） | 整文件读取 5 份同构：`theme_loader.cpp:read_file`、`config.cpp`（load + patch）、`main.cpp` FAKE_LIVE、`autostart.cpp` | ✅ 新增 `fr::platform::read_text_file` / `read_text_file_or_empty`；**注**：初版误放 `src/app/` 违反规则 2（platform→app 禁止），已重建到 `src/platform/` |
| A5 | `app/theme_loader.cpp` | `parse_color_checked` 与 `ui/theme.cpp:parse_color` 同一转换（Rgba→NVGcolor），仅失败策略不同 | ✅ 抽 `ui/theme.h:to_nvg_color`，两处调用 |
| A6 | `app/config.cpp` | `fs` 取值 lambda 在 monitors / proxies 两循环逐行相同；整数 `from_chars` 在 `get_int` / `fi` / `last_used` 三处重复 | ✅ 抽文件内 `find_kv()` / `to_int()` / `to_ll()` |
| A7 | `app/config.cpp` | `MiniJson::parse()` 恒返回 true → `Config::load` 的 `if (!j.parse())` 是死分支，失败日志永不触发 | ✅ `parse()` 返回真实结果（跳 BOM、根须为 `{` 且完整消费） |
| A8 | `app/render_loop.cpp` | 媒体信息徽章每帧重建 r2/r3 文本：≈10 次 `std::string` 分配 + `to_string`，数据源只有 2Hz | ✅ 新增 `rebuild_info_rows()`，2Hz 轮询后重建 + 语言切换/刚打开时兜底重建；绘制段只留 r1 栈缓冲 |
| A9 | `app/render_loop.cpp` | 徽章宽度走 `text_width`（未缓存），每帧最多 3 次 `nvgTextBounds` | ✅ 改 `text_width_cached` |
| A10 | `ui/views/player_view.cpp` + `empty_state.cpp` | 标题宽度 + 两枚徽章宽度每帧 `text_width`；顶栏右侧四连按钮两文件逐行重复 | ✅ `text_width_cached`；按钮簇抽 `chrome::draw_top_bar_actions` |
| A11 | `ui/views/update_dialog.cpp` / `chrome.cpp` | 全屏压暗遮罩 6 行两份（alpha 0.55 + 黑 160） | ✅ 抽 `widgets::draw_scrim` |
| A12 | `app/i18n.h`、`i18n.cpp`、`update_dialog.cpp` | `UpdDlgTitleUpToDate` 实际含 `{}` 占位（中英都是），命名缺 `Fmt` 后缀，与同族 `*Fmt` 不一致 | ✅ 改名 `UpdDlgTitleUpToDateFmt`（含键位表与调用点；`tests/i18n_check.py` 不依赖键名，145 键校验绿） |
| A13 | `platform/paths.cpp` | `_dupenv_s` 三段样板（APPDATA / WINDIR / LOCALAPPDATA）；`find_cjk_font` 候选里 `simhei.ttf` 写了两遍（死冗余）；`gst_plugin_dir` / `gst_gio_module_dir` 同构 6 行；`}void init()` 与 `asset_file` 声明粘连 | ✅ 抽 `win_env()`；候选去重（5 条）；抽 `sibling_lib_dir()`；格式修正 |
| A14 | `update/release_info.cpp` | `std::transform + std::tolower` 三份（sha 归一 / digest 归一 / SHA256SUMS 归一）+ 逐字符前缀比较 | ✅ 新增 `fr::to_lower_ascii`（str_util），4 处统一；前缀比较改 `to_lower_ascii(substr(...)) == kPrefix` |
| A15 | `update/http_client.cpp` | URL 拒绝块 5 行 ×2（`http_get` / `http_get_many`）；取消与 multi 失败两条收尾循环同构 12 行 ×2；`curl_slist_append` 样板 ×2 | ✅ 抽 `rejected_url_error()` + `kUrlRejectedText`；抽 `finish_active(bool)` / `fail_pending()`；抽 `append_header()` |
| A16 | `platform/tray_sni_linux.cpp` | d85 警示注释整段重复两份（相邻 2 行） | ✅ 删重复一份 |
| A17 | `player/thumb_preview.cpp` / `.h` | `outdir_` 字段只写不读；`init(const std::string&)` 参数无人使用（GStreamer 版帧全在内存） | ✅ 删字段与参数，`init()` 无参（`main.cpp` 调用点同步） |
| A18 | `dmr/dmr_device.cpp` | `svc == std::string("AVT")` 等 7 处 × 每个 SOAP 动作/订阅一次临时 string 分配；`service_short()` 内 `std::string s = service_id` 再分配一次 | ✅ 全部改 `std::strcmp`；`service_short` 改 `string_view`（零分配） |
| A19 | `platform/tray_win32.cpp` | `szTip` 写入两份（`create` 版缺 `[127]='\0'`）；`icon_from_png` 把 stbi 缓冲当 `DWORD*` 读写（严格别名 UB） | ✅ 抽 `set_tip()`（统一终止符）；改字节就地 RGBA→premultiplied BGRA |
| A20 | `app/render_loop.cpp` + `ui/*` | 每帧 `geom_of()` 调 6 次、时间串 `std::string` 4 次/帧；`draw_osd` 四段重采样逻辑重复；三个 `*_menu_item_at` 同构；倍速标签每帧分配 | ✅ 帧内只算一次 `geom_now` 并向下传；`format_hms_to` 栈缓冲；OSD kind4–7 合并；`menu_item_hit` 统一半开边界；`speed_label_cached` + `speed_button_label` |
| A21 | `player/gst/gst_player.cpp` | `push_video` / `push_audio` 各写一份 buffer 分配 + PTS 折「首帧=0」6 行（文件内唯一剩余重复块） | ✅ 抽 `Impl::make_push_buffer()`；视频侧只补 DURATION/HEADER 与入队 |

## 2. 跨文件综合（同逻辑 → 通用实现）

| 同逻辑点 | 原分布 | 归口 | 状态 |
|---|---|---|---|
| 整文件文本读取 | theme_loader / config×2 / main / autostart | `platform/file_io.h` | ✅ |
| `Rgba → NVGcolor` | theme.cpp / theme_loader.cpp | `ui/theme.h:to_nvg_color` | ✅ |
| H:MM:SS 格式化 | str_util 两份 + UI 每帧 `std::string` | `str_util` 单一 impl + `format_hms_to` | ✅ |
| 固定缓冲拷贝 | update_service / main / config | `str_util::copy_truncated` | ✅ |
| XML 反转义 | str_util + release_info 私有副本 | `str_util::xml_unescape`（string_view） | ✅ |
| SHA-256 hex 判定 | release_info / downloader | `update/verify.h:is_sha256_hex` | ✅ |
| ASCII 小写归一 | release_info ×3 | `str_util::to_lower_ascii` | ✅ |
| 压暗遮罩 | chrome / update_dialog | `widgets::draw_scrim` | ✅ |
| 顶栏按钮簇 | empty_state / player_view | `chrome::draw_top_bar_actions` | ✅ |
| 全屏压暗 + OSD 段 | chrome 内部 4 段 | 单段循环（kind 4–7） | ✅ |
| 菜单项命中 | chrome 三个 `*_menu_item_at` | `menu_item_hit` | ✅ |
| 播放事件发布 | player_controller 5 函数 | `publish_player(Kind)` | ✅ |
| Invalid action SOAP 错误 | soap_util 4 处 | `invalid_action(action)` | ✅ |
| appsink 构造 | gst_player 3 处 | `make_video_sink()` | ✅ |
| ghost pad 挂接 | gst_player 4 处 | `add_sink_ghost_pad()` | ✅ |
| live appsrc 构造 | gst_player 双路 | `make_live_appsrc()` | ✅ |
| appsrc 入流 buffer | gst_player `push_video` / `push_audio` | `Impl::make_push_buffer()` | ✅ |
| 接口枚举（net_if） | `net_if.c` 与 `net_watch.cpp` 各一份 | **保留**（pupnp 线程并发读全局会撕裂，见 §5） | ⏸ |
| `push_video` 契约 | `media_sink.h` / `player_backend.h` | **保留**（cast→app 与 app→player 两层契约，见 §5） | ⏸ |
| 更新/帮助 pill 绘制体 | chrome 两函数各 10 行 | **保留**（图标绘制方式不同：矢量 vs 字形；差异参数化后反而更难读） | ⏸ |
| `append_unique_endpoints` 双重重载 | detector.cpp | **保留**（RankedEndpoint 版须保留 metrics，Endpoint 版构造空 metrics，语义不同） | ⏸ |
| SOAP 错误链 `if (r < 0) return r;` | tray_sni_linux 多处 | **保留**（sd_bus 惯例的逐调用检查，抽宏会隐藏失败点） | ⏸ |

## 3. 死代码

| 项 | 位置 | 处置 |
|---|---|---|
| `ThumbPreview::outdir_`（只写不读）+ `init` 死参数 | `player/thumb_preview.*` | ✅ 删除 |
| `simhei.ttf` 重复候选 | `platform/paths.cpp` | ✅ 去重 |
| d85 注释重复副本 | `platform/tray_sni_linux.cpp` | ✅ 删除 |
| `Config::load` 的 `if (!j.parse())` 死分支 | `app/config.cpp` | ✅ 修复 `parse()` 使其恢复语义（非删分支） |
| `url_probe` 未使用 `GError* err` | `player/url_probe.cpp` | ✅ 删除（`g_printerr` 一并改 `FR_LOG_ERROR`） |
| `portable_swap_helper.c:wmain` | `platform/` | ⏸ 进程入口，保留 |

## 4. 执行性能

| 热路径 | 原成本 | 现成本 |
|---|---|---|
| `render_loop::frame` 几何 | `geom_of()` ≈6 次/帧（每次含文本测量） | 1 次/帧，`Geom` 向下传 |
| 时间串（播放进度/时长） | 4 次 `std::string`/帧 | 栈缓冲 `format_hms_to`，0 堆分配 |
| 媒体信息徽章 | ≈10 次分配/帧（60fps ≈ 600/s） | r2/r3 每 0.5s 重建一次；r1 栈缓冲 |
| 徽章/标题/菜单宽度 | 每帧多次 `nvgTextBounds` | `text_width_cached`（8 槽，命中即复用） |
| 倍速标签 | 每帧 `std::string` + 拼接 | `speed_label_cached(i)`（列表静态） |
| `service_short` + 服务分派 | 每次 SOAP 动作 2 次临时 string | 0 分配（`string_view` + `strcmp`） |
| `url_probe` 等待 | 50ms 轮询空转 | `condition_variable` 唤醒 |
| 缩略图请求 | 200ms 周期空转（原有 CV，保留） | 不变 |

## 5. 有意保留（复核结论）

1. **`media_sink.h` / `player_backend.h` 同签名 `push_video`**：前者是 cast→app 的窄接口，后者是 app→player 的后端接口；合并会把 cast 层依赖拖进 player 抽象，违反规则 2。
2. **`net_if.c` 与 `net_watch.cpp` 两份接口枚举**：`fr_net_if_scan` 会覆写共享全局，pupnp 线程并发读会撕裂（`main.cpp` 有明确注释）；两份实现一份给 UI 轮询、一份给 pupnp 回调，生命周期不同。
3. **`client_registry.cpp` 空占位 TU**：为将来 AirPlay 客户端注册保留的编译单元（8 行），删了要改 CMake 源列表，无收益。
4. **`portable_swap_helper.c:wmain`**：独立换装助手进程入口，零引用是正常的。
5. **`chrome` 的更新/帮助 pill 绘制体**：差异在图标绘制（矢量 `icon_update` vs 字形 `?`），参数化需传函数指针 + 分支，可读性下降。
6. **`detector::append_unique_endpoints` 双重重载**：语义不同（是否保留 metrics），合并需 `if constexpr` 双路径，收益为负。
7. **`main()` 1270 行 / `render_loop::frame` 约 1900 行**：结构性问题，拆分牵动初始化顺序与帧内共享状态（`geom_now`、`fade`、`snap`），本轮不动；已在 §7 列为后续项。

## 6. 验证

| 批次 | 内容 | 结果 |
|---|---|---|
| 1 | str_util / file_io / theme / config / verify | 零警告，启动 Responding |
| 2 | update 层（release_info / downloader / update_service） | 零警告，启动 Responding |
| 3 | gst_player / url_probe / soap_util / player_controller | 零警告，启动 Responding |
| 4 | UI 热路径（regions / chrome / player_view / widgets / render_loop） | 零警告，启动 Responding |
| 5 | 徽章 2Hz 缓存 | 零警告，启动 Responding |
| 6 | paths / release_info tolower / chrome 按钮簇 / tray_sni 注释 | 零警告，启动 Responding |
| 7 | http_client 三处整合 | 零警告，启动 Responding |
| 8 | thumb_preview 死代码 / dmr_device strcmp / tray_win32 | 零警告，启动 Responding |
| 9 | i18n 改名 | `tests/i18n_check.py` 145 键绿 + 零警告，启动 Responding |

## 7. 后续项（本轮不做，留档）

1. `main()` 与 `render_loop::frame` 的函数级拆分（先补 `main` 的阶段划分注释再动刀）。
2. `config.cpp:is_secure_url` 236 行：URL 安全检查分支密集，可抽「scheme / userinfo / host / port」四段判定，但需补单测后再动。
3. `chrome::draw_osd` 172 行：kind 分支已合并 4 段，剩余分支可按「音量类 / 进度类 / 提示类」再分三函数。
4. `update_dialog::build_layout` 100 行：布局常量可进一步 token 化到 `theme.h`（当前仍有字面量像素）。
5. Linux 侧托盘（`tray_xembed_linux.cpp` 181 行 / `tray_linux.cpp` 58 行）与 `tray_sni_linux.cpp` 的菜单项构建尚未做跨文件比对（需 Linux 真机验证）。
