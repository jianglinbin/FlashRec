// airplay_stream 实现 —— 见头文件（D4：裸流直送 appsrc，无 TS 复用 / 无回环 TCP）。
//
// 线程分工：
//   · lib mirror/rtp 线程 → feed_video / feed_audio → MediaSink::push_*（直通 appsrc）；
//   · lib httpd 线程 / 主线程 → stop_streams（stop_mu_ 串行化，幂等）；
//   · 主线程 → tick（5s 诊断汇总）。

#include "cast/airplay/airplay_stream.h"

#include "app/time_util.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "app/config.h"
#include "app/log.h"
#include "cast/airplay/annexb_scan.h"
#include "cast/cast_contract.h"
#include "platform/paths.h"

namespace fr::cast {
namespace {


/** d303 传输延迟探针（锚点法：首帧锚定，之后 remote −（锚点 + 本地经过））。
 *  只接受 −5s..60s 的合理区间；峰值衰减系数 0.98。视频/音频共用一份实现（d562）。
 *  注：音频支路此前不参与锚定，现与视频同源；纯音频会话首次也能算出探针值。 */
void probe_transit(uint64_t ntp_remote_ns, uint64_t* anchor_remote, uint64_t* anchor_local,
                   double* now_out, double* peak_out) {
  if (!ntp_remote_ns) return;
  if (*anchor_remote == 0) {
    *anchor_remote = ntp_remote_ns;
    *anchor_local = mono_ns();
    return;
  }
  const int64_t expect = (int64_t)*anchor_remote + (int64_t)(mono_ns() - *anchor_local);
  const double transit = ((double)ntp_remote_ns - (double)expect) / 1e9;
  if (transit > -5.0 && transit < 60.0) {
    *now_out = transit;
    *peak_out = transit > *peak_out ? transit : *peak_out * 0.98;
  }
}

constexpr const char* kTag = "[AIR]";

// 音频编码（AirPlay compression type）→ 可读名。诊断/日志用，不参与解码。
const char* audio_ct_name(int ct) {
  switch (ct) {
    case 1: return "PCM 44100/16/2";
    case 2: return "ALAC 44100/16/2 spf=352";
    case 4: return "AAC-LC 44100/2 spf=1024";
    case 8: return "AAC-ELD 44100/2 spf=480";
    default: return "未知";
  }
}

// 首字节帧头校验（同 UxPlay audio_renderer_push 的 valid 判据）：
// 解码器对错帧一律报错，而 decodebin 的 ERROR 会整条直播链收摊 —— 投送内容切换
// 的过渡期总有几个残帧（空包/旧编码尾包），先在这里挡住，别让它们崩链。
// 只校验本次新开的两条路（ALAC / AAC-LC）；AAC-ELD 是既有已跑通的路，不动它的
// 判据（老设备首字节 0x80..0x82、新设备 0x8c..0x8e，任何一侧漏判都是整场静音）。
bool audio_frame_valid(int ct, const uint8_t* data, size_t len) {
  if (len == 0) return false;
  switch (ct) {
    case 2: return data[0] == 0x20;  // ALAC
    case 4: return data[0] == 0xFF;  // AAC-LC（ADTS 同步字）
    default: return true;
  }
}

// d591：原 d577/d581 的音频混合时线参数（帧距钳位 / 断流重锚 / 积压爆发丢弃）已整体删除。
//   实测那套逻辑把 lib 断档恢复时的成批投递判成"过期"，每 5s 丢弃 250–436 帧（占 50–90%），
//   投屏后基本无声 —— 现在音频 PTS 直接用远端 NTP 的共享锚点映射值，原样转发。

// 诊断落盘（默认开到 logs/airplay-dump/；FR_AIRPLAY_NO_DUMP=1 关闭）：
//   video_annexb.h264 = 视频 AU 顺序拼接（lib mirror 输出真值）
//   audio_eld.bin     = 裸 ELD 帧记录流（[u16 le 长度][帧]）
FILE* g_video_dump = nullptr;
FILE* g_eld_dump = nullptr;

void open_dumps_once() {
  static bool tried = false;
  if (tried) return;
  tried = true;
  const char* off = std::getenv("FR_AIRPLAY_NO_DUMP");
  if (off && *off) return;
  std::string dir = fr::paths::log_dir() + "/airplay-dump";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  g_video_dump = std::fopen((dir + "/video_annexb.h264").c_str(), "wb");
  g_eld_dump = std::fopen((dir + "/audio_eld.bin").c_str(), "wb");
  // 不缓冲：真机联调时要在进程运行期间直接读盘分析码流（缓冲模式下文件恒 0 字节）。
  if (g_video_dump) std::setvbuf(g_video_dump, nullptr, _IONBF, 0);
  if (g_eld_dump) std::setvbuf(g_eld_dump, nullptr, _IONBF, 0);
  FR_LOG_INFO("{} 原始流落盘：{}（{}）", kTag, dir,
              (g_video_dump && g_eld_dump) ? "eld+video 全开" : "部分失败");
}

}  // namespace

AirplayStream::AirplayStream(EventBus& bus, const Config& cfg, MediaSink* sink)
    : bus_(bus), cfg_(cfg), sink_(sink) {
  open_dumps_once();
}

AirplayStream::~AirplayStream() { stop_streams("dtor"); }

bool AirplayStream::session_active() const {
  std::lock_guard<std::mutex> lk(mu_);
  return session_ != Session::None;
}

bool AirplayStream::mirror_active() const {
  std::lock_guard<std::mutex> lk(mu_);
  return session_ == Session::Mirror;
}

void AirplayStream::set_video_hevc(bool hevc) {
  hevc_ = hevc;
  if (sink_) sink_->set_live_video_codec(hevc);
  FR_LOG_INFO("{} 视频编码 = {}", kTag, hevc ? "H.265" : "H.264");
}

// d581：音频编码在连接建立时（audio_get_format，httpd 线程）就已知 —— 必须赶在
// 首个音频帧之前告知播放器，否则 appsrc 会先按默认 AAC-ELD 建链、首帧被当作
// 错格式丢弃（"AirPlay 协议播放"完全无声的直接原因之一）。
// 未知 ct 不下发（播放器保持默认），也不改 ct_：交给 feed_audio 的丢弃分支计数。
void AirplayStream::set_audio_ct(int ct) {
  if (ct != 1 && ct != 2 && ct != 4 && ct != 8) {
    FR_LOG_WARN("{} 未知音频编码 ct={}（支持 1=PCM/2=ALAC/4=AAC-LC/8=AAC-ELD）", kTag, ct);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (ct_ == (uint8_t)ct && ct_announced_) return;
    ct_ = (uint8_t)ct;
    ct_announced_ = true;
  }
  if (sink_) sink_->set_live_audio_codec(ct);
  FR_LOG_INFO("{} 音频编码 = ct={}（{}）", kTag, ct, audio_ct_name(ct));
}

// 会话首个数据帧：投一条 SetUri 让播放状态机进 PLAYING（hint="live" 表示 appsrc 直播，
// 不建 VOD 管线）。之后音视频两路共用同一条 live 管线，不再重复投递。
void AirplayStream::publish_live(const char* title) {
  DmrCommand c;
  c.type = DmrCommand::Type::SetUri;
  c.source = CastSource::AirPlay;
  // 固定 URI：直播没有可探测的地址；状态机只把它当会话标识（R1 重复 URI 判据）。
  c.uri = "airplay://live";
  // ★d581：纯音频会话用 "live-audio" 标记。播放侧据此**不做 GL 上下文让出**：
  //   让出闸门是为视频首帧的 wglShareLists 准备的，音频会话永远等不到视频帧，
  //   闸门要一直挂到 2s 超时才放开 —— 渲染线程整段停绘，用户看到的就是
  //   "点投屏后窗口卡住/画面消失"（真机 11:58 音频会话实测 2s）。
  bool audio_only = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    // 判据是「镜像流没在跑」而不是「第一个到的是音频」：镜像会话里音频常常先到，
    // 按到达顺序判会把镜像误标成纯音频，进而丢掉视频首帧必需的 GL 让出闸门。
    audio_only = (session_ == Session::AudioOnly) &&
                 !mirror_running_.load(std::memory_order_acquire);
  }
  c.load_format = audio_only ? "live-audio" : "live";
  c.title = title ? title : "";
  bus_.publish_dmr(c);
  FR_LOG_INFO("{} 直播会话开始：title=\"{}\" load_format={}（appsrc 直送，无 TS/回环）", kTag,
              c.title, c.load_format);
}

