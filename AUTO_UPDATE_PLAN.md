# FlashRec 自动更新实施方案（v0.6.4）

> 状态：**规划稿 v2，实施中**。M1（Config/semver/JSON/清单 + 单测）与 M2（libcurl/http_client）已落地；其余里程碑按 §15 推进。
> 台账：d448 开版分析稿、d449 HTTP 选型定案、d450 本文整体替换、d451 代理 API 基础测速、d452 取消直连优先改为全端点速度赛跑、d453 测速口径改为完整 API 响应体下载吞吐、d454 检查节奏定为启动 + 每 4 小时并强化独立线程不阻塞契约、d455 M1 落地、d456 M2 落地（libcurl 钉 curl-8_23_0 + http_client）。
> 既定约束：HTTP 走 **libcurl 双平台**（FetchContent 源码构建，Windows Schannel / Linux OpenSSL），**不采用 WinHTTP 等平台 HTTP 组件**；平台宏只出现在 `src/platform/` 的换装/重启辅助中。

---

## 一、背景与目标

FlashRec 目前完全依赖用户手动发现新版本。发布链已稳定：CI 两平台构建、四件安装包齐全、`SHA256SUMS.txt` 随 Release 发布、Release 正文由 `RELEASE_NOTES` 回填。

**v0.6.4 目标**

- 自动/手动检测 GitHub Releases 最新稳定版；直连与多个代理同轮赛跑，按实测速度选择端点。
- **检查节奏：应用启动后检查一次，此后每 4 小时检查一次**；全部网络、哈希、写盘动作都在更新模块自己的子线程执行，绝不阻塞 UI / 渲染 / DMR / 播放任何功能。
- 检测到新版本后在后台静默下载安装包，下载并校验完成后才提示用户。
- 提供版本比较、失败退避、断点续传、完整性校验和完整交互流程。
- 把所有网络与更新状态放进独立模块，不污染 UI/DMR/player 分层。

**非目标**

- 差量/增量更新（bsdiff、zsync）；v0.6.4 只发全量包。
- 无确认的静默安装；下载可以静默，安装必须用户确认。
- 自动提权（Windows UAC / Linux sudo）。
- 后台常驻更新服务；只在应用运行期间检查。
- 默认支持预发布版本；v0.6.4 只认稳定版。
- 开发树自动更新。
- Linux deb 自替换或自动调用系统包管理器。

**重要前提**：0.6.3 及更早版本没有更新器，首个真正跑通的自动更新链是 **0.6.4 → 0.6.5**；0.6.4 本身仍需用户手动安装一次。

---

## 二、既定技术约束

| 项 | 结论 |
|---|---|
| HTTP 组件 | libcurl 双平台，FetchContent 源码构建，钉 release tag；不引预编译滚动资产（d445 教训） |
| TLS 后端 | 构建层选择：Windows `CURL_USE_SCHANNEL=ON`；Linux `CURL_USE_OPENSSL=ON` |
| 我方 HTTP 代码 | `src/update/http_client.{h,cpp}` 薄封装，零平台宏 |
| 平台代码 | 只保留 `src/platform/update_install_{win,linux}.cpp`（识别安装形态、启动安装器、替换 AppImage、重启） |
| UI 分层 | `ui` 不 include `update`；更新状态经 `ViewInput`，动作经 `UiIntent` |
| 发布资产 | `FlashRec-<ver>-win64.zip`、`-win64-setup.exe`、`flashrec_<ver>_amd64.deb`、`FlashRec-<ver>-x86_64.AppImage` |
| 版本真值 | `CMakeLists.txt project(VERSION)` + 编译期 `FLASHREC_VERSION` |
| 公开仓 | `jianglinbin/FlashRec` |

---

## 三、总体架构

```text
src/
├─ update/                          # 新增顶层模块（无 UI / 无 mpv / 无 libupnp）
│  ├─ update_service.{h,cpp}        # 工作线程 + 状态机 + 对外请求
│  ├─ http_client.{h,cpp}           # libcurl 薄封装：GET、重定向、超时、进度、取消
│  ├─ version.{h,cpp}               # semver 解析与比较
│  ├─ release_info.{h,cpp}          # API / latest.json / Atom 解析
│  ├─ endpoint_policy.{h,cpp}       # 直连/代理候选、粘滞、熔断、退避
│  ├─ downloader.{h,cpp}            # 断点续传、重试、进度、取消
│  ├─ verify.{h,cpp}                # SHA-256、清单签名校验编排
│  └─ json_lite.{h,cpp}             # 更新报文专用最小 JSON 解析
├─ platform/
│  ├─ update_install.h
│  ├─ update_install_win.cpp        # 注册表识别安装版/便携版、启动 Inno
│  └─ update_install_linux.cpp      # AppImage 自替换、deb 交接、开发树判断
├─ ui/views/update_dialog.{h,cpp}   # 更新弹窗绘制
└─ main.cpp                         # 启动服务、主循环轮询、托盘入口、退出清理
```

依赖方向新增：`update → app / platform`；`main → update`；禁止 `ui → update`、`update → ui/player/dmr`。

### 3.1 线程模型（硬约束：更新模块不得阻塞任何其他功能）

