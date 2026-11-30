# FlashRec v2 — DMR SOAP 规格（M3 实现与验收基准）

> 兼容性原则：**控制点想查的必须答对，想听的事件必须发对**。坑在百度 App 上发现，但规则按行为模式泛化，**适用于所有控制点**。
> 全局铁律：三大服务每个 action 必须回"正确成功响应"或"标准 UPnP 错误码"；唯一允许 710 的是 Next/Previous 无上/下项；**任何 action 禁止 500 裸错或无响应**。

---

## 1. 三大服务动作清单（全部必做）

> **SCPD 与实现必须一一对应（d129 补）**：`assets/scpd/*.xml` 是控制点的**能力清单**——
> 控制点先 GET SCPD 建自己的 action 表，**找不到就直接放弃该能力**（不会调、也不会做二次探测）。
> ⇒ **实现了却不宣告 = 等于没实现**；宣告了却没实现 = 更糟（控制点调用后拿到 fault，可能连带怀疑整个服务）。
> 本节每个 action 都必须同时出现在对应 SCPD 里，反之 SCPD 里不许出现本节之外的动作。
> **出参/入参名必须与 SCPD 声明逐字一致**：控制点是按 SCPD 的 argument 名去响应里取值的，
> 名字差一个前缀（如 `CurrentBrightness` vs `Brightness`）就等于没回（d134 三处实锤）。

### AVTransport:1

| # | Action | 要点 |
|---|---|---|
| 1 | SetAVTransportURI | CurrentURI+MetaData(DIDL)；反转义 CDATA/实体保留标题；URI 原样透传 mpv 不改编码；语义见 §3-R1 |
| 2 | Play / 3 Pause / 4 Stop | Speed 忽略；Stop 触发进度快照(§3-R5) |
| 5 | Seek | Unit 支持 REL_TIME+ABS_TIME(容错 TRACK_NR)；目标 H:MM:SS 容错解析；完成后反馈见 §3-R3 |
| 6 | GetPositionInfo | 控制点每 1s 轮询；Duration/RelTime/AbsTime/TrackMetaData 全真实值；未播时 Duration=`0:00:00` 非空串 |
| 7 | GetTransportInfo | State(PLAYING/PAUSED_PLAYBACK/TRANSITIONING/STOPPED)+Status(OK)；错值会让 App 按钮卡死 |
| 8 | GetMediaInfo | MediaDuration/CurrentURI(MetaData)/NextURI；**漏实现=部分 App 投屏直接失败** |
| 9 | GetDeviceCapabilities | PlayMedia=Network；漏了部分 App 不显示拖动条 |
| 10 | GetTransportSettings | PlayMode=NORMAL |
| 11 | Next / Previous | 会话 URI 队列指针切换；无上/下项回标准 710（唯一允许场景） |
| 12 | SetNextAVTransportURI | 存 nextUri/MetaData，EOF 自动消费（§3-R2），播完清空 |
| 13 | GetCurrentTransportActions | 回 `CurrentTransportActions`（CSV，**按当前态给真实支持集**）：IDLE→空串；TRANSITIONING→`Play,Pause,Stop`（can_seek 时追加 `Seek`——四者与 §2 一致**排队暂存**，file-loaded 后按序执行，d503 起 Seek 不再 701）；STOPPED→`Play`（保持期内按当前位置重推）；READY→`Play,Seek`；PLAYING→`Stop,Pause,Seek`；PAUSED_PLAYBACK→`Play,Stop,Seek`；**有下一集时追加 `Next`**。禁止把 `Previous`/`Record` 列进去（我们明确回 710/未实现）。**漏宣告=控制点判定设备无传输控制能力**（SCPD 必须同时宣告该 action + `CurrentTransportActions` 状态变量） |

### RenderingControl:1