// 时间戳：客户端采集 NTP（远端钟）经一次性锚点映射到本地单调域（d537）。
// 远端钟缺失（音频首个 RTP sync 包之前为 0）时退化为到达时刻；两者同为 steady 域。
uint64_t AirplayStream::stamp_ns(uint64_t remote_ns) {
  const uint64_t now = mono_ns();
  if (!remote_ns) return now;
  std::lock_guard<std::mutex> lk(clock_mu_);
  if (!clock_anchor_remote_) {
    clock_anchor_remote_ = remote_ns;
    clock_anchor_local_ = now;
  }
  if (remote_ns < clock_anchor_remote_) return clock_anchor_local_;  // 乱序防御
  return clock_anchor_local_ + (remote_ns - clock_anchor_remote_);
}

void AirplayStream::reset_clock() {
  std::lock_guard<std::mutex> lk(clock_mu_);
  clock_anchor_remote_ = 0;
  clock_anchor_local_ = 0;
}

void AirplayStream::ensure_session(const char* title, bool video) {
  bool need_publish = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (video) {
      if (session_ != Session::Mirror) {
        if (session_ == Session::AudioOnly)
          FR_LOG_INFO("{} 会话由纯音频升级为镜像（音频先到）", kTag);
        session_ = Session::Mirror;
      }
      if (title_.empty() && title) title_ = title;
    } else if (session_ == Session::None) {
      session_ = Session::AudioOnly;
      if (title_.empty() && title) title_ = title;
    }
    if (!uri_published_) need_publish = true;
    if (need_publish) uri_published_ = true;  // 先占位，避免并发双投
  }
  if (need_publish) publish_live(title);
}