- `UpdateService` 持有**唯一独立工作线程**；网络（API/清单/下载）、SHA-256、磁盘检查与写盘、清单解析**全部**在该线程内完成。
- **主线程、渲染线程、DMR 回调线程、mpv/播放线程绝不执行任何更新相关的阻塞动作**：不发起 HTTP、不读网络响应、不算哈希、不等待下载、不 join 工作线程（退出流程除外）。
- 主线程只做四件非阻塞小事：启动/停止服务、消费已就绪的状态快照、把变化写入 `ViewInput`、用户确认后发起安装。状态消费是"看一眼共享快照"，耗时 O(1)。
- `UpdateService` 的状态快照用互斥锁保护的定长 POD（或原子字段）暴露，锁只覆盖一次结构体复制，不覆盖任何 I/O；主线程取快照不得因网络活动等待。
- 工作线程内部同样不得持有会阻塞主线程的锁：网络/哈希期间不持锁；只有状态转换的瞬间持锁写入快照。
- 渲染线程只读 `ViewInput` 中的更新快照并绘制，永不触碰 `UpdateService`。
- 更新状态可合并，不新增 EventBus 队列；主线程每轮轮询服务快照，变化时发布 `ViewInput`。
- 退出顺序：`updater.stop()` → 取消 HTTP/下载 → join → 之后才 `shutdown_logger()`；`.part` 保留供下次续传。
- 自动调度：启动后延迟 `startup_delay_sec`（默认 30 秒，避开启动高峰）执行首次检查；此后**每 `check_interval_hours`（默认 4 小时）**由工作线程的等待条件变量计时触发，不用主线程定时器、不用忙轮询。系统休眠/时间回拨后按"已到期即检查"处理。
- 手动检查只是向工作线程投递一次请求：若正在检查/下载则合并，不并发、不阻塞调用方。

### 3.2 必须同步修改的规则

- `AGENTS.md` 目录表新增 `src/update/`：只放版本检测、下载、校验、更新状态机；禁止 UI、mpv、libupnp。
- 依赖规则补充 `update → app / platform`，禁止反向依赖。
- `src/platform/` 职责补充更新安装辅助。
- 发布规则补充：Release 需同时携带 `latest.json`（及启用签名时的 `latest.json.sig`）。

---

## 四、版本检测链

### 4.1 端点与顺序

| 阶段 | 来源 | 地址 | 用途 |
|---|---|---|---|
| 1 | API 赛跑 | 直连与全部启用代理并发请求 `https://api.github.com/repos/jianglinbin/FlashRec/releases/latest` | 版本发现 + 端点测速；完整收完响应体后按吞吐（B/s）排序 |
| 2 | 清单赛跑 | 直连与全部启用代理并发请求 `https://github.com/jianglinbin/FlashRec/releases/latest/download/latest.json` | 有更新或无 API 成功时触发；权威版本、资产哈希、备注，按完整清单响应体吞吐（B/s）排序 |
| 3 | Atom 兜底 | `https://github.com/jianglinbin/FlashRec/releases.atom` | 只取版本号，不自动下载 |

规则：

- **无直连特权**：`direct_enabled=true` 只表示直连参与赛跑，不代表优先；直连与代理在同一轮次测速，谁快用谁。直连较慢时直接选代理，不因“直连成功”跳过测速。
- 测速**并发执行**（默认最多 4 个），每个端点先打 `releases/latest`；该请求同时承担“基础测速”和“版本发现”，不额外浪费一次请求。
- **速度口径 = 完整响应体下载吞吐**：必须读到响应体 EOF，按 `响应体字节数 / 完整下载耗时`（B/s）排序；只收到请求头、首包快但响应体慢、超时截断的端点均不计入排序。TTFB 只记录作诊断。
- 多数代理只代理 `github.com` 文件下载，不一定支持 `api.github.com`。API 探测失败不直接判死：标记为 `manifest-only`，加入清单赛跑；清单仍是代理环境的主路径。
- 排序按实测吞吐；配置数组顺序只在吞吐相同或测速失败时作为兜底顺序。
- 检测总预算 45 秒；单端点测速默认超时 4 秒、并发 4，不会把主线程拖住。
- API 只作快速发现；**0.6.4+ Release 的下载资产必须以 `latest.json` 为准**。API 版本高于清单且清单缺失时，默认只提示。
- **兼容旧 Release**：若所有端点都取不到 `latest.json`（例如 0.6.3 发布链尚未生成清单），允许用 `releases/latest` 的资产名/大小 + 同一 Release 的哈希合成清单：SHA-256 优先取 API 资产 `digest: sha256:<hex>`，缺失时再赛跑同版本 `SHA256SUMS.txt` 补齐；两者都没有（或相互冲突）的资产不可下载。合成清单与正常清单走同一套下载/校验流程，日志标记 `api_fallback`。

### 4.2 `latest.json` 清单

随每次 Release 上传：

```json
{
  "schema": 1,
  "version": "0.6.5",
  "published_at": "2026-11-01T12:00:00Z",
  "release_url": "https://github.com/jianglinbin/FlashRec/releases/tag/v0.6.5",
  "notes": "可选，纯文本，最长 600 字符",
  "assets": {
    "windows_setup": {
      "name": "FlashRec-0.6.5-win64-setup.exe",
      "size": 12345678,
      "sha256": "…"
    },
    "windows_zip": {
      "name": "FlashRec-0.6.5-win64.zip",
      "size": 12345678,
      "sha256": "…"
    },
    "linux_appimage": {
      "name": "FlashRec-0.6.5-x86_64.AppImage",
      "size": 12345678,
      "sha256": "…"
    },
    "linux_deb": {
      "name": "flashrec_0.6.5_amd64.deb",
      "size": 12345678,
      "sha256": "…"
    }
  },
  "key_id": "update-2026"
}
```

- 资产名必须与版本号、平台、架构完全匹配；拒绝路径分隔符、前导点、超长名称。
- 自动下载前必须取得清单；启用签名时，签名校验通过后才信任清单中的版本、资产名和 SHA-256。
- 清单版本与 API 版本不一致时：以清单为准；若清单不可用则只提示，不自动下载。
- 唯一的例外是 §4.1「兼容旧 Release」：全部端点都没有 `latest.json` 时，才用 API 资产条目 + API `digest` / `SHA256SUMS.txt` 合成清单；0.6.4 起发布的 Release 不得依赖该回退。

