# 多网卡支持方案（MULTI_NIC_PLAN）

> v0.5.0 / 台账 d108 起。症状与根因定位见 `ledger/v0.5.0.md` d108。
> 本文件是实施依据：锚点清单 + 风险控制 + 分阶段验收。
> **开工前先读 `AGENTS.md` 规则 8（third_party 只读，改动走构建期 patch）与规则 5（平台宏只在 `src/platform/`）。**

---

## 1. 目标

一台电脑有多块网卡时（物理网卡 + Hyper-V 交换机 + VMware 虚拟网卡 …）：

1. **每个网段都能发现设备**：SSDP 组播在所有候选接口上加入（M-SEARCH 各段都收得到）；
2. **响应按来源网段给对的 IP**：M-SEARCH 响应的 `LOCATION` 与回复源地址，用"客户端所在网段的那块本机网卡 IP"；
3. **无对端的广播按"谁问就按谁回"的推广规则发**（d117 用户拍板，废除"优选网卡"功能决策）：
   ALIVE/BYEBYE **每张网卡各发一份**（各带指向自身 IP 的 LOCATION）；描述文档 `URLBase`
   按请求 Host 头生成（= 对端连我们用的地址）；
4. **HTTP 服务全接口可达**：设备描述 / SCPD / SOAP / GENA 订阅，任意网段都能连进来；
5. **状态仍唯一**：一个 UDN、一套播放状态机、一份 mpv（不做多进程、不做状态同步）。

> 兼容性铁律：**单网卡场景的行为必须与 v0.4.0 逐字节等价**（同一网段内的日志、LOCATION 内容与回复源地址都不变）。

---

## 2. 为什么只能改库（结论摘要）

libupnp 1.14.31 的 IPv4 路径是**单接口架构**（全局只有 `gIF_IPV4`），三处硬依赖：

| 能力 | 位置 | 现状 |
|---|---|---|
| HTTP bind | `miniserver.c:1247` | `init_socket_stuff(&ss4, gIF_IPV4, 4)` → 只监听一块网卡 |
| SSDP 组播 | `ssdp_server.c:999` | 只 `IP_ADD_MEMBERSHIP` 一个接口 |
| SSDP 回复 | `ssdp_device.c:387` | 回复源地址 = `gIF_IPV4`（写死） |
| LOCATION（SSDP 响应） | `ssdp_device.c CreateServicePacket` ← device handle | 注册时一次性拼死，之后照抄 ⇒ 已由 S3 按对端重写 |
| **URLBase（文档体内）** | `urlconfig.c config_description_doc()` | libupnp **无条件**用 `gIF_IPV4` 重写（缺失新建 / 存在只换主机段）⇒ 控制点按它解析相对 `controlURL/eventSubURL`，SOAP 打到虚拟网卡 ⇒ **发现成功但投屏失败** |
| GENA 订阅校验 | `gena_device.c:1247-1280` | **不在本机网段直接 `return -1` 拒绝订阅** |

不改库的旁路全部验证过、均不通：传 `"0.0.0.0"` 当接口名被 `UpnpGetIfInfo` 拒绝（按 FriendlyName 比对）；`gIF_IPV4` 虽是非 static 全局可直接写符号，但 HTTP 已在 `UpnpInit2` 内 bind 完、且 LOCATION 必须是具体 IP；注册多个 device handle 会让每个 M-SEARCH 收到 N 份同 ST 响应。

**好消息**：GENA 的**发送**走 `http_Connect`（`httpreadwrite.c`），**不绑定源地址**，源 IP 由内核按路由选择 → 多网卡下天然正确，**无需改动**。

---

## 3. 锚点清单（构建期补丁，共 13 处：A0/A1/A2 + S1/S2/S3/S4 + G1 + V0/V1/V2 + W1/W2）

补丁由 `cmake/deps.cmake` 在 `add_subdirectory(pupnp)` **之前**执行，形式为**字符串级锚点替换**
（通用机制在 `cmake/pupnp_patch_util.cmake`，多网卡锚点在 `cmake/pupnp_multi_if.cmake`，
http_trace 迁移锚点在 `cmake/pupnp_http_trace.cmake`；免构建预检 `tools/pupnp_patch_check.py`）。
逻辑主体在**我方新文件**里，第三方源码中只留"调用我方函数"的钩子。

