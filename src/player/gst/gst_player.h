#pragma once
// GStreamer 播放后端（唯一实现，终态无 mpv）。
// 线程纪律（AGENTS 规则 4）：bus 只在主线程排空；解码/上传在 Gst 流线程；
// 取帧线程只搬 sample 与纹理名，不碰 UI/状态机；渲染线程只读纹理。
#include <memory>

#include "player/player_backend.h"

namespace fr {

class GstPlayer final : public IPlayerBackend {
 public:
  GstPlayer();
  ~GstPlayer() override;
  GstPlayer(const GstPlayer&) = delete;
  GstPlayer& operator=(const GstPlayer&) = delete;

  bool init() override;
  void shutdown() override;
  bool attach_gl() override;
  void detach_gl() override;

  void set_event_cb(std::function<void(const BackendEvent&)> cb) override;
  void pump() override;

  void load_uri(const std::string& uri, double start_sec = -1.0,
                const std::string& hint = {}) override;
  void stop() override;
  void set_pause(bool p) override;
  void seek_abs(double sec) override;
  void set_volume(int vol) override;
  void set_mute(bool m) override;
  void set_speed(double s) override;
  void set_hwdec_mode(int mode) override;

  double position() override;
  double duration() override;
  bool seekable() override;
  MediaCaps caps() override;
  Telemetry telemetry() override;
  std::string diag_snapshot() override;
  VideoStats video_stats() override;
  bool video_display_size(int* w, int* h) override;

  bool take_frame(VideoFrame* out) override;
  bool frame_pending() const override;
  void release_frame() override;
  void report_gl_error() override;

  void push_video(const uint8_t* data, size_t len, int64_t pts_ns, bool keyframe) override;
  void push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) override;
  void live_flush(bool flush_video, bool flush_audio) override;
  void set_live_video_codec(bool hevc) override;
  void set_live_audio_codec(int ct) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

}  // namespace fr