### 4.3 Atom 兜底

只解析 `<entry><title>v0.6.5</title>` 与发布页链接。发现新版本时展示“有更新，请前往发布页”，**不猜下载地址、不自动安装**。

---

## 五、代理配置与切换策略

### 5.1 配置

写入 `settings.json` 的 `update` 组；`assets/default_settings.json` 同步提供默认示例。修改后下次检查生效，不要求重启。

```json
"update": {
  "enabled": true,
  "auto_check": true,
  "check_interval_hours": 4,
  "startup_delay_sec": 30,
  "auto_download": true,
  "skipped_version": "",
  "last_check_at": 0,
  "next_retry_at": 0,
  "fail_count": 0,
  "direct_enabled": true,
  "api_base": "",
  "probe": {
    "timeout_ms": 4000,
    "concurrency": 4,
    "cache_sec": 600
  },
  "proxies": [
    { "name": "gh-proxy",    "prefix": "https://gh-proxy.com/",     "enabled": true },
    { "name": "ghproxy.net", "prefix": "https://ghproxy.net/",      "enabled": true },
    { "name": "ghfast.top",  "prefix": "https://ghfast.top/",       "enabled": true },
    { "name": "gitmirror",   "prefix": "https://hub.gitmirror.com/", "enabled": true },
    { "name": "gh.llkk.cc",  "prefix": "https://gh.llkk.cc/",       "enabled": false },
    { "name": "moeyy",       "template": "https://moeyy.cn/gh-proxy/?url={url}", "enabled": false }
  ]
}
```

- `prefix`：直接拼在完整 GitHub URL 前，如 `https://gh-proxy.com/https://github.com/...`。
- `template`：支持 `{url}` 替换，兼容 `?url=` 形式；与 `prefix` 二选一。
- `probe.timeout_ms`：单个端点（含直连）测速超时，默认 4000ms。
- `probe.concurrency`：同时探测的端点数，默认 4，上限 8。
- `probe.cache_sec`：自动检查复用测速结果的时长，默认 600 秒；手动检查强制重测。
- 代理是否支持 `api.github.com` 由运行时探测自动识别，不再需要手工 `api` 字段。
- `api_base`：高级选项，用于自建 GitHub 镜像；非 loopback 地址强制 HTTPS。
- `direct_enabled` 只控制直连是否参与赛跑，**不代表优先**；直连与代理在同一轮测速中按速度竞争。
- `enabled` 为更新总开关；`auto_check` 控制启动/定时自动检查，手动检查不受其限制。
- `check_interval_hours`：两次自动检查的间隔，默认 **4 小时**；启动后先执行一次（延迟 `startup_delay_sec`），之后按该间隔循环。
- `startup_delay_sec`：启动后首次检查的延迟，默认 30 秒，避免与启动、首帧渲染争抢资源。
- 用户清空 `proxies` 且 `direct_enabled=true` 时只剩直连；两者都不可用则更新检查关闭并提示配置错误。

### 5.2 默认列表与信任策略

默认列表只是候选，**不保证长期存活**；发布前逐项实测，README 说明如何增删。代理只接收公开 GitHub URL，不携带账号、Token 或本地路径。

发布前筛选与运行时选择分两层：

- **发布前**：用 `tools/mirror_probe.py` 验证候选项的 API 转发、Range 下载速度、`SHA256SUMS.txt` 跨来源一致性；通过后才写入默认列表。
- **运行时**：应用只做轻量 API/清单完整响应体测速，不下载测试资产；真实安装包下载仍走完整性校验。

安全联动：

- **启用清单签名时**：默认代理可保持 `enabled=true`，恶意代理无法伪造已签名清单。
- **未启用签名时**：建议默认代理全部 `enabled=false`，由用户显式开启；所有端点失败时仍可手动打开发布页。

### 5.3 端点测速与完整响应体吞吐选择算法

1. **统一候选集**：`direct_enabled=true` 时，直连与全部 `enabled=true` 的代理进入同一候选集；直连没有优先位，配置数组顺序只在吞吐相同或全部未测出时兜底。
2. **API 赛跑**：候选集内全部端点并发请求 `<prefix>https://api.github.com/repos/jianglinbin/FlashRec/releases/latest`，统一受 `probe.timeout_ms` 与 `probe.concurrency` 约束；必须读取完整响应体直到 EOF，记录解压后字节数、完整下载耗时与吞吐（B/s）；超时、截断或非 JSON 视为失败。直连同样按普通选手计时，TTFB 仅作诊断、不参与排序。
3. **API 排名**：HTTP 200、完整响应体可解析且含 `tag_name` → 标记 `api-capable`，按完整响应体吞吐降序排序；吞吐最高项用于版本发现，不论它是直连还是代理。首包快但响应体下载慢的端点不会胜出。
4. **API 失败降级**：404/403/405/HTML/缺字段/响应体截断 → 标记 `manifest-only`，**不视为端点死亡**；加入清单赛跑。
5. **清单赛跑**：API 最快项判定有更新，或 API 赛跑无成功项时，候选集全部端点（含 `manifest-only`）并发请求 `latest.json`，同样以完整响应体吞吐（B/s）降序排序；吞吐最高的有效清单为权威。全部清单失败时：API 已判定有更新 → 尝试 §4.1「兼容旧 Release」合成清单（API 资产 + `digest`，必要时赛跑同版本 `SHA256SUMS.txt`），仍不可得才只提示、不下载。API 已判定“已是最新”时跳过清单赛跑，节省请求。
6. **双阶段选择**：版本发现用最快 API 端点；清单与下载用最快清单端点，两者可以是不同端点；`manifest-only` 代理只要清单赛跑胜出，就可承担本次下载。任何阶段都不给直连保留席位。
7. **测速即检测**：API 探测成功的响应直接用于版本比较；随后通过清单赛跑胜出者拉取 `latest.json` 并验签/校验，作为下载依据。
8. **粘滞**：按阶段记录上次胜出端点；若其吞吐 ≥ 该阶段最快项吞吐 ÷ 1.15（约 86.96%），继续使用，否则改用最快项，避免每次检查都换端点。
9. **缓存**：自动检查在 `probe.cache_sec` 内复用测速结果；手动检查强制重测，30 秒内重复点击仍去重。
10. **健康与降级**：每个端点记录 `Healthy / Cooling(until) / Suspicious`；连续 3 次失败冷却 30 分钟，后续按 5m → 15m → 60m 递增，成功清零。清单/下载阶段失败按该阶段排名顺延，不重新跑全量测速；手动检查绕过冷却。
11. **指标边界**：API 页与清单都是小文件，完整响应体吞吐仍受连接建立与代理转发影响，只用于选路，不等于大文件下载带宽。下载连续 30 秒无进度仍按下载器规则换端点；若后续需要大文件带宽排序，再增加 Range 试速，v1 不默认做。
12. **权威性**：探测结果只用于选路；版本、资产名、SHA-256 仍以 `latest.json` 为权威；旧 Release 兼容路径以 API 资产条目 + `digest` / `SHA256SUMS.txt` 为权威，二者冲突的资产不可下载。哈希/签名不符时换端点重试一次，仍不符则硬失败，**绝不提示安装**。全部端点失败时，自动检查静默退避，手动检查显示错误卡。

