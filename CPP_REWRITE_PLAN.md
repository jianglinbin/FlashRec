# FlashRec v2 — C++ 重写方案

> DLNA 投屏接收端（DMR）。C++ + 自绘 UI，从零实现。
> 选型原则：协议栈用最活跃开源内核，UI 全自绘，跨平台轻量。

## 1. 选型（已确认）

| 层 | 选型 | 许可 | 理由 |
|---|---|---|---|
| DLNA/UPnP | **libupnp** | pupnp, BSD-3 | 最活跃 C UPnP SDK，SSDP/HTTP/SOAP 全包 |
| 播放 | **libmpv** | LGPL(动态链接) | 全格式硬解，render API 画面进纹理与 UI 合成 |
| UI | **nanovg** | zlib | wiliwili 同款，矢量绘制全覆盖，零依赖 |
| 窗口 | **GLFW** | zlib | Win32/X11/Wayland 统一，最轻 |
| 托盘 | 平台薄封装 | — | Win32 Shell_NotifyIcon / libappindicator，各 ~200 行 |
| 日志 | **spdlog** | MIT | 异步+轮转，header-only |
| 构建 | CMake + FetchContent | — | 三平台一套脚本 |

参考项目：wiliwili(5.4k★，架构标杆，**GPL 只参考架构不抄代码**)、gmrender-resurrect(DMR 设备层思路)。
Win/Linux 均一等公民，差异仅托盘与打包（exe+dll / AppImage）；macOS 天然可覆盖，优先级最低。

## 2. 架构

```
┌────────────────────────────────────────────────┐
│   UI(nanovg)                DMR服务(DmrDevice)  │
│   PlayerView/ControlBar/TitleBar ◄─事件总线─► AVTransport/RC/CM │
└──────┬────────────────────────┬────────────────┘
  mpv_bridge(libmpv render)      libupnp(SSDP+SOAP+GENA)
  Platform: GLFW 窗口/全屏 + 托盘 + 防息屏
```

- **线程**：主线程 = GLFW 循环 + nanovg + mpv render；mpv 内部线程解码；libupnp 回调线程**只投事件进主线程队列**，禁止跨线程改状态/UI。
- **事件总线**：不可变消息（DmrEvent / PlayerEvent）单向队列。

## 3. 结构

```
CMakeLists.txt  third_party/
src/
  main.cpp            # 单实例、初始化、主循环
  app/event_bus.*     # 事件总线
  dmr/                # dmr_device / avtransport / rendering_control / connection_manager / gena / soap_util
  player/             # mpv_bridge / player_controller（状态机唯一真值）
  ui/                 # theme.h / player_view / control_bar / progress_bar / title_bar / empty_state / dlna_badge
  platform/           # window_glfw / tray_{win32,linux,mac} / keep_awake
```

## 4. UI 规格（对照 ui参考样式.html）

- **常量**：窗口 960×540，圆角 12，标题栏 32 / 控制条 44；背景 `#0a0f1a→#0f172a`；强调 `#38BDF8→#818CF8`；控制条 rgba(10,15,26,.72)+模糊。
- **交互**：单击切控制条/双击全屏（300ms 判定）；滚轮音量(±5)；全屏 2s 无操作自动隐藏；标题区拖动窗口。
- **绘制**：进度条双渐变+圆块；暗角叠加层不拦手势；空状态呼吸动画；连接徽章（绿=设备名/灰=未连）；控制条模糊=mpv 渲到 FBO 后下采样（降级：半透明纯色）。
- **isLive**：隐藏进度条，显示 LIVE 徽标（详见 DMR 规格 §2.10）。

## 5. 里程碑

| # | 交付 | 验证 |
|---|---|---|
| M1 | CMake+GLFW+nanovg 骨架，渐变背景+圆角视口 | 三平台编译运行 |
| M2 | mpv render 合成，本地/URL 播放 | 测试视频 |
| M3 | libupnp DMR 全套（按 DMR_SOAP_SPEC.md） | 测试矩阵全绿 |
| M4 | UI 完整按 §4 | 对照参考 HTML |
| M5 | 托盘/无边框拖动/全屏/防息屏/单实例 | 手动清单 |
| M6 | 打包：Windows「exe+dll」便携目录；Linux `.deb`（CPack + dpkg-shlibdeps 自动依赖）+ `.AppImage`（linuxdeploy 全捆绑） | 产物检查 |

> **M6 验收值修订（2026-09-17，d98）**：原定「目标 <10MB」只对**自有代码**成立，
> 对 Linux 两个产物要分开看：
> - `.deb`：只装自有产物（exe ≈3MB + assets 84KB，strip 后更小），运行时依赖交给
>   apt —— 实测 ≈1–2MB，符合原目标。
> - `.AppImage`：选定**全捆绑**，即把 libmpv 及其 ffmpeg 依赖链一并打进包里
>   （实测依赖闭包 213 个 so / 62MB），代价是成品 25–35MB。
>   **<10MB 对 AppImage 不再作为验收条件** —— 自包含与 10MB 二者不可兼得，
>   这里选自包含。若将来要回到 10MB 档，改法是 AppImage 也走"依赖系统 libmpv2"
>   （`tools/package_linux.sh` 里排除 libmpv 及其闭包即可），但那就不再是自包含包。
> - 自有代码体积的守门线仍然生效：exe + assets 必须 <10MB。

## 6. 风险

libupnp 偏 C → 只做 Device 侧 + 参考 gmrender-resurrect 用法；字体用 stb_truetype 构建期预处理；模糊有降级方案；**禁止拷贝 wiliwili GPL 代码**。