| 编号 | 文件 | 锚点（现状代码） | 替换为 |
|---|---|---|---|
| **N** | `src/platform/net_if.{h,c}`（新增，非补丁） | — | 接口枚举 + peer→local 选路 + bind-any 常量 + 逐网卡广播/文档本地化支撑；编入 `upnp_static` 目标 |
| **A1** | `upnp/src/genlib/miniserver/miniserver.c` | `err_init_4 = init_socket_stuff(&ss4, gIF_IPV4, 4);` | `err_init_4 = init_socket_stuff(&ss4, fr_net_if_http_bind(), 4);` |
| **A2** | `upnp/src/api/upnpapi.c` | `UpnpGetIfInfo()` 收尾（`inet_ntop(AF_INET, &v4_addr, gIF_IPV4, …)` 之后） | 追加 `fr_net_if_scan();`（记录主接口 + 全部候选接口） |
| **S1** | `upnp/src/ssdp/ssdp_server.c` | 单个 `IP_ADD_MEMBERSHIP`（`imr_interface = gIF_IPV4`） | 逐个候选接口 join；**主接口失败仍按原逻辑报错**，其余失败仅日志 |
| **S2** | `upnp/src/ssdp/ssdp_device.c` `NewRequestHandler()` | `inet_pton(AF_INET, gIF_IPV4, &replyAddr)` | `fr_net_if_local_for(peer_ip)` 选本机 IP → `replyAddr`（失败回退 `gIF_IPV4`） |
| **S3** | 同上，`SendToCaller()` 调用之前 | `LOCATION: http://<旧IP>:<port>/…` | 同长度安全重写：**新分配副本**替换主机部分，原指针不动（所有权归调用方） |
| **S4**（d118） | 同上 `NewRequestHandler()`，单播回复之后 | 无（插入） | DestAddr 为组播（`fr_net_if_addr_is_mcast_nbo`）且未强制地址时：逐网卡复制 NOTIFY，每份 `fr_net_if_rewrite_location` 指向本网卡 → `fr_net_if_force_begin(ip)` + 递归 `NewRequestHandler` + `fr_net_if_force_end`（TLS 覆盖选路） |
| **G1** | `upnp/src/gena/gena_device.c` `gena_validate_delivery_urls()` | 不在 `gIF_IPV4`/`gIF_IPV4_NETMASK` 网段 → `return -1` | 命中**任一**本机接口网段即通过；全不命中才拒绝（保持原日志） |
| **V0** | `upnp/src/urlconfig/urlconfig.c` | 该文件不含 `upnpapi.h` | 单独引 `platform/net_if.h` |
| **V1/V2** | 同上 `config_description_doc()` 两处 `append_str(&url_str, ip_str)` | `URLBase` 主机段 = `gIF_IPV4`（且**丢了端口**就会更糟） | `fr_net_if_preferred_host(ip_str)`：只换主机段、**端口原样保留**，取优选网卡（仅作兜底；实际发送路径已被 W1/W2 按 Host 覆盖） |
| **W1**（d119） | `upnp/src/genlib/webserver/webserver.c` `get_alias()` 成功分支 | 无（插入） | 取请求 Host 头 → `fr_net_if_doc_localize(doc.buf, doc.length, host…)` 生成按 Host 视角的描述文档副本（**整 authority 替换**：Host 无端口保留原端口，防丢端口/防双端口）并修正 `FileLength` |
| **W2**（d119） | 同上 `case RESP_XMLDOC` 发送处 | 无（插入） | `fr_net_if_doc_take(&len)` 取 W1 的 TLS 副本发送（控制点拿到的 `URLBase` = 它自己访问所用的地址） |

---

## 4. 风险清单与缓解（**重点**）

### R1 锚点漂移（libupnp 升级后补丁失效）
- **缓解**：替换前 `string(FIND)` 检测锚点存在；不存在 → **`FATAL_ERROR`**（configure 阶段就炸，绝不静默漏补）；已打过 → 幂等跳过（检测替换后的特征串）。
- **可观测**：configure 打印 `[FlashRec] pupnp 多网卡补丁：应用 N 处` / `已是最新，跳过`。
- **代价**：升级 libupnp 时若锚点漂移，构建立刻失败并指明文件与锚点，改一行即可。

### R2 多接口逻辑本身引发投屏回归
- **缓解 1（编译期开关）**：`-DFR_MULTI_IF=OFF` → **完全不打补丁**，二进制行为与 v0.4.0 一致；排查回归时一键排除本特性。
- **缓解 2（运行期兜底）**：`fr_net_if_local_for()` 匹配不到任何网段 → 回退 `gIF_IPV4`；`fr_net_if_scan()` 收录 0 个接口 → 各锚点退回原行为（A1 仍传原 `gIF_IPV4`）。
- **缓解 3（日志）**：启动打印全部候选接口（IP/掩码/名字/是否主接口）；每次 SSDP 响应打印"来源 IP → 选用本机 IP"；每接口 join 结果逐条打印。
- **验收**：单网卡对照实验——同一客户端、同一请求，v0.4.0 与新版日志中的 LOCATION 与回复源地址必须一致。