---

## 六、版本比较规则

- 当前版本来自 `FLASHREC_VERSION`；解析失败则禁用自动更新并记录日志。
- 标签支持 `v0.6.5` / `0.6.5`；只接受 `MAJOR.MINOR.PATCH[-prerelease]`，构建元数据忽略。
- 比较顺序：
  1. 主、次、补丁依次按数字比较（`0.6.10 > 0.6.9`）。
  2. 主版本相同才比较预发布标识；正式版 > 预发布版。
  3. 预发布标识按 semver：数字按数值、数字 < 字母、逐段比较。
- 判定：
  - `latest > current` → 有更新；
  - `latest == current` 或更旧 → 已是最新；
  - 永不降级；
  - 默认忽略 `prerelease=true` 的 Release；
  - `skipped_version` 精确匹配时不再提示；出现更高版本时重新提示；
  - 非法标签忽略该 Release，不能误判成“已是最新”。

| 当前 | 远端 | 结果 |
|---|---|---|
| 0.6.4 | 0.6.5 | 更新 |
| 0.6.4 | v0.6.4 | 最新 |
| 0.6.9 | 0.6.10 | 更新 |
| 0.6.5-beta.1 | 0.6.5 | 更新 |
| 0.6.4 | 0.6.5-beta.1 | 默认忽略 |
| 0.7.0-dev | 0.6.5 | 最新（不降级） |

---

## 七、静默下载、校验与缓存

### 7.1 资产选择

| 运行形态 | 选择资产 | 安装方式 |
|---|---|---|
| Windows 安装版 | `FlashRec-<ver>-win64-setup.exe` | Inno 交互式安装向导 + 重启 |
| Windows 便携版 | `FlashRec-<ver>-win64.zip` | 打开下载目录，手动替换 |
| Linux AppImage | `FlashRec-<ver>-x86_64.AppImage` | 自替换 + 重启 |
| Linux deb | `flashrec_<ver>_amd64.deb` | polkit 三件套齐备：自动安装（d496/d531）；缺失：打开文件夹人工交接 |
| 开发树/未知 | 不自动下载 | 打开发布页 |

### 7.2 缓存目录

新增 `paths::update_cache_dir()`：

- Windows：`%LOCALAPPDATA%\FlashRec\updates`
- Linux：`$XDG_CACHE_HOME/FlashRec/updates` 或 `~/.cache/FlashRec/updates`

```text
<version>/
  <asset>.part      # 下载中，可续传
  <asset>.ready     # 已校验，等待安装
```

启动时清理：旧版本目录、与当前待更新版本无关的 `.part`、已跳过版本的 `.ready`；最多保留一个待安装包。

### 7.3 下载与校验流程

1. 校验清单签名（若启用），取出资产名、大小、SHA-256。
2. 检查磁盘空间：至少 `size × 1.2 + 50MB`；未知大小要求 300MB。
3. 流式下载到 `.part`，进度最多 4Hz 上报主线程。
4. 支持 HTTP Range 续传：
   - 206 且 `Content-Range` 起点正确 → 追加；
   - 200 → 从头覆盖；
   - 416 → 删除 `.part` 重下。
5. 每个端点最多 2 次尝试（首次 + 续传）；连续 30 秒无进度视为失败；然后按清单赛跑排名切换下一个端点（直连与代理一视同仁）。
6. 下载完成后流式计算 SHA-256：
   - 与清单比对（旧 Release 兼容路径下，清单哈希即来自 API `digest` / `SHA256SUMS.txt`）；
   - 正常清单路径下，API `digest` / `SHA256SUMS.txt` 若存在，作为额外一致性检查；
   - 任一不符 → 删除文件、换端点重试；持续不符则硬失败。
7. 校验通过后落盘为真实资产名（`.exe/.zip/.deb`），并写 0 字节 `.ready` 标记，进入“可安装”。

取消/退出时保留 `.part`；下次启动若最新版本未变，可续传。

---

## 八、状态机与容错

### 8.1 状态机

