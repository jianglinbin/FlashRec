#pragma once
// 播放状态机：全项目唯一真值（DMR_SOAP_SPEC §2 六不变量 + AGENTS.md 规则 3）。
// 快照 PlaybackSnapshot 经事件总线对外发布；UI 与 SOAP 层只读，禁止第二份副本。
// 后端可替换：只依赖 IPlayerBackend（player_backend.h），不认识 GStreamer。
#include <atomic>
#include <deque>
#include <memory>
#include <string>

#include "app/event_bus.h"
#include "app/media_sink.h"
#include "player/player_backend.h"

namespace fr {

struct Config;

// 画面填充模式（FIT_MODE_PLAN.md）——用户在右键「画面填充」子菜单选择的持久偏好。
enum class FitMode : int { Auto = 0, Cover = 1, Contain = 2, Stretch = 3 };

class PlayerController : public MediaSink {
 public:
  PlayerController(EventBus& bus, const Config& cfg);
  ~PlayerController();

  bool init();   // 后端初始化 + 事件订阅
  void shutdown();

  // 渲染线程：把产品 GL 上下文交给后端（共享上下文 / 零拷贝出帧）
  bool attach_gl();

  // 主线程每帧：泵后端事件 → 转移；看门狗；保持期清理；节流发布
  void tick(double now_seconds);

  // 总线 DmrCommand 的执行入口（也在主线程）
  void on_command(const DmrCommand& cmd);

  // 渲染线程：取最新视频帧（texture 可直接在应用 GL 上下文采样）
  bool take_frame(VideoFrame* out);
  bool frame_pending() const;
  void release_frame();
  void report_gl_error();

  // —— MediaSink（cast 数据面 → 后端；任意 lib 回调线程可调）——
  void push_video(const uint8_t* data, size_t len, int64_t pts_ns, bool keyframe) override;
  void push_audio(const uint8_t* data, size_t len, int codec, int64_t pts_ns) override;
  void live_flush(bool flush_video, bool flush_audio) override;
  void set_live_video_codec(bool hevc) override;
  void set_live_audio_codec(int ct) override;

  // 视频信息整包（渲染线程 2Hz 轮询读；无视频各字段回 -1）
  VideoStats video_stats();
  // 视频显示尺寸（SAR 修正；数字键缩放档位锚定基准）
  bool video_display_size(int* w, int* h);
  // d610：音频可视化特征（后端 30Hz 推送；渲染线程读最新一帧，非阻塞）
  AudioSpectrum audio_spectrum() const;

  // —— 几何（原 mpv 渲染属性的替身，现由合成器消费，见 fit_math.h）——
  void set_video_zoom(double z);   // 2^z 标度（0=适配基准）
  void set_video_pan(double x, double y);
  void set_fit_mode(int mode);     // 0 Auto / 1 Cover / 2 Contain / 3 Stretch
  void set_background_color(const std::string& rgb_hex);
  void set_stage_aspect(double aspect);
  VideoGeometry geometry() const { return geo_; }

  // 解码方式：0 软解 / 1 自动 / 2 NVDEC / 3 DXVA2
  bool set_hwdec_mode(int mode);
  int active_hwdec_mode() const;
  int pending_hwdec_mode() const;
  int take_hwdec_applied_notice();

 private:
  // —— 状态机核心：唯一转移入口（不变量 1/3）——
  void apply_state(TransportState next, const char* why, int req_id = 0);
  void enter_stopped(const char* why, int req_id, bool hang_pipeline = true);
  void clear_session(const char* why);

  void handle_set_uri(const DmrCommand& c, double now);
  void handle_set_next_uri(const DmrCommand& c, double now);
  void handle_play(const DmrCommand& c, double now);
  void handle_pause(const DmrCommand& c, double now);
  void handle_stop(const DmrCommand& c, double now);
  void handle_seek(const DmrCommand& c, double now);
  void handle_volume(const DmrCommand& c, double now);
  void handle_mute(const DmrCommand& c, double now);
  void handle_speed(const DmrCommand& c, double now);
  void handle_preset(const DmrCommand& c, double now);

  // —— 后端事件 → 转移 ——
  void on_backend_event(const BackendEvent& e, double now);
  void on_media_ready(double now);
  void on_end(int reason, double now);
  void on_property(const BackendEvent& e, double now);
  void run_pending_after_load();

  // —— 发布 ——
  void publish_state(const char* why);
  void publish_position(bool force);
  void publish_media();
  void publish_volume();
  void publish_speed();
  // d569：5 个发布入口的唯一实现（原来每个各写一遍 PlayerEvent+snap 拷贝）。
  void publish_player(PlayerEvent::Kind kind);

  double calibrate_target(const DmrCommand& c) const;  // R1 重复 URI 进度校准

  EventBus& bus_;
  const Config& cfg_;
  std::unique_ptr<IPlayerBackend> backend_;

  PlaybackSnapshot snap_;            // 唯一真值快照
  std::deque<DmrCommand> pending_;   // TRANSITIONING 期排队（不变量 6：只排队不合并）
  double now_ = 0.0;

  // 端到端延迟探针（仅回环实时流）
  double live_start_wall_ = -1.0;
  double live_probe_next_ = 0.0;
  std::string live_format_;
  double live_loaded_wall_ = -1.0;
  double live_firstpos_wall_ = -1.0;
  // ★d514：直播复判（WeChat HLS 初始片单极短，首判误 VOD）
  double live_recheck_at_ = -1.0;
  double live_recheck_dur0_ = 0.0;

  // 镜像自适应填充状态（全在主线程 tick 内读写，无并发）
  bool fit_auto_ = false;
  int fit_mode_ = 0;
  VideoGeometry geo_;
  double fit_applied_ = -1.0;
  double fit_probe_next_ = 0.0;

  // 断流/数据侧探针
  double live_data_side_ = 0.0;
  double live_probe_last_apts_ = -1.0;
  int live_probe_stall_ = 0;

  double last_pos_pub_ = -1.0;
  double transition_at_ = 0.0;
  double stop_at_ = 0.0;
  bool pending_stop_ = false;
  double seek_pending_ = -1.0;
  double seek_t0_ = -1.0;
  int reconnect_left_ = 0;
  double reconnect_at_ = 0.0;
  double last_reconnect_delay_ = 1.0;
  std::string reconnect_uri_;

  std::atomic<int> pending_hwdec_mode_{-1};
  std::atomic<int> active_hwdec_mode_{1};
  std::atomic<int> hwdec_applied_notice_{-1};

  // d610：音频可视化特征最新值（后端回调线程写、渲染线程读；30Hz，只保最新一帧）
  mutable std::mutex spec_mu_;
  AudioSpectrum spec_;
};

}  // namespace fr