| # | Action | 要点 |
|---|---|---|
| 1 | ListPresets | 返回 `FactoryDefault`；漏了部分 App 音量面板异常 |
| 2 | SelectPreset | FactoryDefault→音量回默认、解除静音，回 LastChange |
| 3 | SetVolume / GetVolume | Channel="Master" 不校验失败；0-100(ui2)；写 mpv 后**回发 LastChange** |
| 4 | SetMute / GetMute | boolean "1"/"0"，与音量同状态源 |
| 5 | GetVolumeDB / SetVolumeDB | 与百分比**同一状态源换算**(0%→-6000dB, 100%→0dB)；两套入口一套真值 |
| 6 | GetVolumeDBRange | Min/Max=-6000/0；漏了部分 App 刻度异常 |
| 7 | 显示类 9 组（Get/Set Brightness·Contrast·Sharpness·ColorTemperature·Red/Blue/GreenVideoGain·Horizontal/VerticalKeystone） | **全部返回固定默认值**(100/100/100/0/0)，Set 类存内存回 LastChange。能给默认值绝不回错误。**出参名一律 `Current<变量名>`**（如 `GetBrightness`→`CurrentBrightness`），入参 `Desired<变量名>`——必须与 SCPD 声明逐字一致。这 18 个 action 必须逐个宣告进 SCPD（d134：原先代码实现了、SCPD 一个没宣告，出参名也漏了 `Current` 前缀，且 `GetHorizontal/VerticalKeystone` 被兜底分支误排除而永远回 401） |

### ConnectionManager:1

| # | Action | 要点 |
|---|---|---|
| 1 | GetProtocolInfo | **兼容性关键**：Sink 串覆盖 mp4/mkv/flv/ts/webm/m3u8/mp3/flac/aac/jpg/png… 带 `DLNA.ORG_OP=01;DLNA.ORG_CI=0`；**可配置**(JSON)不硬编码；缺格式→网盘/直播类 App 直接灰投屏按钮 |
| 2 | GetCurrentConnectionIDs | 返回 `0` |
| 3 | GetCurrentConnectionInfo | Rcs=0, AVT=0 默认值 |

---

## 2. 状态机（唯一真值，枚举+switch，禁止散装 bool）

状态：`IDLE / READY / TRANSITIONING / PLAYING / PAUSED_PLAYBACK / STOPPED`

| 当前态 | 事件 | 新态 / 动作 |
|---|---|---|
| IDLE | SetURI | TRANSITIONING（loadfile，按 auto_play） |
| TRANSITIONING | file-loaded | PLAYING(auto_play)/READY |
| READY | Play | PLAYING |
| PLAYING | Pause | PAUSED_PLAYBACK |
| PAUSED_PLAYBACK | Play | PLAYING |
| 非 IDLE | Stop | STOPPED（先快照 §3-R5） |
| PLAYING | EOF | NextURI→连播 TRANSITIONING；否则→STOPPED（§3-R2） |
| TRANSITIONING | Seek/Play/Pause | **排队暂存**，file-loaded 后按序执行 |
| 任意 | mpv error | ERROR 日志→重连(直播)/清理→STOPPED |

**不变量（可单测）**：
1. GetTransportInfo/LastChange/UI 只读状态机，无第二份副本；
2. 违规转移回标准 **701**（Transition not available）；
3. LastChange 严格按转移顺序，禁止跳变（PLAYING→STOPPED 必须经过 TRANSITIONING）；
4. 转移只在主线程事件队列串行执行，libupnp 回调只投递；
5. TRANSITIONING 超 15s 强制 STOPPED+ERROR 日志（防卡死）；
6. Play/Pause 快速连点（<200ms）顺序消费，不丢失不合并。

---

## 3. 行为规则（泛化，全控制点适用）

**R1 SetURI 语义**
- 任何状态无条件接受新 URI（含刚 Stop 后），走完整换片；`loadfile replace`，**禁止销毁重建 mpv 句柄**（丢渲染上下文黑屏）。
- **默认自动开播**（`auto_play_on_set_uri=true`）：实测部分 App 推完 URI 不发 Play，不自动播=停在第一帧像死机。
- **重复 URI（==当前且在播）→ 进度校准，绝不重载**：从 metadata / `#t=xx` fragment / 后续显式 Seek 提取目标进度 → mpv seek（走 R3）；提取不到→幂等回成功+WARN。日志记 `DuplicateURI calibrate pos=xx / ignored`。

**R2 EOF 双路径连播**
- mpv `end-file(eof)`：有 NextURI → 自动 loadfile 下一集，TRANSITIONING→PLAYING（App 零指令无感连播，播完清空 NextURI）；无 NextURI → PLAYING→**TRANSITIONING**→**STOPPED** 两条 LastChange，保持会话存活等 App 重推（R1）。
- EOF 后禁止销毁播放器或卡中间态。

