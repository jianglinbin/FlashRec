# FIT_MODE_PLAN.md —— 画面填充模式（panscan 模式）完整规划

> 状态：**待评审**（2026-10-18 起草，d424 记账）。
> 背景：目前「去黑边」的铺满行为是三套机制拼出来的——皮肤 stageCover（d184）管 DLNA、
> 回环镜像自适应（d281）管 AirPlay 镜像、切皮肤保护（d295）兜冲突。用户无法选择，
> 换皮肤还会改变画面填充。本规划把填充方式收编为**一个与协议无关、与皮肤无关、
> 用户可选、默认自动**的持久偏好。
> 命名说明：mpv 侧本体是 `panscan`（0=contain 留边 / 1=cover 裁边铺满），UI 面向
> 用户叫「画面填充」（与既有「画面缩放」= video-zoom 七档区分；最终文案待拍板）。

---

## 一、模式定义（4 档，settings 持久化）

```cpp
enum class FitMode { Auto = 0, Cover = 1, Contain = 2, Stretch = 3 };
```

settings.json 键：`player.fit_mode`（整数 0..3，缺省/坏值回 0）。
放进既有 `player` 组（该组已有 volume/muted/speed 等显示类偏好），`Config::patch`
文本修补直接支持，无需新组。**与 video-zoom 的会话级语义不同：fit_mode 是持久
偏好，跨会话、跨重启、跨协议保留，不随新会话重置。**

| 模式 | mpv 属性 | 效果 | 典型场景 |
|---|---|---|---|
| 自动（默认） | 见 §二 | 镜像流=自适应；其余=完整画面 | 大多数用户，什么都不用管 |
| 铺满 | `panscan=1`，`keepaspect=yes` | 放大裁边铺满舞台（cover），消灭全部黑边；比例不匹配时裁两侧或上下 | 镜像、源内烧录黑边的片源；接受裁切 |
| 完整画面 | `panscan=0`，`keepaspect=yes` | mpv 默认适配（contain），留边；底色随皮肤 stageBg（d196 机制不变） | 电影点播，一像素都不许裁 |
| 拉伸 | `panscan=0`，`keepaspect=no` | 无视比例拉满舞台（变形） | 想填满不在乎变形的用户 |

## 二、「自动」的内部判据（唯一保留的分流，实现层概念，不暴露给用户）

- **回环镜像流**（URI 以 `cast::kLoopbackUriPrefix` 即 `tcp://127.0.0.1` 开头，
  AirPlay 镜像/音频回流）：维持 d281 自适应——tick 每 0.5s 轮询
  `video_aspect()` vs `stage_aspect_`（主循环推送：窗口逻辑尺寸 − 顶栏），
  「谁宽听谁」：视频比 ≥ 舞台比×0.995 → cover，否则 contain；只在判决变化时下发。
  手机旋转 / 窗口缩放 / 全屏切换即时跟随（`set_stage_aspect` 触发立即重判）。
- **其余一切会话**（DLNA 直链、AirPlay HLS 直载、后续任何来源）：contain
  （panscan=0，一次性下发，不轮询）。
- 理由：镜像流的形状 = 手机屏幕形状，源内还有播放器烧录的黑边，cover 最先裁掉的
  就是它们（d281 实测）；点播电影 2.39:1 被 cover 会裁约三成画面，contain 最安全。

> ⚠️ 默认行为变化（需拍板确认）：当前默认皮肤 stageCover=true ⇒ DLNA 实际默认
> cover（d184）。改后 DLNA 默认变 contain。这正是「与皮肤无关」的题中之义，但属于
> 用户可见的默认值变化，发布说明要写。

## 三、管道改动（自上而下，全部既有先例照抄）

1. **`src/app/view_state.h`**：`UiIntent::Kind` 新增 `FitMode`（value = 模式号 0..3，
   整数）。照 `DecodeMode`（d353）先例。