```text
Idle
 ├─ 自动/手动检查 → Checking
Checking
 ├─ 无更新 → Idle（记录 last_check_at）
 ├─ 有更新 → Downloading（auto_download=true 且资产可用）
 ├─ 有更新但资产/清单不可用 → ManualOnly
 └─ 全部端点失败 → Backoff
Downloading
 ├─ 成功校验 → Ready
 ├─ 下载/校验失败 → Backoff（保留 .part）
 └─ 版本被更高版本取代 → 清理并重新检查
Ready
 ├─ 用户“立即安装” → Installing
 ├─ 用户“稍后” → Ready（本次运行不再弹）
 └─ 用户“跳过此版本” → Skipped（写 skipped_version，删除 .ready）
Installing
 ├─ 正常启动安装/交接 → Exiting
 └─ 启动安装器失败 → Ready + 错误提示
```

### 8.2 容错矩阵

| 场景 | 行为 |
|---|---|
| 直连 API 超时/DNS 失败 | 其他端点继续赛跑，按实测速度接替；不弹窗 |
| 直连比代理慢 | 直接选用更快代理，不保留直连优先权 |
| 首包快但响应体下载慢 | 按完整响应体吞吐排序，TTFB 不参与，吞吐低者落选 |
| 响应体截断/未读满 EOF | 该端点本轮失败，不计算吞吐、不参与排序 |
| 代理 API 不支持/返回 HTML | 标记 `manifest-only`，加入清单赛跑，不判死 |
| API 赛跑无成功项 | 清单赛跑（直连 + 全部代理）→ Atom |
| GitHub 返回 403/429 | 读取 `Retry-After` / `X-RateLimit-Reset` 退避；其他端点继续赛跑 |
| 代理返回 HTML/反代页 | 视为该端点失败，按速度顺延 |
| 全部端点不可用 | 自动检查静默失败；记录 15m/1h/6h/24h 退避；手动检查显示错误卡 |
| API 无 Release/404 | 视为该端点检查失败，不误报“已是最新” |
| 清单版本与 API 不一致 | 以签名清单为准；清单缺失则尝试旧 Release 兼容路径，仍失败才只提示 |
| 任一清单端点失败 | 清单赛跑按速度顺延；全部清单失败则走旧 Release 兼容路径（API 资产 + digest/SHA256SUMS） |
| 旧 Release 无 digest 且无 SHA256SUMS | 该资产不可下载，只提示发布页（绝不无哈希下载） |
| `manifest-only` 代理清单最快 | 允许承担清单与下载，不因 API 不可用而降级 |
| 资产 404 / 名称不匹配 | 换端点；仍失败则 ManualOnly |
| 下载中断/退出 | `.part` 保留，下次续传 |
| 磁盘满/无写权限 | 缓存目录失败时尝试 `%TEMP%`；仍失败则 ManualOnly |
| 哈希/签名不符 | 删除文件、换端点重试一次；仍失败硬失败，禁止安装 |
| 安装器启动失败 | 不退出应用，提示“可手动安装/打开下载目录” |
| 安装器执行失败（应用已退出） | 下次启动仍是旧版本，重新提示；保留安装日志 |
| 系统时间回拨 | `last_check_at` 在未来时按“立即检查”处理 |
| 检查时正在下载 | 忽略重复检查，不并发请求 |
| 用户手动检查 | 立即反馈；45 秒上限；失败显示原因与重试按钮 |

自动检查失败**不打扰用户**；只有用户主动检查时才显示错误。

---

## 九、更新提示与交互流程

```text
启动 30s 后 / 此后每 4h（工作线程条件变量计时）
        │
        ▼
   静默检查 ──无更新──▶ 结束（手动检查才提示“已是最新”）
        │
    有更新
        ▼
   静默下载 + 校验
        │
        ├─失败──▶ 静默退避（自动）/ 错误卡（手动）
        ▼
   更新就绪
        │
        ├─ 窗口可见且非全屏 ──▶ 顶栏更新图标（皮肤按钮左侧）
        │        │ 悬停：图标 + “更新软件”
        │        └ 点击 ──▶ 投屏中先二次确认；否则启动安装向导 → 退出主程序
        │
        └─ 窗口隐藏 / 全屏 / PiP ──▶ 托盘“安装更新 vX.Y.Z”，点击回窗 + 弹窗
```

### 9.1 弹窗内容

- 标题：发现新版本 `vX.Y.Z`
- 当前版本 → 新版本
- 安装包大小
- 更新说明（最多 8 行，纯文本，超出省略）
- 按钮按安装形态变化：
  - Windows 安装版：`立即安装` / `稍后` / `跳过此版本`
  - AppImage：`立即更新并重启` / `稍后` / `跳过`
  - 便携 ZIP：`打开下载文件夹` / `稍后` / `跳过`
  - deb：polkit 齐备 = `立即安装` / `稍后` / `跳过`（d531）；缺失 = `打开所在文件夹` / `稍后` / `跳过`
  - 开发树：`打开发布页` / `关闭`
- `Esc` = 稍后；`Enter` = 主操作；点击遮罩不关闭。

### 9.2 行为约定

- **自动检查**：下载与校验全程静默，不弹窗；就绪后只在顶栏显示更新图标。
- **就绪提示**：图标按钮位于皮肤按钮左侧；悬停展开为“更新软件”；单击启动交互式安装向导，确认安装器已启动后主程序退出。不得静默安装。
- **手动检查**：打开“检查中/下载中”小弹窗；关闭弹窗不取消下载，托盘继续显示进度。
- **稍后**：只关闭当前弹窗；顶栏更新图标仍在，随时可再次安装。
- **跳过此版本**：写 `skipped_version` 并删除已下载包；只有出现更高版本才再次提示。
- **投屏/镜像中**：点击顶栏图标先弹出“更新会中断当前投屏”警告，二次确认后才启动安装向导。
- **窗口隐藏 / 全屏 / PiP**：顶栏不可见；托盘显示“安装更新 vX.Y.Z”，点击回窗并打开安装卡。
- **安装中**：主线程启动安装器（Windows 为可见的 Inno 向导）后立即进入退出清理，安装器经 Restart Manager 等待旧进程结束后替换文件。