### R3 S3 字符串重写的内存安全
- **原则**：**绝不改动 `RqPacket` 里的原指针**（其所有权在调用方 `AdvertiseAndReply`，由它 free）。
- **做法**：为每个包 `malloc` 一份副本 → 只改副本的 LOCATION 主机段 → 发送副本 → 发完由本函数 `free` 副本。
- **边界**：新 IP 与旧 IP 长度不同 ⇒ 一律用副本（不原地改），避免踩缓冲区长度；`malloc` 失败 → 退回发原包（退化为单接口行为，不崩）。
- **验收**：多网段反复搜索 + ASan/Dr.Memory 抽查（Linux 侧可用）。

### R4 组播加入失败 / 重复加入
- **缓解**：每个接口独立 `IP_ADD_MEMBERSHIP`；某个接口不支持组播（如纯点对点隧道）只记 WARN 不中断；同一 IP 只加入一次（去重）。
- **注意**：Windows 上失败返回 `WSAEADDRINUSE` 属"已加入"，按成功处理。

### R5 HTTP 监听 0.0.0.0 扩大暴露面
- **事实**：原来只监听一块网卡，现在含虚拟网卡在内全部可访问（这是特性本身）。
- **缓解（后续可加）**：配置项 `dlna.interface_allow/deny`（按接口名子串）过滤参与接口；默认全参与。
- **安全说明**：本应用是 DLNA 渲染器，暴露面为设备描述/SCPD/SOAP/GENA（无鉴权，UPnP 本身如此）；不新增远端执行面。

### R6 Windows / Linux 差异
- **缓解**：接口枚举的平台宏全部关在 `src/platform/net_if.c`（规则 5）；两平台各自实现（`GetAdaptersAddresses` / `getifaddrs`）并各自实测。
- **一致性**：`fr_net_if_local_for()` 的网段判定两平台同一套逻辑（`(peer & mask) == (ip & mask)`，网络序直接按位与）。

### R7 G1 放宽后放行"真的不可达"的订阅
- **分析**：G1 放行的是"订阅地址落在本机某接口网段"的请求；跨网段（如客户端在 NAT 外）仍会被拒绝，与原行为一致。
- **收益**：修掉当前"多网卡时同网段客户端被误拒"的 bug（原逻辑只认 `gIF_IPV4` 一块网卡的网段）。
- **回归**：单网卡下 G1 的判定与原来完全等价（只有一个网段）。

---

## 5. 分阶段实施与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| P1 | `net_if` 模块（新增，零补丁） | 单元自测：本机 6 块网卡全部列出、掩码正确、`local_for()` 对 192.168.2.x / 192.168.32.x 各返回对应本机 IP |
| P2 | cmake 补丁机制 + A1 + A2 | configure 打印补丁处数；启动日志出现 "HTTP bind 0.0.0.0"；`curl http://192.168.2.99:49152/fr/device.xml` 与 `curl http://192.168.32.1:49152/...` **都能**取到描述 |
| P3 | S1（多接口组播）+ S2/S3（按来源 LOCATION） | 从 192.168.2.x 与 192.168.32.x 两侧各发一次 M-SEARCH，**各自只收到指向本网段 IP 的 LOCATION** |
| P4 | G1（订阅校验放宽） | 非主网段客户端 SUBSCRIBE 成功（原为 412/拒绝），并收到初始 NOTIFY |
| P4 | G1（订阅校验放宽） | 非主网段客户端 SUBSCRIBE 成功（原为 412/拒绝），并收到初始 NOTIFY |
| **P4b** | **URLBase 修复（V0–V2）** | 描述里 URLBase 指向本机网卡**且带端口**；按客户端方式发真实 SOAP 在各段全 200 |
| P5 | 单网卡回归对照 | 关掉多余网卡（或 `FR_MULTI_IF=OFF`）跑 v0.4.0 行为对照，LOCATION/源地址一致 |
| P6 | Linux 侧同验 | vm1 上构建 + 单/多接口（docker0/virbr0）测试 |

> 状态（2026-09-17）：P1/P2/P3/P4b **已实测通过**（见 §8）；P4 的 GENA 订阅只在"命中任一网段"层面
> 由单元断言覆盖，未做真实 SUBSCRIBE 往返；P5 的等价性由补丁双向可逆 + 单网卡回退逻辑保证，
> 未做逐字节对照；**P6（Linux）未做**。

---

## 6. 回退策略