// —— 视频（lib mirror 线程）——
void AirplayStream::feed_video(const uint8_t* data, size_t len, uint64_t /*ntp_local_ns*/,
                               uint64_t ntp_remote_ns, const char* session_title) {
  if (!accepting_.load(std::memory_order_relaxed)) return;
  if (!data || len == 0) return;

  const uint64_t ts = stamp_ns(ntp_remote_ns);
  // d303 传输延迟探针（锚点法：首帧锚定，之后 remote −（锚点 + 本地经过））
  probe_transit(ntp_remote_ns, &probe_anchor_remote_ns_, &probe_anchor_local_ns_,
                &probe_now_v_, &probe_transit_v_);

  if (st_v_.fetch_add(1) == 0)
    FR_LOG_INFO("{} 视频首帧到达：{}B（ts={}ns remote={}）", kTag, len, ts, ntp_remote_ns);
  if (g_video_dump) std::fwrite(data, 1, len, g_video_dump);

  ensure_session(session_title, true);

  const unsigned flags = annexb_scan(data, len, hevc_);
  const bool keyframe = (flags & kAnnexbIdr) != 0;
  // ★d599（对齐 UxPlay）：不再有「flush 后等 IDR」的闸门。
  //   UxPlay 的 video_renderer_flush()/audio_renderer_flush() 都是空函数 —— 帧来了就送，
  //   参考链由 lib 侧的 IDR 与会话重建负责。我们过去在 flush 回调里置"等 IDR"，
  //   而 iPhone 镜像流中途不发 IDR（d318 实测 65s 仅首帧 1 个），于是 flush 一次 =
  //   视频永久冻结（17:12:20 真机：vpts 停在 9.335s，每 5s 丢 77→150 帧）。
  if (sink_) sink_->push_video(data, len, (int64_t)ts, keyframe);
}