### 9.3 托盘

- 新增菜单项 id `6`：`检查更新`。
- 动态文案：
  - `正在检查更新…`（禁用）
  - `正在下载更新 42%`（禁用）
  - `安装更新 v0.6.5`
  - `已是最新版本`（本次运行短暂显示）
- 悬停提示追加“· 更新就绪”。
- 托盘菜单每次打开重建，直接读取服务状态。

---

## 十、UI / i18n / 渲染实现

### 10.1 ViewInput

新增固定大小、可平凡拷贝的结构，禁止 `std::string`：

```cpp
struct UpdateUi {
  uint8_t stage;          // 0 无 / 1 检查中 / 2 下载中 / 3 就绪 / 4 安装中 / 5 失败
  uint8_t progress;       // 0..100
  uint8_t asset_kind;     // setup / zip / appimage / deb / none
  bool prompt;            // 主线程决定是否显示弹窗
  bool manual;            // 手动检查触发的弹窗
  char version[24];
  char current[24];
  char size[24];
  char notes[768];
  char error[192];
};
```

- 加入 `ViewInput`，保持 `static_assert(std::is_trivially_copyable<ViewInput>::value)`。
- `input_changed()` 与渲染侧归因条目同步增加更新字段比较。
- 打开/关闭弹窗用 `force_dirty_` 全窗重绘；进度变化只刷新弹窗区域。

### 10.2 绘制与输入

- 新增 `draw_update_dialog()`，复用 `draw_help()` 的“全屏遮罩 + 居中卡片”模式；颜色、圆角、间距全部取 `Theme` token。
- 弹窗置顶；打开时强制关闭右键菜单、皮肤弹层、倍速弹层、帮助面板。
- 弹窗打开时输入优先级最高：点击只命中弹窗按钮；Enter/Esc 由弹窗消费；其他快捷键不响应。
- `BtnId` 增加 6 个更新按钮，`ButtonFx::kMax` 从 16 提到 24。
- 新增 `UiIntent::Kind`：
  `UpdateInstall / UpdateLater / UpdateSkip / UpdateRetry / UpdateOpenFolder / UpdateOpenPage`。
- 新增 `UiRegions` 弹窗区域与布局函数，驱动局部重绘与命中测试。

### 10.3 i18n

新增约 25–30 个 key，至少覆盖：

- 标题/版本/大小：`UpdTitle`、`UpdDetected`、`UpdCurrent`、`UpdSize`
- 按钮：`UpdInstall`、`UpdLater`、`UpdSkip`、`UpdRetry`、`UpdOpenFolder`、`UpdOpenPage`
- 状态：`UpdChecking`、`UpdUpToDate`、`UpdDownloadingFmt`、`UpdReady`
- 错误：`UpdErrorNetwork`、`UpdErrorVerify`、`UpdErrorDisk`、`UpdErrorPermission`、`UpdErrorInstall`、`UpdErrorUnknown`
- 形态提示：`UpdPortableHint`、`UpdDebHint`、`UpdDevHint`、`UpdCastWarning`
- 托盘：`UpdTrayCheck`、`UpdTrayDownloadingFmt`、`UpdTrayReadyFmt`

全部加入 `i18n.h` 枚举与中英两张表，由 `tests/i18n_check.py` 校验。

---

## 十一、安装矩阵

| 运行形态 | 识别方式 | 安装动作 | 失败处理 |
|---|---|---|---|
| Windows 安装版 | 卸载注册表项 `{7A3E9C21-4B6D-4F58-9C2A-1E5D8B7F0A34}_is1` 的 `InstallLocation` 与当前 exe 匹配 | 启动可见的安装向导后退出清理：`setup.exe /NORESTART /FORCECLOSEAPPLICATIONS /RELAUNCH=1 /LOG=...`（**不加 `/VERYSILENT`**） | 无法启动安装器 → 留在应用内提示；安装失败下次启动重新提示 |
| Windows 便携版 | 注册表无匹配项 | 打开下载目录，提示退出后解压覆盖；不自动替换 | 用户手动处理 |
| Linux AppImage | `APPIMAGE` 环境变量存在 | 助手内哈希复核（d533）→ 新文件复制到同目录临时名 → 旧文件改 `.old` → 原子 rename → 最终 rename 失败回滚 `.old`（d533）→ 等待父进程退出的重启助手 | 哈希不符/目录不可写/rename 失败 → 打开目录手动替换，保留 `.old` 供回滚；全程日志 `<资产>.update.log`（d533） |
| Linux deb | 非 AppImage，且可执行文件位于 `/usr/` 系统路径 | 下载 `.deb` 并校验；`pkexec` + `polkitd` + 图形会话三件套齐备时：应用退出 → 助手复核哈希 → `pkexec apt install ./deb`（授权框系统弹出，密码不经过我方进程）→ 自动拉起新版（d496/d531） | 三件套缺失 → 打开所在文件夹，提示用软件中心或 `sudo apt install <path>`；授权拒绝/安装失败 → 助手日志 `<deb>.install.log`，应用内回退 Ready 弹窗 |
| 开发树/未知 | 以上都不匹配 | 只打开发布页，不自动下载安装 | — |

### 11.1 Windows Inno

