#pragma once
// cast 数据面 → 播放后端的唯一接口（GSTREAMER_PLAYER_PLAN.md §3.1 / §六）。
//
// 为什么要这一层：`src/cast/` 不允许 include `src/player/`（AGENTS 规则 2 的单向依赖），
// 而 AirPlay 裸流必须直接喂进解码管线（D4：不再走 TS 复用 + 回环 TCP）。
// 于是把「推流」抽象成三个方法放到 app 层，由 PlayerController 实现并转发给
// IPlayerBackend；cast 只拿到一个 MediaSink*。
//
// 线程：push_* 由 UxPlay 的 rtp / mirror 回调线程调用 —— 实现必须线程安全，
// 不得在内部做阻塞等待（满则丢最旧并计数，见 §5.3 P3）。
// flush 由 lib 的 audio_flush / video_flush 回调线程调用。
#include <cstddef>
#include <cstdint>

namespace fr {

class MediaSink {
 public:
  virtual ~MediaSink() = default;

  // 一帧视频 AU（Annex-B，已解密）。pts_ns = 本地单调域时间戳（0 = 未知）。
  // keyframe 由 cast 侧按 NAL 扫描得出，管线用它决定 flush 后从哪帧接。
  virtual void push_video(const uint8_t* data, size_t len, int64_t pts_ns, bool keyframe) = 0;

  // 一帧音频（裸帧，未包装）。codec 语义见 AirplayStream::AudioCt：
  // 2=ALAC / 4=AAC-LC / 8=AAC-ELD。pts_ns 同上。
  virtual void push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) = 0;

  // 客户端 flush（AirPlay audio_flush / video_flush）：清 appsrc 内积压。
  virtual void live_flush(bool flush_video, bool flush_audio) = 0;

  // 会话开始前告知视频编码（HEVC = true）。管线按此选 parse/解码器与 appsrc caps。
  virtual void set_live_video_codec(bool hevc) = 0;

  // 会话开始前告知音频编码（ct 见 AudioCt：1=PCM / 2=ALAC / 4=AAC-LC / 8=AAC-ELD）。
  // d581：AirPlay 音频 appsrc 的 caps（含 codec_data）**随 ct 变**，不能固定 AAC-ELD
  // ——此前固定 ELD 导致"AirPlay 协议播放"（音乐投送，ct=2 ALAC）整路被丢弃、完全无声。
  virtual void set_live_audio_codec(int ct) = 0;
};

}  // namespace fr