**R3 进度闭环（双向拖动一致的前提）**
- 手机只轮询 GetPositionInfo 不收位置事件 → RelTime 必须真实。
- Seek：用 mpv `seeking` 属性**确认完成后**才刷新位置缓存（发起时就刷会来回弹）；完成后 1s 内可查到新位置。
- **时间串格式（d135）**：协议出口（GetPositionInfo 的 Track/AbsTime/Duration、GetMediaInfo 的 MediaDuration、LastChange 里的时长）一律 **`HH:MM:SS`，小时位补零**。UPnP 的 `H+:MM:SS` 虽然允许单数字小时，但 DLNA 对 DMR 要求两位小时，且 iOS 侧惯用 `HH:mm:ss` **严格**解析——`0:03:49` 会解析失败、`00:03:49` 两种解析器都能吃。UI 侧仍用不补零形式（观感不变）。

**R4 音量双向同源**
- 手机 SetVolume→mpv→UI；本地滚轮→反向写回 DMR 状态。百分比与 dB 共用 PlayerController 一个真值。

**R5 退出投屏进度保持（全局契约，非某家专属）**
- 所有 App 退出/切换时都 Stop+GetPositionInfo **拉回最终进度**供手机续播。
- Stop 先把 RelTime/Duration/URI 固化为"会话快照"→STOPPED；**保持期 60s**（`progress_retention_sec`）内 GetPositionInfo/GetMediaInfo 返回快照；新 SetURI 或超时后清零回 Idle。
- Pause 同理：暂停位置即最终进度。
- TransportStatus 恒回 `OK`（非 OK 会被部分 App 判设备异常）；UI 停止后 2s 内保持最终画面再淡出。

**R6 直播流（HLS/FLV live）**
- 识别：mpv `seekable=no` 或 `duration<=0` → `isLive`（file-loaded 后立即判定）。
- GetPositionInfo：TrackDuration **恒 `00:00:00`**，RelTime=播放点；**禁止把滑窗时长(如 30s)当总时长上报**。
- Seek：非 DVR 回标准 710，mpv 不执行（强 seek 断流）；DVR(seekable=yes) 允许窗内 seek 走 R3。
- UI：隐藏进度条+时长，显 LIVE 徽标。
- 断流重连：`end-file(error)`→指数退避自动重连（次数可配），期间 TRANSITIONING+UI"重连中"；成功→PLAYING（App 无感）；耗尽→STOPPED+ERROR。

**R7 错误码必须原样透出（libupnp 陷阱，d131）**
- pupnp `soap_device.c` 的判定：回调里设了 `ErrCode != 0` 之后，**只有 `ErrStr` 非空才按 `ErrCode` 发 fault**；
  `ErrStr` 为空则**无条件改写为 501 Action Failed**（源码：`if (strlen(err_str) <= 0) { err_code = SOAP_ACTION_FAILED; }`）。
- ⇒ 任何失败返回必须**同时** `set_ErrCode` + `set_ErrStr`（用我们的 `error_msg`），否则 401/402/701/710 全部退化成 501，
  控制点无法区分"动作不支持 / 参数错 / 当前状态不允许 / 无此项"，会做出错误兜底（例如把"暂不可拖"当成"设备坏了"）。
- 各场景目标码：未知动作 401、缺必填参数 402、非法状态转移 701、Next/Previous 无上/下项 710、直播禁 seek 710、
  内存等内部错误 501。**响应体必须是标准 UPnP fault**（HTTP 500 + `<s:Fault>` + `<errorCode>`），这部分由 libupnp 生成。

---

## 4. GENA 事件

- SUBSCRIBE/UNSUBSCRIBE：SID 生成、TIMEOUT 续订、**订阅即推一次全量初始 NOTIFY**（缺了部分 App 永远"未连接"）；回调失败重试 3 次+日志。
- NOTIFY：`NT: upnp:event`、`NTS: upnp:propchange`、SID、SEQ 从 0 递增（回绕）。
- LastChange：`CurrentTrackMetaData` **双重转义**（错一字全事件解析失败）；位置类节流 1s，状态类立即发。
- **evented 变量清单必须与实现一致（d133）**：AVTransport 与 RenderingControl 的 SCPD 里**只有 `LastChange` 是
  `sendEvents="yes"`**，其余状态变量一律 `sendEvents="no"`（AV 的 `TransportState`/`TransportStatus`、RCS 的
  `Volume`/`Mute`/`VolumeDB`/`PresetNameList` 原先被标成 yes，而实现**只推 LastChange**）。
  声明与行为不一致时，订阅型控制点会按 SCPD 去等那些变量的独立 NOTIFY，**永远等不到**，从而判定设备状态不可用。