- `tools/installer_windows.iss` 增加 `/RELAUNCH=1` 自定义参数解析（`{param:RELAUNCH}`）；`[Run]` 仅在该参数存在时以原用户身份启动新版本。
- 保留 `PrivilegesRequired=lowest`：交互式升级默认不触发 UAC，用户可手动选择管理员模式。
- 安装日志写 `%TEMP%\FlashRec-update.log`。
- 单实例互斥锁在退出清理阶段释放；安装器通过 Restart Manager 等待旧进程退出。

### 11.2 Linux AppImage 重启助手

- 父进程完成清理后 `fork` 脱离会话的子进程：等待父 PID 消失 → 备份旧文件 → rename 新文件 → exec 新 AppImage。
- 新版本首次启动成功后清理 `.old`；新版本无法启动时用户可手动恢复 `.old`。
- 该路径必须在 vm1 或等价 Linux 环境实测。

---

## 十二、安全模型

- 仅允许 HTTPS；禁止 `http://`（loopback 测试地址除外）。
- libcurl 开启 `SSL_VERIFYPEER` / `SSL_VERIFYHOST`；Windows Schannel 使用系统证书库，Linux OpenSSL 使用系统 CA。
- 重定向最多 5 次且不得降级到 HTTP；响应体设上限。
- 资产名严格白名单，禁止路径穿越；下载目录固定，不照搬服务器文件名。
- 不向代理发送账号、Token、本机路径。

### 12.1 清单签名（待拍板）

第三方代理本质上可以终止 TLS、替换内容；仅靠 HTTPS + SHA-256 无法防恶意代理。建议引入清单签名：

- CI 私钥签名 `latest.json`，生成 `latest.json.sig`；私钥只放 GitHub Actions Secret。
- 应用内嵌公钥，先验签再信任版本、资产名和 SHA-256；签名覆盖清单原始字节，签名前不得重新格式化。
- 签名失败 = 硬失败，不下载、不安装。
- 公钥支持 `key_id` 轮换。
- 若拍板启用，验签实现走**跨平台库**（Ed25519 小型实现或 OpenSSL），不引入平台专属验签组件，延续 d449 的零平台组件原则。

未启用签名时，只能依赖 TLS 与 GitHub 账号安全，并在文档中明确残余风险。

### 12.2 其他

- Release notes 按纯文本处理，剥离 Markdown 控制符并截断。
- 下载文件只在用户确认后执行；执行前必须完成签名与哈希校验。
- 不自动提权，不静默安装。
- 日志记录端点、HTTP 状态、哈希前缀、签名结果，不记录敏感信息。
- 未做 Authenticode：SmartScreen 告警仍可能存在，另立版本处理。

---

## 十三、配置、构建与 CI

### 13.1 Config

```json
"update": {
  "enabled": true,
  "auto_check": true,
  "check_interval_hours": 4,
  "startup_delay_sec": 30,
  "auto_download": true,
  "skipped_version": "",
  "last_check_at": 0,
  "next_retry_at": 0,
  "fail_count": 0,
  "direct_enabled": true,
  "api_base": "",
  "probe": {
    "timeout_ms": 4000,
    "concurrency": 4,
    "cache_sec": 600
  },
  "proxies": []
}
```

- `Config` 增加 `update` 字段、`UpdateProbe` 与 `std::vector<UpdateProxy>`。
- `check_interval_hours` 默认 4；自动检查时机 = 启动后 `startup_delay_sec` 一次，此后每隔该间隔一次。
- `direct_enabled` 仅表示直连是否参与测速赛跑，不定义优先级。
- 扩展现有 `MiniJson`，增加 `update.probe` 组与 `update.proxies` 对象数组解析（参考 `ui.window.monitors`）。
- `Config::patch` 持久化 `skipped_version` / `last_check_at` / `next_retry_at` / `fail_count`；只在状态转换时写盘，不按进度写。
- 默认值同时写入 `Config` 与 `assets/default_settings.json`。

### 13.2 CMake / 依赖

- 新增 `src/update/*.cpp`、`src/platform/update_install_*.cpp`、`src/ui/views/update_dialog.cpp`。
- libcurl 走 FetchContent 源码构建，钉 release tag；Windows `CURL_USE_SCHANNEL=ON`，Linux `CURL_USE_OPENSSL=ON`；禁用不需要的特性控制体积。
- Linux 依赖现有 `libssl-dev`；Windows 不新增系统库依赖。
- 定义 `FR_UPDATE_REPO="jianglinbin/FlashRec"`，避免仓库地址散落。
- 更新 README 的构建依赖与更新说明。

### 13.3 CI / 打包

- `.github/workflows/release.yml`：
  1. 构建四件安装包；
  2. 校验四件齐全；
  3. 生成 `latest.json`（真实大小 + SHA-256）；
  4. 启用签名时生成 `latest.json.sig`；
  5. 将清单（及签名）加入 Release 资产；
  6. 保留 `SHA256SUMS.txt`。
- `tools/package_windows.sh` / `tools/package_linux.sh` 不生成清单，清单只由 CI 在四件齐全后生成，避免本地漏包产生错误清单。
- Release 正文仍由 `RELEASE_NOTES` 回填；清单中的 `notes` 可选，缺失时 UI 显示“详情见发布页”。

---

## 十四、测试计划

### 单元测试

