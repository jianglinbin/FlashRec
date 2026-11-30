#pragma once
// airplay_stream：AirPlay 数据面（GSTREAMER_PLAYER_PLAN.md D4 / §5.3 P3）。
//
// M1b 之后不再有 TS 复用器、回环 TCP、预缓冲、静音填充、字节门探测：
// lib 回调线程解出的裸 H.264/H.265 AU 与裸 AAC-ELD 帧**直接**交给 MediaSink
// （= PlayerController → GstPlayer 的 appsrc），解码/时钟/同步全部由管线负责。
//
// 保留的三件事（真机踩出来的，不许优化掉）：
//   1. 时基：客户端采集 NTP 经共享锚点映射到本地单调域（d537），音视频同源，
//      两路都直接把映射值当 PTS 下发（d591 起音频不再做本地时线重建）；
//   2. flush 不做任何事（对齐 UxPlay 的 video_renderer_flush/audio_renderer_flush 空实现）：
//      lib 的 video_flush 在**任意一条连接销毁**时都会被调用（raop.c:574），音频 flush 只是
//      客户端要求丢积压 —— 两者都不代表用户停止投屏。真停止走 stop_streams；帧一律直送。
//   3. 诊断计数：到达帧数/丢帧数/解密失败数，5s 一条 INFO。
//
// 线程：feed_* 由 lib 的 rtp / mirror 回调线程调用；stop_streams 由主线程或
// 回调线程调用（stop_mu_ 串行化，幂等）；tick 只在主线程。

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "app/event_bus.h"
#include "app/media_sink.h"

namespace fr {

struct Config;

namespace cast {

// 会话的音频编解码类型（lib audio_get_format / audio_decode_struct.ct 传来）
enum class AudioCt : uint8_t { Alac = 2, AacLc = 4, AacEld = 8 };

class AirplayStream {
 public:
  AirplayStream(EventBus& bus, const Config& cfg, MediaSink* sink);
  ~AirplayStream();

  AirplayStream(const AirplayStream&) = delete;
  AirplayStream& operator=(const AirplayStream&) = delete;

  // —— lib 回调线程入口 ——

  // 镜像视频 AU（已解密 Annex-B；解密失败的帧由 source 层拦截）。
  void feed_video(const uint8_t* data, size_t len, uint64_t ntp_local_ns,
                  uint64_t ntp_remote_ns, const char* session_title);

  // 音频帧（裸帧；ct 见 AudioCt）。镜像会话里音频先到是常态。
  void feed_audio(const uint8_t* data, size_t len, uint8_t ct, uint64_t ntp_local_ns,
                  uint64_t ntp_remote_ns, const char* session_title);

  // —— source 控制面 ——

  // 会话收尾：清 appsrc 积压、复位时基与会话状态。幂等。
  void stop_streams(const char* why);

  void pause_feeds() { accepting_.store(false, std::memory_order_relaxed); }
  void resume_feeds() { accepting_.store(true, std::memory_order_relaxed); }

  void notify_decrypt_drop() { st_dec_.fetch_add(1); }

  // 客户端送来的视频编码（HEVC = true）。转发给管线选 parse/解码器。
  void set_video_hevc(bool hevc);

  // 客户端送来的音频编码（audio_get_format 回调，httpd 线程，早于任何 RTP 数据）。
  // ★d581：必须在首帧之前告知播放器 —— 音频 appsrc 的 caps/codec_data 随 ct 变，
  // 固定 AAC-ELD 会让"AirPlay 协议播放"（音乐投送 ct=2 ALAC）整路作废。
  void set_audio_ct(int ct);

  // lib mirror_video_running 回调（镜像流的起/止，早于任何镜像帧）。
  // ★d586：这是区分「镜像会话」与「纯音频投送」的唯一可靠依据 —— 镜像里音频常常
  // 先到，不能靠"第一个到的是音频"来判断（误判会让镜像会话丢掉 GL 让出闸门）。
  void set_mirror_running(bool running) { mirror_running_.store(running, std::memory_order_release); }

  // 主线程每轮：5s 汇总一条诊断。
  void tick(double now);

  bool session_active() const;
  bool mirror_active() const;

  // 传输延迟探针（d303 锚点法；仅诊断）
  uint64_t probe_anchor_remote_ns_ = 0;
  uint64_t probe_anchor_local_ns_ = 0;
  double probe_transit_v_ = 0.0;
  double probe_transit_a_ = 0.0;
  double probe_now_v_ = 0.0;
  double probe_now_a_ = 0.0;

 private:
  void ensure_session(const char* title, bool video);
  void publish_live(const char* title);
  uint64_t stamp_ns(uint64_t remote_ns);
  void reset_clock();

  EventBus& bus_;
  const Config& cfg_;
  MediaSink* sink_ = nullptr;

  mutable std::mutex mu_;
  enum class Session { None, AudioOnly, Mirror };
  Session session_ = Session::None;
  uint8_t ct_ = 0;
  bool ct_announced_ = false;   // d581：ct 是否已下发给播放器（caps 真值依据）
  bool hevc_ = false;
  bool uri_published_ = false;
  std::string title_;

  std::atomic<bool> accepting_{true};
  std::atomic<bool> mirror_running_{false};  // d586：镜像流是否在跑（publish_live 判据）
  std::mutex stop_mu_;

  // 时基（d537）：客户端远端钟 → 本地单调域，单锚点线性映射
  std::mutex clock_mu_;
  uint64_t clock_anchor_remote_ = 0;
  uint64_t clock_anchor_local_ = 0;

  // d591：音频不再维护任何本地时线状态 —— PTS 直接用远端 NTP 的共享锚点映射值，
  //   UxPlay 给什么就送什么，本地不做断流重锚 / 积压丢弃（详见 cpp feed_audio）。

  // 诊断计数（lib 线程写、主线程 5s 读）
  std::atomic<uint64_t> st_v_{0}, st_a_{0};
  std::atomic<uint64_t> st_v_drop_{0}, st_a_drop_{0};
  std::atomic<uint64_t> st_dec_{0};
  std::atomic<bool> alac_warned_{false};
  std::atomic<bool> a_bad_hdr_warned_{false};  // d582：帧头异常限频告警
  double st_last_at_ = 0.0;
};

}  // namespace cast
}  // namespace fr