---

## 5. 协议细节 checklist（按排查优先级）

1. 响应头 `Server` 含 `UPnP/1.0`；`Content-Type: text/xml; charset="utf-8"`；
2. SOAPACTION 头不区分大小写，值剥引号；
3. SOAP 响应元素=**带 `u:` 前缀**的 `动作名Response`，且 `xmlns:u` 指向**服务类型命名空间**（d130 实锤）：
   ```xml
   <u:GetPositionInfoResponse xmlns:u="urn:schemas-upnp-org:service:AVTransport:1">
     <Track>1</Track> …      <!-- 出参元素保持不带前缀（规范 §3.1.1 示例即如此） -->
   </u:GetPositionInfoResponse>
   ```
   **只写 `xmlns:u` 属性而元素名不带前缀 = 元素落在空命名空间**。只比标签名的解析器（expat / Neptune 系、
   以及大多数嵌入式控制点）照常命中，但 **namespace-aware 解析器必然取不到**（Go `encoding/xml`、
   .NET `XmlNamespaceManager`、Java JAXB、Python `lxml`/ElementTree 查 `{服务类型}动作名Response`）。
   实测后果（2026-09-17）：HTTP 200、字段值全对、0ms 返回，控制点仍 1Hz 不停轮询而手机 UI **零反馈**
   （bilibili/Platinum UA，`ns_check.py` 双解析器对照：裸解析命中 / 命名空间感知未命中）。
   错误=标准 UPnP fault（HTTP 500 + `<s:Fault>` + `<errorCode>`，由 libupnp 生成；详见 §3-R7）；
   **响应体不带 `<?xml …?>` 声明是 libupnp 的既定行为，XML 1.0 允许省略（编码默认 UTF-8，与本服务一致），不是缺陷。**
4. SSDP 响应全部 ST 变体（ssdp:all/rootdevice/uuid/MediaRenderer:1/AVTransport:1）；ALIVE ≤ max-age/3 重发；
5. 设备 XML：friendlyName 实体转义（防中文转义坑）、`dlna:X_DLNADOC DMR-1.50`、**SCPDURL 可 GET**（404=投屏失败）；
   `URLBase` 的主机段由 libupnp 注册时统一改写（`config_description_doc`），多网卡下取**优选网卡**
   （物理网卡优先）—— 它是文档体内一次性固定的绝对地址，控制点拿它解析**相对**的
   `controlURL/eventSubURL/SCPDURL`，指错=「发现成功但 SOAP 打不通」；
6. 多网卡（v0.5.0 起，实现见 `MULTI_NIC_PLAN.md`）：
   - **监听全接口**：HTTP 服务/设备描述/SCPD/SOAP/订阅全绑 `0.0.0.0` ⇒ 每个网段都连得进来；
   - **发现全接口**：SSDP 在所有候选接口分别 `IP_ADD_MEMBERSHIP` ⇒ 每个网段都收得到 M-SEARCH；
   - **有对端就按对端选**：M-SEARCH 响应的 `LOCATION` 主机段与回复源地址，取"与请求来源地址
     同网段"的那块本机网卡 ⇒ 控制点永远拿到自己够得着的地址（不依赖 `IP_PKTINFO`：来源地址 +
     本机接口掩码即可判定）；
   - **无对端则回退优选网卡**：`ALIVE/BYEBYE` 发往组播地址、文档内 `URLBase` 随描述一次性发出，
     都没有对端可匹配 ⇒ 统一取列表首项（物理网卡优先，虚拟/隧道接口排后）；
   - **订阅校验放宽**：命中**任一**本机接口网段即放行（原实现只认单网卡网段，多网卡下会误拒同网段客户端）；
   - **单网卡不可回归**：只有一个接口时以上各点与单接口版逐字节等价（`-DFR_MULTI_IF=OFF` 可一键回到旧行为）；
7. 提示放行 UDP 1900 + TCP 监听端口（端口可配）。

---

## 6. 日志（spdlog，能反查一切）