2. **`src/ui/views/chrome.h`**：`CtxAction` 新增
   `FitModeMenu, FitModeAuto, FitModeCover, FitModeContain, FitModeStretch`
   （照 `VideoZoomMenu, VZoom*` 先例）。
   容量核查：主菜单现约 18 条 + 1 父条目 = 19 ≤ 24（d346 扩容后的 `ys[24]`），
   子菜单 4 条远小于上限。无需扩容。
3. **`src/app/render_loop.h/cpp`**：
   - 新增镜像 `int fit_mode_ = 0;` + `void set_fit_mode(int m)`（主线程回推，
     同 `set_video_zoom_pct` 模式）。
   - 主菜单在「画面缩放」旁加父条目「画面填充」（`CtxFitMode`，sub=true 画 ▸），
     手工构造照 d419。
   - `ctx_sub_kind_` 分派加 `4 = FitModeMenu`（2 已被撤的语言占用，编号不复用——
     d421 先例）；hover 展开分派、子条目表（4 档勾选 = fit_mode_ 镜像）、
     点击激活 `post_intent({UiIntent::FitMode, value=档位})` 三处同加。
4. **`src/main.cpp`**：
   - `UiIntent::FitMode` 分支：clamp 0..3 → `cfg.player_fit_mode` 更新 →
     `Config::patch(paths::config_file(), {{"player", "fit_mode", std::to_string(m)}})`
     落盘 → `player.set_fit_mode(m)` → `show_osd(7, m)`（新 kind7 模式名反馈）→
     `render.set_fit_mode(m)` 回推勾选。
   - 启动加载配置后：`player.set_fit_mode(cfg.player_fit_mode)` 一次。
   - **不加入**会话边沿重置块（main.cpp ~1969）——持久偏好不随会话清。
5. **`src/player/player_controller.h/cpp`**：
   - `void set_fit_mode(int m)`：存 `fit_mode_`；会话活跃立即应用（见 6）；
     Auto 时复位 `fit_applied_=-1 / fit_probe_next_=0` 触发重判。
   - tick 自适应块条件：`fit_auto_` 改为 `fit_mode_==Auto && fit_auto_`
     （`fit_auto_` 保留 = 回环镜像会话判据，d281 逻辑原样收编进 Auto 档）。
   - `handle_set_uri`：会话建立按模式应用初值（替代现在无脑应用 `panscan_` 成员）：
     Cover→1 / Contain→0 / Stretch→0+keepaspect=no / Auto→0 等首判（镜像流 0.5s
     内自适应；非镜像流恒 0）。
6. **`src/player/mpv_bridge.h/cpp`**：
   - 保留 `set_panscan`；新增 `set_keep_aspect(bool)`（mpv `keepaspect` yes/no）。
   - **铁律**：mpv 属性跨 loadfile 持久 ⇒ `load_uri` 开头的属性应用段必须每次
     **重申** keepaspect + panscan（stretch 残留到下个会话 = d350/d422 zoom 残留
     同款教训）。bridge 存 `fit_mode_` 成员，`load_uri` 按成员应用，不改签名。
7. **皮肤解耦（`src/main.cpp:414` 与 `:1267`）**：
   - 删除两处 `set_panscan(theme.layout.stageCover ? 1.0 : 0.0)`（d184 路径退役）。
   - 整体删除 `restore_fit_after_skin_change()`（d295）：皮肤不再碰 panscan，
     无覆盖可防；切皮肤导致的 stage_aspect 变化本就经 `set_stage_aspect` 触发
     Auto 重判（d295 场景自动被 §二判据覆盖）。
   - `theme.h` 的 `stageCover` 字段、`theme_loader.cpp` 解析、skins.json 数据、
     `theme_compare.h` 比较项**全部保留不删**（不破坏皮肤规格与加载器），仅停止
     消费；彻底清理等皮肤引擎下一轮（保守退役，缩小本次爆炸半径）。

## 四、i18n（v0.6.2 三道闸约束）

`i18n.h` StrId 新增（zh / en 两表同步，`i18n_check.py` 必须全绿）：

