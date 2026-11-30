#pragma once
// 播放后端契约（GSTREAMER_PLAYER_PLAN.md §3.1）：PlayerController 只认这一层。
// ★本文件禁止 include gst / mpv 头，也禁止出现任何平台宏 —— 后端可替换的前提。
#include <cstdint>
#include <functional>
#include <string>

namespace fr {

// 视频信息徽章的一次性查询结果（原 mpv VideoStats 同口径，UI 零改动）。
struct VideoStats {
  double fps = -1;
  long long bitrate = -1;
  int w = -1, h = -1;
  bool hwdec = false;
  std::string hwdec_name;
  std::string video_codec;
  long long video_br = -1;
  std::string audio_codec;
  long long audio_br = -1;
  int audio_sr = -1;
  int audio_ch = -1;
};

// d610：音频可视化特征（播放侧算，UI 只读）。固定长度、无堆分配，30Hz 发布。
//   peak/rms ∈ [0,1]；band[] = 16 段对数频段能量（40Hz–16kHz），同样归一到 [0,1]。
struct AudioSpectrum {
  bool valid = false;
  float peak = 0.0f;
  float rms = 0.0f;
  float band[16] = {};
};

// 后端 → 状态机的事件（原 MpvEvent 的替身，语义按 GStreamer 重建）。
struct BackendEvent {
  enum class Kind {
    MediaReady,   // 媒体就绪（ASYNC_DONE 且非 NO_PREROLL）→ TRANSITIONING 出口
    Ended,        // EOS 或显式 stop
    Error,        // 归一后的播放错误（end_reason=eof/error 语义见 end_reason）
    Buffering,    // buffering 百分比变化
    PropertyChanged,  // 位置/暂停等观测值变化（num 有效）
    Spectrum,     // d610：音频可视化特征（spec 有效）
    Log,          // 后端日志（转 spdlog）
  };
  Kind kind = Kind::MediaReady;
  int end_reason = 0;       // Ended: 0=eof 1=error 2=stop
  bool buffering = false;   // Buffering: 是否在缓冲
  double num = 0.0;         // PropertyChanged: 数值
  std::string text;         // Log/Error: 文本
  AudioSpectrum spec;       // d610：Kind::Spectrum 有效
};

struct MediaCaps {
  bool valid = false;
  bool has_video = false;
  bool has_audio = false;
  int width = 0, height = 0;
  double fps = -1.0;
  double duration = -1.0;
  bool seekable = false;
  double aspect = 0.0;   // 显示宽高比（含 SAR 修正），0 = 未知
  std::string video_codec, audio_codec, hwdec;
};

// 每秒诊断探针的数据源（原 16 项 mpv 属性 → GStreamer 等价量，见 §九）。
struct Telemetry {
  double position = -1.0;
  double duration = -1.0;
  double demux_cache_time = -1.0;      // queue 累计 current-level-time（流内秒）
  double demux_cache_duration = -1.0;  // 队列可缓冲总时长
  double audio_pts = -1.0;
  double video_pts = -1.0;
  double avsync = 0.0;
  bool pause = false;
  bool buffering = false;
  bool eof = false;
  bool core_idle = false;
  int dropped_frames = 0;      // appsink drop=true 丢弃计数
  std::string hwdec;
  bool has_demux = false;
};

// 一帧视频：纹理名（应用 GL 上下文可直接采样，零拷贝）+ 尺寸 + PTS。
struct VideoFrame {
  unsigned int texture = 0;
  int width = 0, height = 0;
  double pts = -1.0;
  uint64_t seq = 0;
};

// 渲染侧几何真值（原 mpv panscan/keepaspect/video-zoom/video-pan 的替身，
// 现在只被合成器消费；见 fit_math.h）。
struct VideoGeometry {
  int fit_mode = 0;        // FitMode 的 int 值：0 Auto / 1 Cover / 2 Contain / 3 Stretch
  double zoom = 0.0;       // 2^z 标度
  double pan_x = 0.0, pan_y = 0.0;
  double stage_aspect = 0.0;
  std::string bg;          // "#rrggbb"
};

class IPlayerBackend {
 public:
  virtual ~IPlayerBackend() = default;

  virtual bool init() = 0;
  virtual void shutdown() = 0;

  // GL 侧初始化：必须在持有当前 GL 上下文的线程（渲染线程）调用一次。
  virtual bool attach_gl() = 0;
  virtual void detach_gl() = 0;

  virtual void set_event_cb(std::function<void(const BackendEvent&)>) = 0;
  virtual void pump() = 0;  // 主线程每帧零超时排空 bus

  virtual void load_uri(const std::string& uri, double start_sec = -1.0,
                        const std::string& hint = {}) = 0;
  virtual void stop() = 0;
  virtual void set_pause(bool p) = 0;
  virtual void seek_abs(double sec) = 0;
  virtual void set_volume(int vol) = 0;
  virtual void set_mute(bool m) = 0;
  virtual void set_speed(double s) = 0;
  virtual void set_hwdec_mode(int mode) = 0;   // 0 软解 / 1 自动 / 2 NVDEC / 3 DXVA2

  virtual double position() = 0;
  virtual double duration() = 0;
  virtual bool seekable() = 0;
  virtual MediaCaps caps() = 0;
  virtual Telemetry telemetry() = 0;
  virtual std::string diag_snapshot() = 0;
  virtual VideoStats video_stats() = 0;
  virtual bool video_display_size(int* w, int* h) = 0;

  // 渲染线程：取最新一帧（无新帧返回 false，调用方沿用上一张纹理）。
  virtual bool take_frame(VideoFrame* out) = 0;
  virtual bool frame_pending() const = 0;  // 有新帧可取（不消费）
  virtual void release_frame() = 0;  // 合成完毕，允许后端回收该 sample
  virtual void report_gl_error() = 0;  // 合成期驱动异常（SEH 接住后上报 → 降级）

  // AirPlay 数据面（cast 只依赖 MediaSink，不碰 GStreamer 类型）。
  virtual void push_video(const uint8_t* data, size_t len, int64_t pts_ns, bool keyframe) = 0;
  virtual void push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) = 0;
  virtual void live_flush(bool flush_video, bool flush_audio) = 0;
  virtual void set_live_video_codec(bool hevc) = 0;
  // d581：直播音频编码（AirPlay ct：1=PCM / 2=ALAC / 4=AAC-LC / 8=AAC-ELD）。
  // appsrc 的 caps 与 codec_data 随它变；会话内不变，连接建立时（早于首帧）已知。
  virtual void set_live_audio_codec(int ct) = 0;
};

}  // namespace fr