- 异步、5MB×7 轮转；路径 Win `%APPDATA%\FlashRec\logs` / Linux `~/.local/share/FlashRec/logs`；WARN+ 立即 flush；UI 提供"打开日志目录"。
- 格式：`时间.ms [级别] [req#N] [层] 消息`——**req#N 关联号贯穿 请求→处理→状态变化→事件发出**。
- 层与必记：`[SSDP]` M-SEARCH(ST,IP)/ALIVE；`[HTTP]` 方法/路径/IP/**User-Agent（区分 App 靠它）**；`[SOAP]` 动作+参数+耗时+错误码，TRACE 记原始 body；`[GENA]` 订阅/NOTIFY(SEQ,XML)；`[DMR]` 每次状态转移+事件全文；`[MPV]` time-pos/duration/pause/volume/end-file reason/seek 完成。
- 反查链：

| 问题 | 日志路径 |
|---|---|
| 投屏无响应 | HTTP 是否到达→SOAP GetProtocolInfo 返回→SSDP location |
| 音量不生效 | SOAP SetVolume→MPV volume→GENA LastChange |
| 进度不反馈 | MPV time-pos 频率→DMR GetPositionInfo RelTime |
| 结束不换片 | MPV end-file→DMR 转移链→GENA 两条 NOTIFY SEQ |
| 重复推 URI | SOAP 两次 SetURI→DMR DuplicateURI 行→MPV seek 目标 |
| 退出丢进度 | SOAP Stop→DMR 快照→GetPositionInfo 保持期返回值 |
| 状态机卡死 | DMR 转移表核对(§2 六不变量)→GENA 事件顺序→MPV file-loaded 时延 |
| 直播进度条乱跳 | MPV seekable/duration→DMR TrackDuration 是否 0→UI isLive 是否生效 |

---

## 7. 测试矩阵（M3 验收=全绿）

| 控制点 | 投屏 | 音量 | 拖动 | 连播 | 断开进度 |
|---|---|---|---|---|---|
| B站 / 爱奇艺 / 腾讯视频 | ✓ | ✓ | ✓ | ✓ | **✓ 必测** |
| 百度网盘/浏览器（重点回归） | ✓ | ✓ | ✓ | ✓(重推换片/校准) | **✓ 必测** |
| 乐播类 | ✓ | ✓ | — | — | **✓ 必测** |
| WMP「播放到设备」 | ✓ | — | ✓ | — | **✓ 必测** |
| VLC(DMC) | ✓ | ✓ | ✓ | — | **✓ 必测** |
| 直播流(HLS/FLV) | ✓ | ✓ | 禁用不崩(§R6) | — | Duration=0 |

断开进度=全局契约：Stop 后 30s 内 GetPositionInfo 必须返回停止时刻进度，任何一家失败 M3 不通过。

---

## 8. 配置（settings.json）

`log.level`(info/trace)、`log.trace_http_body`(false)、`log.http_entry`(false，d22 全量 HTTP 入口日志)、`log.soap_inbox`(false，d144 请求原文收件箱)、`dlna.port`、`dlna.protocol_info`(可扩展)、`dlna.auto_play_on_set_uri`(true)、`dlna.progress_retention_sec`(60)、`live.reconnect_max`(3)、`clipboard.play`(true，d74)、`ui.skin`(fluent)、`ui.show_fps`/`ui.show_video_fps`(false，d44 诊断键，无菜单项——决策点 7)、`ui.show_info`(false，d146 三合一媒体信息徽章总开关，右键菜单唯一勾选、R1 持久化)、`ui.cast_auto_fullscreen`(false，d148 R2 投屏自动全屏)、`ui.window.prefer`(last/cursor/primary)与`ui.window.monitors[]`(d148 R4 按屏记忆：fp 指纹+x/y/w/h+maximized/fullscreen+last_used，≤4 条淘汰最旧)。

## 9. 实现顺序

1. 日志框架+HTTP 骨架（**先有日志再写逻辑**）→ 2. 设备/服务描述 XML+SCPD → 3. ConnectionManager(GetProtocolInfo) → 4. AVTransport 只读三件套（VLC/WMP 验证查询闭环）→ 5. SetURI/Play/Pause/Stop+GENA → 6. Seek+进度闭环 → 7. RenderingControl → 8. 直播/重复推 URI/退出进度专项时序 → 9. 测试矩阵逐 App 回归。