| StrId | zh | en |
|---|---|---|
| `CtxFitMode` | 画面填充 | Fit |
| `FitModeAuto` | 自动 | Auto |
| `FitModeCover` | 铺满 | Fill (crop) |
| `FitModeContain` | 完整画面 | Fit (letterbox) |
| `FitModeStretch` | 拉伸 | Stretch |
| `OsdFitMode` | 画面模式：{}（trf 用） | Fit mode: {} |

OSD kind7 复用 `OsdFitMode` + 4 个模式名文案，不再加 4 条 OSD 专用键。
（父条目文案「画面填充」为建议值，用户可拍板改成「缩放模式」等。）

## 五、验收清单

- [ ] 右键菜单「画面填充」4 档互斥勾选；切 en 后文案正确（i18n_check 三道闸全绿）
- [ ] DLNA 2.39:1 电影：Auto = 完整画面；切「铺满」立即裁边；重启后记忆保持
- [ ] AirPlay 横屏镜像：Auto = 铺满（d281 回归不丢）；竖屏镜像：Auto = 完整画面
- [ ] 「拉伸」：16:9 源在任意窗口变形铺满；**新会话不残留**（load_uri 重申 keepaspect）
- [ ] 窗口缩放 / 全屏：Auto 立即重判；固定档画面不动
- [ ] 切皮肤：Auto 重判正常（d295 场景回归）；固定档画面不跳变（皮肤不再下发 panscan）
- [ ] settings.json 手改 `player.fit_mode: 9` / 删键 → 回默认 0
- [ ] video-zoom 七档 / Ctrl+滚轮 / Ctrl+中键复位与新模式正交叠加不互踩
- [ ] 软件渲染兜底路径（MPV_RENDER_API_TYPE_SW，d150 线）下「拉伸」同样生效——真机验证项
- [ ] 全量编译零警告零错误（铁律）+ `ledger_check.py` 通过

## 六、不做 / 边界

- 不做像素级黑边检测 / AI 裁切——只按容器比例判决。
- 不做每会话临时模式（会话级缩放已有 video-zoom 承担；fit_mode 只做持久偏好）。
- 不动 `src/dmr/`、`src/cast/` 数据面——纯 player / ui / app 层，`dmr_compat_check.py`
  不受影响。
- 托盘菜单不加（右键菜单是唯一入口；后续有需要再扩）。

## 七、实施切分（建议 3 个台账条目，便于按条回退）

| 条目 | 内容 | 涉及 |
|---|---|---|
| d425 | 配置 + 播放层：FitMode 枚举、Config 键、set_fit_mode、keepaspect、load_uri 应用、Auto 判据收编 | config.h/cpp、player_controller.*、mpv_bridge.* |
| d426 | UI 管道：CtxAction / UiIntent / 二级子菜单 / OSD kind7 / i18n / 勾选回推 | view_state.h、chrome.h、render_loop.*、i18n.*、main.cpp 意图分支 |
| d427 | 皮肤解耦：删两处 stageCover 下发 + restore_fit_after_skin_change；d295/d281 回归 | main.cpp、player_controller（删函数） |

每条完成即编译零警告 + 手验 + ledger_check，稳定后按 d423 制度打
`rollback/<日期>-<台账号>` tag。

## 八、风险与对策

1. **keepaspect 跨会话残留**：mpv 属性持久 ⇒ load_uri 每次重申（§三.6 铁律），
   验收清单有专门一项。
2. **Auto 首判窗口**：镜像横屏起播后最长 0.5s 先 contain 后跳 cover（d281 现状
   已如此，不新增处理；若用户抱怨可把首判提到 video-params 就绪事件）。
3. **软解兜底路径**：keepaspect=no 是否在 SW 渲染路径同样生效未验证，列真机验证项。
4. **DLNA 默认值变化**：默认皮肤下 DLNA 从 cover 变 contain（§二 ⚠️），发布说明
   必须写明。
5. **菜单文案混淆**：「画面填充」vs「画面缩放」两个相邻子菜单——父条目文案放
   i18n 表，好改；勾选互斥各自独立，无状态交叉。