// —— 音频（lib rtp 线程）——
void AirplayStream::feed_audio(const uint8_t* data, size_t len, uint8_t ct,
                               uint64_t /*ntp_local_ns*/, uint64_t ntp_remote_ns,
                               const char* session_title) {
  if (!accepting_.load(std::memory_order_relaxed)) return;
  if (!data || len == 0) return;

  const uint64_t ts = stamp_ns(ntp_remote_ns);
  probe_transit(ntp_remote_ns, &probe_anchor_remote_ns_, &probe_anchor_local_ns_,
                &probe_now_a_, &probe_transit_a_);

  bool announce = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    // 会话内 ct 恒不变；但首帧这里兜底再同步一次（audio_get_format 万一没来，
    // 例如旧客户端只发 RECORD + RTP），保证 appsrc caps 一定按真实编码挂上。
    if (!ct_announced_ || ct_ != ct) {
      ct_ = ct;
      ct_announced_ = true;
      announce = true;
    }
  }
  if (announce && sink_) sink_->set_live_audio_codec(ct);  // 锁外下发（不跨层持锁）
  if (st_a_.fetch_add(1) == 0)
    FR_LOG_INFO("{} 音频首帧到达：{}B ct={}（{}，ts={}ns remote={}）", kTag, len, (int)ct,
                audio_ct_name(ct), ts, ntp_remote_ns);

  ensure_session(session_title, false);

  // d581：四种编码都走（PCM/ALAC/AAC-LC/AAC-ELD）—— appsrc 的 caps 随 ct 变，
  // 解码统一交给 decodebin（avdec_alac / avdec_aac）。只有真未知的 ct 才丢弃。
  if (ct != 1 && ct != 2 && ct != 4 && ct != 8) {
    if (!alac_warned_.load()) {
      alac_warned_.store(true);
      FR_LOG_WARN("{} 未知音频编码 ct={}，该路丢弃（支持 1=PCM/2=ALAC/4=AAC-LC/8=AAC-ELD）",
                  kTag, (int)ct);
    }
    st_a_drop_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (g_eld_dump) {
    const uint8_t hdr[2] = {(uint8_t)(len & 0xFF), (uint8_t)((len >> 8) & 0xFF)};
    std::fwrite(hdr, 1, 2, g_eld_dump);
    std::fwrite(data, 1, len, g_eld_dump);
  }

  // 帧头不对（切内容的过渡残帧/空包）：丢，不送解码器。
  if (!audio_frame_valid((int)ct, data, len)) {
    st_a_drop_.fetch_add(1, std::memory_order_relaxed);
    if (a_bad_hdr_warned_.exchange(true) == false) {
      FR_LOG_WARN("{} 音频帧头异常（ct={} 首字节 0x{:02x}），丢弃；后续同类不再重复告警", kTag,
                  (int)ct, (unsigned)data[0]);
    }
    return;
  }

  // d591：音频不做任何本地时线重建 —— UxPlay 的远端 NTP 经共享锚点映射后的值
  //   直接当 PTS 下发（与视频同域，下游 base_pts 折算照旧）。
  //   删掉 d577/d581 那套「贴到达时钟 + 帧距钳位 + 断流重锚 + 积压爆发丢弃」：
  //   它把 lib 断档恢复时的成批投递判成"过期"整批丢弃（实测每 5s 丢 250–436 帧，
  //   占 50–90%），正是投屏后基本无声的直接原因。
  const int64_t pts = (int64_t)ts;
  if (sink_) sink_->push_audio(data, len, (int)ct, pts);
}

void AirplayStream::stop_streams(const char* why) {
  const uint64_t t0 = mono_ns();
  std::lock_guard<std::mutex> lk(stop_mu_);
  // ★d588：不在此处调 sink_->live_flush()（跨线程 GStreamer 调用 = 阻塞源）。
  //   停止路径的清队列由播放侧自己完成：DMR Stop / set_pause(true) 里已有 live_flush。
  reset_clock();
  {
    std::lock_guard<std::mutex> lk2(mu_);
    session_ = Session::None;
    uri_published_ = false;
    ct_ = 0;
    ct_announced_ = false;  // d581：下个会话重新下发（caps 可能换编码）
    title_.clear();
  }
  alac_warned_.store(false);
  a_bad_hdr_warned_.store(false);
  // 耗时入日志：这一段一旦变长就是又有跨线程阻塞被塞进来了（d588 的回归哨兵）。
  FR_LOG_INFO("{} 数据面关闭（{}，耗时 {}ms）", kTag, why ? why : "",
              (double)(mono_ns() - t0) / 1e6);
}

void AirplayStream::tick(double now) {
  if (st_last_at_ == 0.0) {
    st_last_at_ = now;
    return;
  }
  if (now - st_last_at_ < 5.0) return;
  const double dt = now - st_last_at_;
  st_last_at_ = now;
  const uint64_t v = st_v_.exchange(0), a = st_a_.exchange(0);
  const uint64_t vd = st_v_drop_.exchange(0), ad = st_a_drop_.exchange(0);
  const uint64_t dec = st_dec_.exchange(0);
  if (v == 0 && a == 0 && vd == 0 && ad == 0 && dec == 0) return;
  FR_LOG_INFO("{} 数据面 {:.1f}s：视频 {} 帧（{:.1f}fps）音频 {} 帧（{:.1f}fps）"
              "丢帧 v{} a{} 解密失败{} | 传输延迟 视频{:.0f}ms(峰{:.0f}) "
              "音频{:.0f}ms(峰{:.0f})",
              kTag, dt, v, v / dt, a, a / dt, vd, ad, dec, probe_now_v_ * 1000.0,
              probe_transit_v_ * 1000.0, probe_now_a_ * 1000.0, probe_transit_a_ * 1000.0);
}

}  // namespace fr::cast
