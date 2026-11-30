// cast_contract.h —— 投屏源契约（v0.6.0 d266，AirPlay 线从零重写）
//
// == 许可注记（D4 拍板：随 AirPlay 引入 UxPlay 后本项目整体 GPLv3）==
//   · src/cast/ 适配器与 third_party/uxplay/（UxPlay lib，GPLv3）同进程链接，
//     因此携带 AirPlay 的 FlashRec 发行版以 GPLv3 授权；UxPlay 的版权与许可
//     声明随 third_party/uxplay/ 原样分发（本仓库不改其源码一行，规则 8）。
//   · 协议常量（ASC/cookie/features 位表等）为 AirPlay 协议规格事实，不构成
//     GPL 代码逻辑；适配器实现中的行为结论（注释里的行号出处）为自由文本。
//   · 关闭 FR_AIRPLAY 编译时（deps.cmake option 默认 OFF）不链接 UxPlay，
//     产物不含 GPL 组件。
//
// 本头是 src/cast/ 的契约文档头：规定投屏源（当前仅 AirPlay）与 FlashRec
// 播放栈（player，GStreamer）之间的数据面边界。控制面走 EventBus（DmrCommand /
// AirplayEvent），数据面走 app/media_sink.h（裸流直送 appsrc，d548 起不再有
// TS 复用与回环 TCP）。
//
// == 数据面三通道（GSTREAMER_PLAYER_PLAN.md D4 / §5.3 P3）==
//   1. 镜像视频：H.264/H.265 Annex-B AU（lib 已含 SPS/PPS 前置）→ MediaSink::push_video
//   2. 音频：    裸 AAC-ELD 帧 → MediaSink::push_audio（codec=8；ALAC/LC 暂不支持）
//   3. HLS/URL： 不走数据面 —— location 直载（on_video_play → SetUri，hint 空）
//
// == 控制面三路径（AIRPLAY_EMBED_PLAN.md §6）==
//   ① 写路径：回调线程只投 DmrCommand（source=AirPlay 标记会话来源；
//      load_format="live" 表示 appsrc 直播，播放侧不建 VOD 管线）。
//   ② 读路径：EventBus::snapshot() 唯一真值快照（构协议应答用），禁缓存副本。
//   ③ 反馈事件：AirplayEvent 独立队列（Pin/ClientConnected/MirrorStarted 等），
//      主循环 drain_airplay 消费。
//
// == 时基契约（d537 修订：客户端 NTP 单偏移）==
//   规格真值：AIRPLAY_TIMEBASE_PLAN.md §二/§三
//   - 音/视频 PTS 同源：客户端采集 NTP（ntp_time_remote）经共享锚点映射到本地
//     单调域；两条流共用一个锚点
//   - appsrc 侧再折到「首帧 = 0」的 running time（保留客户端节奏，去掉绝对偏移）
//   - 音频为基准流：永不丢；视频跟随。缺口不再填充假帧 —— GStreamer 音频 sink
//     按时间戳播放，缺口自然表现为静音等待（规格 §5.3）
//   - flush 后视频等 IDR（参考帧丢失，非 IDR 送进去即绿屏）
//
// == 适配器硬性纪律（UxPlay 深挖结论，逐条带出处）==
//   1. 回调数据是临时所有权 —— 返回前同步拷贝（raop_rtp.c:668 / raop_rtp_mirror.c:557）
//   2. httpd 单线程 select：全部信令回调必须快速返回（httpd.c:699）
//   3. 回调来自 httpd/rtp/mirror 三线程：控制面走 EventBus，数据面走 MediaSink
//      （实现方必须线程安全、不得阻塞）
//   4. ELD 音频按 timestamp 去重（每帧三发，raop_rtp.c:573-575）
//   5. 解密自检：合法 ELD/ALAC 帧首字节 ∈ {8c,8d,8e,80,81,82,20}（raop_buffer.c:139-150）
//   6. video_set_codec 必须实现（mirror 路径 assert，raop_rtp_mirror.c:591）
//   7. NOHOLD 编译期单客户端（第二个客户端踢第一个）
//   8. lib 内 exit() 热点登记（crypto.c:56 等）—— M4 评估锚点改造
//   9. video_process 输入已是 Annex-B 且 SPS/PPS 已前置 —— 适配器不再处理 H.264 语法
//
// == 直播会话 URI 规范 ==
//   固定 "airplay://live"：直播没有可探测地址，状态机只把它当会话标识
//   （R1 重复 URI 判据）。该 URI 不得进 DLNA 重连语义（player_controller 重连
//   只对 DLNA 直链有效）。
#pragma once

namespace fr::cast {

// 直播会话 URI（固定值：AirPlay 直播无地址可载，播放侧按 hint="live" 建 appsrc 管线）
inline constexpr const char* kLiveUri = "airplay://live";
inline constexpr const char* kLiveUriPrefix = "airplay://";

}  // namespace fr::cast