1. **单点回退**：`-DFR_MULTI_IF=OFF` 重新 configure → 补丁不应用（源码树为原始状态），行为回到 v0.4.0。
2. **运行期降级**：接口枚举失败 → 各锚点自动退回原逻辑（不崩、不退化为"无服务"）。
3. **补丁可逆**：替换是纯字符串操作，不清洗源码树；重新 `tools/fetch_deps.sh` 拉干净源码即恢复原状。

---

## 7. 规格同步（已完成 2026-09-17）

- `DMR_SOAP_SPEC.md` §5.6：把「SSDP 绑定 IP 与 HTTP 监听 IP 必须同一块网卡」升级为
  「多网卡各自独立可发现；响应按来源网段返回该网段的本机 IP；HTTP 全接口监听」。
- `AGENTS.md` 目录表：`src/platform/` 的"只放"列补 `网络接口枚举（net_if）`。
- `ledger/v0.5.0.md`：按阶段追加 dN 条目（不攒批）。


---

## 8. 实测结论与已知限制（2026-09-17）

### 8.1 已实测通过（本机 4 网卡：192.168.2.99 / 192.168.32.1 / 192.168.77.1 / 192.168.232.1）

| 层 | 验证方式 | 结果 |
|---|---|---|
| 接口枚举/选路 | `tests/net_if_selftest.c` | **61 项断言全通过**（d120 起，含 doc_localize 6 用例）；四网卡 masks 正确，`local_for` 各段回各自 IP、跨段回主接口 |
| HTTP 全接口 | `tests/multi_nic_check.py` P2 | 四段 `GET /description.xml` 全 200（改前只有 192.168.32.1 连得上） |
| 发现 | 各段各发一次 M-SEARCH | **每段只收到指向本段 IP 的 LOCATION**；四段各 1 份回复（另过滤掉局域网里另一台 DLNA 设备 192.168.2.30 的回复） |
| 通告（逐网卡） | `--watch-all`（d121） | **每张网卡各收 12 条 `ssdp:alive`，LOCATION 主机段全部 = 该网卡 IP**（S4）；ALIVE 集中在启动瞬间，须先起监听再启动设备 |
| **控制面** | P4：按客户端方式取描述 → `URLBase` 解析相对 `controlURL` → 发**真实 SOAP** | 四段 `URLBase` = 请求 Host（**单端口**，d120 修复双端口）；三个 action（GetTransportInfo/GetVolume/GetProtocolInfo）**全 200**，响应含真实状态 |
| 真机投屏 | 手机（192.168.2.103，DumediaDLNA） | SetAVTransportURI → PLAYING（21s）→ Stop 全流程正常 |
| 补丁可逆 | `git -C third_party/pupnp diff \| sha1sum` | ON→OFF→ON 往返指纹一致（ON `d8e629e10ab55e4f` / OFF `27ca9f66dd14a53e`）；锚点 13 处经 `tools/pupnp_patch_check.py` 预检全命中 |

在线验收命令：

```bash
# 起程序（build/bin，控制台版）；然后：
python tests/multi_nic_check.py                 # 发现 + 描述 + 控制面
python tests/multi_nic_check.py --watch-all     # 逐网卡通告（先起监听，窗口内重启设备）
python tests/multi_nic_check.py --expect-all 192.168.32.1   # 负向对照：旧版行为
# 回归对照：cmake --preset win-msvc -DFR_MULTI_IF=OFF && ninja -C build → 行为回到 v0.4.0（可再 ON 切回）
```

### 8.2 已知限制

1. ~~`URLBase` 只能是一块网卡~~ —— **已解决（d119 W1/W2）**：描述文档按请求 Host 头
   逐请求本地化，控制点拿到的 `URLBase` 就是它自己访问所用的地址；隔离网段不再是死区。
2. ~~ALIVE/BYEBYE 只在优选网卡上广播~~ —— **已解决（d118 S4）**：逐网卡各发一份，
   各带指向自身 IP 的 LOCATION；BYEBYE 同路径。
3. **未测**：真实第二台机器/虚拟机上的端到端投屏（VM 隔离网段对照，等用户排期）；Linux 侧构建与
   `docker0/virbr0` 多接口回归（P6，待 vm1）；GENA 真实 SUBSCRIBE 初始 NOTIFY。
4. `src/dmr/dmr_device.cpp` 里仍按 libupnp 给的 IP 拼一个 `URLBase` 占位值（其主机段随后必被
   libupnp 改写，只有 scheme+path 被采纳）—— 属历史写法，保留但已在 d112 记录。
5. IPv6 另议（用户要求"通用"，独立一轮做，不混入本轮）。