- semver 解析与比较边界（数字、v 前缀、预发布、构建元数据、非法标签）。
- 端点测速排序：模拟直连与不同完整响应体吞吐的代理同轮竞速、并发上限、同吞吐回退配置顺序；TTFB 更快但完整响应体更慢的端点不得胜出。
- API 不支持的代理自动降级为 `manifest-only`，仍能参加清单赛跑并可在清单胜出后承担下载。
- 直连较慢时选代理、代理较慢时选直连；`direct_enabled=false` 时直连不参与请求。
- API 胜出端点与清单胜出端点可以是不同端点；手动检查强制重测；`probe.cache_sec` 内缓存生效。
- 代理粘滞（吞吐 ≥ 该阶段最快项 ÷ 1.15）、熔断、退避、手动检查绕过冷却。
- 自动调度：启动延迟 30 秒后首查、此后每 4 小时一次；休眠/时间回拨按到期处理；手动检查与自动检查合并去重。
- 非阻塞契约：模拟慢速/挂起端点时，主线程取快照与 UI 帧循环耗时不随网络等待增长；更新工作线程被阻塞不影响渲染线程帧率与 DMR 响应。
- API / `latest.json` / Atom 解析：坏 JSON、截断、HTML 页面、缺字段。
- 资产名白名单与版本匹配。
- SHA-256 已知向量、断点续传偏移校验。
- 签名验证（若启用）：正确、篡改清单、错误公钥、空签名。

### 集成测试

已落地 `tests/mock_update_server.py`（ThreadingHTTPServer，按后缀提供 `releases/latest`、`latest.json`、`releases.atom` 与资产，支持 Range 206/416；清单四键可指向同一测试文件）。联调时在 `update.proxies` 加一条 `http://127.0.0.1:<port>/`（仅回环放行，远端仍强制 HTTPS），用隔离的 `APPDATA` / `LOCALAPPDATA` 启动即可复现完整链路。模拟场景：

- API 成功、403/429、坏 JSON；
- 直连 TTFB 50ms/完整响应 600ms、代理 A TTFB 200ms/完整响应 250ms、代理 B 超时，断言 API 赛跑按完整响应体吞吐选 A；清单阶段直连完整响应 100ms、A 400ms，断言清单与下载改选直连；
- 某端点首包后响应体停滞或被截断，断言不计算吞吐、由下一名接替；
- 代理 API 失败但清单最快，断言该 `manifest-only` 代理承担清单与下载；
- 签名错误、资产 404、下载截断、Range 续传；
- 全部端点失败 → 退避；
- 哈希不一致 → 换端点/硬失败；
- 版本低于当前 → 不更新。

联调可用 `update.api_base` 或代理前缀指向 loopback；`http_client` 只对 127.0.0.1 / localhost / [::1] 放行明文 HTTP，其余端点（含远端代理）一律强制 HTTPS。

### 手工验收

1. Windows 10/11：安装版点击顶栏更新图标弹出安装向导、完成升级并重启、保留配置；便携版打开目录提示。
2. Linux vm1：deb 交接、AppImage 自替换与重启、只读目录失败提示。
3. 投屏中更新 → 延后提示；托盘主动安装 → 中断警告。
4. 断网、代理全挂、仅代理可用、直连慢于代理、API 限额。
5. 跳过版本、稍后、退出后续传。
6. 真实升级：0.6.4 → 0.6.5 作为最终验收。

---

## 十五、里程碑与排期

| 阶段 | 内容 | 预估 |
|---|---|---|
| M0 | 拍板安全/代理/安装交互；确认开工编号（当前 d453 之后，即 d454 起） | 0.5 天 |
| M1 | Config 扩展、semver、JSON、清单模型与单测 | 1.5 天 |
| M2 | libcurl FetchContent、http_client、CMake/CI 依赖 | 2 天 |
| M3 | 端点策略、全端点 API/清单完整响应体测速、检测链、下载器、校验 | 2.5 天 |
| M4 | UpdateService、主循环、托盘、配置落盘 | 1.5 天 |
| M5 | 更新弹窗、意图、i18n、damage 归因 | 1.5 天 |
| M6 | Windows Inno + Linux 安装矩阵 | 2.5 天 |
| M7 | CI 清单/签名、测试、文档、封版 | 1.5 天 |
| 缓冲 | 真机联调与代理实测 | 1.5 天 |

合计约 **12–15 人日**；Linux 真机测试与签名实现是最大不确定项。

台账从 d450 之后逐条追加，预计覆盖：Config/HTTP、检测/代理、下载/校验、服务/主循环、弹窗/i18n、安装矩阵、CI/签名、测试/封版。发布仍遵守规则 12：四件安装包 + 清单（+ 签名）一次发布；0.6.4 发布说明注明“自动更新从 0.6.4 起生效，0.6.3 及更早需手动升级”。

---

## 十六、待拍板事项

1. **清单签名是否纳入 0.6.4？** 建议纳入；若启用，验签走跨平台库（Ed25519 小型实现或 OpenSSL），不引入平台组件。
2. **默认代理列表**：是否采用上面的候选表？若未启用签名，建议默认全部关闭，由用户显式开启。
3. **Windows 便携 ZIP**：v1 只做“打开下载目录 + 手动覆盖”，还是恢复 d448 的批处理自动换装？后者约 +2–3 天。
4. **提示延后条件**：投屏、镜像、全屏播放、PiP 时默认延后，是否同意？还是只延后“投屏/镜像”？
5. **Linux deb**：下载后只做目录/发布页交接，不自动调用 sudo/软件中心，是否同意？
6. **自动检查默认值**：已定检查节奏为「启动后一次 + 每 4 小时一次」；剩余待拍板的是默认是否开启（`auto_check=true`），还是首次启动询问用户（涉及隐私与网络请求）。

---

Sources（默认代理候选仅作参考，发布前需实测）：

- [GitHub 国内镜像站汇总](https://devpress.csdn.net/v1/article/detail/160146093)
- [GitHub 国内下载加速工具合集](https://m.blog.csdn.net/dongxiaohui2008/article/details/164058678)
- [GitHub Proxy](https://www.ebingou.cn/gongju/22521.html)
- [ghfast.top 实测](https://grapecity.csdn.net/6a8b0a73662f9a54cb9fb1fe.html)
